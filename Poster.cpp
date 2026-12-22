#include <QtGlobal>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    #include <QStringEncoder>
#else
    #include <QTextCodec>
#endif

#include <cstring>
#include <iostream>
#include "Poster.h"
#include "HtmlFetcher.h"


namespace {

// Qtは応答を受信する前に接続が切断した場合、同じリクエストを内部で再送する
// POSTが再送されると2重投稿となるため、読み出し位置を戻せないデバイスとして本文を渡して再送しない
class PostBody : public QIODevice
{
public:
    explicit PostBody(const QByteArray &data) : m_Data(data) { open(QIODevice::ReadOnly | QIODevice::Unbuffered); }
    bool   isSequential() const override { return true; }
    bool   atEnd() const override { return m_Pos >= m_Data.size(); }
    qint64 bytesAvailable() const override { return m_Data.size() - m_Pos + QIODevice::bytesAvailable(); }
    void   setReply(const QNetworkReply *reply) { m_pReply = reply; }
    bool   reset() override
    {
        // HTTP 307, 308のリダイレクト先には、本文を送り直す (応答を受信する前の再送は、ステータスが無いため拒否する)
        const int status = m_pReply ? m_pReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        if (status != 307 && status != 308) return false;

        m_Pos = 0;

        return true;
    }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        if (m_Pos >= m_Data.size()) return -1;

        const qint64 size = qMin<qint64>(maxSize, m_Data.size() - m_Pos);
        std::memcpy(data, m_Data.constData() + m_Pos, size);
        m_Pos += size;

        return size;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    const QByteArray     m_Data;
    qint64               m_Pos{0};
    const QNetworkReply *m_pReply{nullptr};
};

}  // namespace


Poster::Poster(QNetworkAccessManager &manager, QObject *parent) : QObject{parent}, m_Manager(manager)
{

}


// 掲示板のクッキーを取得する
int Poster::fetchCookies(const QUrl &url)
{
    // 共有ネットワークオブジェクトには以前の通信で受信したクッキーが残るため、空のクッキージャーに入れ替える
    // (Set-Cookieの無い応答は失敗と判定するため、残存したクッキーが存在すると投稿に失敗する可能性がある)
    m_Manager.setCookieJar(new QNetworkCookieJar(&m_Manager));

    // クッキーの取得
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);  // タイムアウトを10[秒]に設定
    auto pReply = m_Manager.get(request);

    // レスポンス待機
    QEventLoop loop;
    connect(pReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    const bool bNetworkError = HtmlFetcher::isNetworkError(pReply);
    const int  iRet          = replyCookieFinished(pReply);

    // 半開状態のHTTP/2接続が残ると以降の通信が全て失敗するため、接続キャッシュを破棄する
    if (bNetworkError) m_Manager.clearConnectionCache();

    return iRet;
}


// GETデータ(クッキー)を確認する
int Poster::replyCookieFinished(QNetworkReply *reply)
{
    // レスポンスからクッキーを取得
    QList<QNetworkCookie> receivedCookies = QNetworkCookie::parseCookies(reply->rawHeader("Set-Cookie"));
    if (!receivedCookies.isEmpty()) {
        // クッキーを保存
        m_Cookies = receivedCookies;
    }
    else {
        // クッキーの取得に失敗した場合
        std::cerr << QString("エラー : クッキーの取得に失敗").toStdString() << std::endl;
        reply->deleteLater();

        return -1;
    }

    reply->deleteLater();

    return 0;
}


// POSTデータを送信して、応答を待機する
QNetworkReply *Poster::sendPost(const QUrl &url, const QByteArray &postData)
{
    QNetworkRequest request(url);

    // ContentTypeHeaderをHTTPリクエストに設定
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    request.setHeader(QNetworkRequest::ContentLengthHeader, QString::number(postData.length()));

    // クッキーをHTTPリクエストに設定
    QVariant var;
    var.setValue(m_Cookies);
    request.setHeader(QNetworkRequest::CookieHeader, var);

    // 応答が無い場合に停止し続けないよう、タイムアウトを60[秒]に設定
    // 中断したPOSTは掲示板側で受理済みの可能性があるため、結果不明 (-2) として扱い、そのまま再送しない
    request.setTransferTimeout(60000);
    request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);

    // HTTPリクエストの送信
    auto body   = new PostBody(postData);
    auto pReply = m_Manager.post(request, body);
    body->setParent(pReply);
    body->setReply(pReply);

    // レスポンス待機
    QEventLoop loop;
    connect(pReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    return pReply;
}


// POSTに失敗した場合に、掲示板が受理していないかどうかを判定する
int Poster::replyPostError(QNetworkReply *reply)
{
    const auto error  = reply->error();
    const int  status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    // 接続できない場合、プロキシのエラー、HTTP 4xx (408を除く) は、掲示板が受理していない
    // ただし、リダイレクトを追った後のエラーは、最初のPOSTが受理されている可能性がある
    const bool bRejected = reply->url() == reply->request().url() &&
                           (error == QNetworkReply::ConnectionRefusedError || error == QNetworkReply::HostNotFoundError ||
                            error == QNetworkReply::SslHandshakeFailedError ||
                            (error >= QNetworkReply::ProxyConnectionRefusedError && error <= QNetworkReply::UnknownProxyError) ||
                            (status >= 400 && status < 500 && status != 408));

    std::cerr << QString("書き込みエラー : %1").arg(reply->errorString()).toStdString() << std::endl;

    // 再送できずに失敗した場合 (ContentReSendError) も、接続が切れている
    if (HtmlFetcher::isNetworkError(reply) || error == QNetworkReply::ContentReSendError) m_Manager.clearConnectionCache();
    reply->deleteLater();

    return bRejected ? -1 : -2;
}


// 掲示板が受け取る内容に変換する
QString Poster::receivedText(const QString &text, bool shiftjis)
{
    // '+'は、掲示板側で半角スペースとして解釈される
    if (!shiftjis) return QString(text).replace('+', ' ');

    // Shift-JISの場合はURLエンコードせずに送信するため、掲示板側のフォームの解釈 ('&'で区切る等) も再現する
    QByteArray bytes = encodeStringToShiftJIS(text).split('&').first();
    bytes.replace('+', ' ');

    return HtmlFetcher::decode(QByteArray::fromPercentEncoding(bytes), true);
}


// 新規スレッドを作成する
int Poster::PostforCreateThread(const QUrl &url, THREAD_INFO &ThreadInfo)
{
    // POSTデータの生成 (<form>タグの<input>要素に基づいてデータを設定)
    // 新規スレッドを作成する場合は、<input>要素のname属性の値"key"を除去する必要がある
    QByteArray encodedPostData = {};    // エンコードされたバイト列

    if (!ThreadInfo.shiftjis) {
        // UTF-8用 (QUrlQueryクラスはShift-JISに非対応)
        QUrlQuery query;

        query.addQueryItem("subject",   ThreadInfo.subject);    // スレッドタイトル名 (スレッドを立てる場合は入力する)
        query.addQueryItem("FROM",      ThreadInfo.from);
        query.addQueryItem("mail",      ThreadInfo.mail);       // メール欄
        query.addQueryItem("MESSAGE",   ThreadInfo.message);    // 書き込む内容
        query.addQueryItem("bbs",       ThreadInfo.bbs);        // BBS名
        query.addQueryItem("time",      ThreadInfo.time);       // エポックタイム (UNIXタイムまたはPOSIXタイム)

        encodedPostData = query.toString(QUrl::FullyEncoded).toUtf8();  // POSTデータをバイト列へ変換
    }
    else {
        // Shift-JIS用
        QString postMessage = QString("subject=%1&FROM=%2&mail=%3&MESSAGE=%4&bbs=%5&time=%6")
                                  .arg(ThreadInfo.subject,  // スレッドのタイトル (スレッドを立てる場合のみ入力)
                                       ThreadInfo.from,
                                       ThreadInfo.mail,     // メール欄
                                       ThreadInfo.message,  // 書き込む内容
                                       ThreadInfo.bbs,      // BBS名
                                       ThreadInfo.time      // エポックタイム (UNIXタイムまたはPOSIXタイム)
                                       );

        // POSTデータの文字コードをShift-JISへエンコード
        encodedPostData = encodeStringToShiftJIS(postMessage);
    }

    // POSTデータの送信
    auto pReply = sendPost(url, encodedPostData);

    // レスポンス情報の取得
    return replyPostFinished(pReply, url, ThreadInfo);
}


// 特定のスレッドに書き込む
int Poster::PostforWriteThread(const QUrl &url, THREAD_INFO &ThreadInfo)
{
    // POSTデータの生成 (<form>タグの<input>要素に基づいてデータを設定)
    // 既存のスレッドに書き込む場合は、<input>要素のname属性の値"key"にスレッド番号を指定する必要がある
    QByteArray encodedPostData = {};    // エンコードされたバイト列

    if (!ThreadInfo.shiftjis) {
        // UTF-8用 (QUrlQueryクラスはShift-JISに非対応)
        QUrlQuery query;

        query.addQueryItem("subject",   ThreadInfo.subject);    // スレッドタイトル名 (スレッドに書き込む場合は空欄にする)
        query.addQueryItem("FROM",      ThreadInfo.from);
        query.addQueryItem("mail",      ThreadInfo.mail);       // メール欄
        query.addQueryItem("MESSAGE",   ThreadInfo.message);    // 書き込む内容
        query.addQueryItem("bbs",       ThreadInfo.bbs);        // BBS名
        query.addQueryItem("time",      ThreadInfo.time);       // エポックタイム (UNIXタイムまたはPOSIXタイム)
        query.addQueryItem("key",       ThreadInfo.key);        // 書き込むスレッド番号 (スレッドに書き込む場合は入力する)

        encodedPostData = query.toString(QUrl::FullyEncoded).toUtf8();  // POSTデータをバイト列へ変換
    }
    else {
        // Shift-JIS用
        QString postMessage = QString("subject=%1&FROM=%2&mail=%3&MESSAGE=%4&bbs=%5&time=%6&key=%7")
                                  .arg(ThreadInfo.subject,  // スレッドのタイトル (スレッドに書き込む場合は空欄にする)
                                       ThreadInfo.from,
                                       ThreadInfo.mail,     // メール欄
                                       ThreadInfo.message,  // 書き込む内容
                                       ThreadInfo.bbs,      // BBS名
                                       ThreadInfo.time,     // エポックタイム (UNIXタイムまたはPOSIXタイム)
                                       ThreadInfo.key       // 書き込むスレッド番号 (スレッドに書き込む場合は入力する)
                                       );

        // POSTデータの文字コードをShift-JISへエンコード
        encodedPostData = encodeStringToShiftJIS(postMessage);
    }

    // POSTデータの送信
    auto pReply = sendPost(url, encodedPostData);

    // レスポンス情報の取得
    return replyPostFinished(pReply, ThreadInfo);
}


// POSTデータ送信後のレスポンスを確認する (既存のスレッド用)
int Poster::replyPostFinished(QNetworkReply *reply, const THREAD_INFO &ThreadInfo)
{
    if (reply->error()) {
        return replyPostError(reply);
    }
    else {
        const QString replyData = HtmlFetcher::decode(reply->readAll(), ThreadInfo.shiftjis);

#ifdef _DEBUG
        std::cout << replyData.toStdString() << std::endl;
#endif

        // 書き込みした既存のスレッドのURLのパスを取得
        HtmlFetcher fetcher(m_Manager);
        if (fetcher.extractThreadPath(replyData, ThreadInfo.bbs)) {
            std::cerr << QString("エラー : 書き込みした既存のスレッドのURLとスレッド番号の取得に失敗").toStdString() << std::endl;
            std::cerr << QString("スレッドの書き込みに失敗した可能性があります").toStdString() << std::endl;
            reply->deleteLater();

            return -2;
        }

        if (fetcher.GetThreadPath().isEmpty() || fetcher.GetThreadNum().isEmpty()) {
            std::cerr << QString("エラー : 書き込みしたスレッドのURLまたはスレッド番号がありません").toStdString() << std::endl;
            std::cerr << QString("スレッドの書き込みに失敗した可能性があります").toStdString() << std::endl;
            reply->deleteLater();

            return -2;
        }
    }

    reply->deleteLater();

    return 0;
}


// POSTデータ送信後のレスポンスを確認する (新規作成したスレッド用)
int Poster::replyPostFinished(QNetworkReply *reply, const QUrl &url, const THREAD_INFO &ThreadInfo)
{
    if (reply->error()) {
        return replyPostError(reply);
    }
    else {
        const QString replyData = HtmlFetcher::decode(reply->readAll(), ThreadInfo.shiftjis);

#ifdef _DEBUG
        std::cout << replyData.toStdString() << std::endl;
#endif

        // 新規作成したスレッドのURLのパスを取得
        HtmlFetcher fetcher(m_Manager);
        if (fetcher.extractThreadPath(replyData, ThreadInfo.bbs)) {
            std::cerr << QString("エラー : 新規作成したスレッドのURLとスレッド番号の取得に失敗").toStdString() << std::endl;
            std::cerr << QString("スレッドの新規作成に失敗した可能性があります").toStdString() << std::endl;
            reply->deleteLater();

            return -2;
        }

        if (fetcher.GetThreadPath().isEmpty() || fetcher.GetThreadNum().isEmpty()) {
            std::cerr << QString("エラー : 新規作成したスレッドのURLまたはスレッド番号がありません").toStdString() << std::endl;
            std::cerr << QString("スレッドの新規作成に失敗した可能性があります").toStdString() << std::endl;
            reply->deleteLater();

            return -2;
        }

        // ベースURLを構築
        QUrl baseUrl = url.adjusted(QUrl::RemoveUserInfo | QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment);

        // ベースURLとパスを繋げて新規作成したスレッドのURLを取得
        m_NewThreadURL = baseUrl.toString() + fetcher.GetThreadPath();

        // 新規作成したスレッド番号を取得
        m_NewThreadNum = fetcher.GetThreadNum();
    }

    reply->deleteLater();

    return 0;
}


// 新規作成したスレッドのパスを取得する
QString Poster::GetNewThreadURL() const
{
    return m_NewThreadURL;
}


// 新規作成したスレッドのスレッド番号を取得する
QString Poster::GetNewThreadNum() const
{
    return m_NewThreadNum;
}


// 文字列をShift-JISにエンコードする
QByteArray Poster::encodeStringToShiftJIS(const QString &str)
{
    // QtのShift-JIS (CP932) では変換できない文字を、同じ字形の変換可能な文字に置き換える
    static const std::pair<char16_t, char16_t> replacements[] = {
        {0x301C, 0xFF5E},   // 〜 (波ダッシュ)
        {0x2212, 0xFF0D},   // − (マイナス記号)
        {0x2014, 0x2015},   // — (ダッシュ)
        {0x2016, 0x2225},   // ‖ (双柱)
        {0x00A2, 0xFFE0},   // ¢
        {0x00A3, 0xFFE1},   // £
        {0x00AC, 0xFFE2},   // ¬
    };

    QString text = str;
    for (const auto &[from, to] : replacements) {
        text.replace(QChar(from), QChar(to));
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QStringEncoder encoder("Shift-JIS");
    return encoder(text);
#else
    QTextCodec *codec = QTextCodec::codecForName("Shift-JIS");
    return codec->fromUnicode(text);
#endif
}


// エンコードされたバイト列をURLエンコードする
[[maybe_unused]] QString Poster::urlEncode(const QByteArray &byteArray)
{
    return QString::fromUtf8(byteArray.toPercentEncoding());
}
