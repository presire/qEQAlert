#include <QtGlobal>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    #include <QStringEncoder>
#else
    #include <QTextCodec>
#endif

#include <iostream>
#include "HtmlFetcher.h"


HtmlFetcher::HtmlFetcher(QNetworkAccessManager &manager, QObject *parent) : QObject{parent}, m_Manager(manager)
{
}


HtmlFetcher::~HtmlFetcher() = default;


// ネットワーク層のエラーかどうかを確認する (HTTPステータスによるエラーは含まない)
// HTTP/2の接続やストリームをサーバが拒否した場合は、ProtocolUnknownErrorまたはProtocolFailureになる
bool HtmlFetcher::isNetworkError(const QNetworkReply *reply)
{
    const auto error = reply->error();

    return (error != QNetworkReply::NoError && error <= QNetworkReply::UnknownNetworkError) ||
           error == QNetworkReply::ProtocolUnknownError || error == QNetworkReply::ProtocolFailure;
}


// Shift-JISまたはUTF-8のバイト列をデコードする
QString HtmlFetcher::decode(const QByteArray &data, bool bShiftJIS)
{
    if (!bShiftJIS) return QString::fromUtf8(data);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QStringDecoder decoder("Shift-JIS");
    return decoder.decode(data);
#else
    return QTextCodec::codecForName("Shift-JIS")->toUnicode(data);
#endif
}


// Webページにアクセスして、特定の属性を取得する
int HtmlFetcher::fetch(const QUrl &url, bool redirect, const QString &_xpath, bool bShiftJIS)
{
    QByteArray data;
    const int  iRet = fetchData(url, redirect, data);
    if (iRet) return iRet;

    // 本文の一部を取得
    return fetchElement(data, _xpath, bShiftJIS);
}


// Webページにアクセスして、本文を取得する
int HtmlFetcher::fetchData(const QUrl &url, bool redirect, QByteArray &data)
{
    // リダイレクトを自動的にフォロー
    QNetworkRequest request(url);

    if (redirect) {
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, true);
    }

    // タイムアウトを10[秒]に設定
    request.setTransferTimeout(10000);

    // 書き込み時に取得したクッキーは送信しない
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);

    // 投稿直後の確認で、途中のキャッシュが返す古い内容を使用しないようにする
    request.setRawHeader("Cache-Control", "no-cache");

    auto pReply = m_Manager.get(request);

    // レスポンス待機
    QEventLoop loop;
    QObject::connect(pReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    if (pReply->error() != QNetworkReply::NoError) {
        // ステータスコードの確認
        int           statusCode    = pReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool    bNetworkError = isNetworkError(pReply);
        const QString errorString   = pReply->errorString();
        pReply->deleteLater();

        // 半開状態のHTTP/2接続が残ると以降の通信が全て失敗するため、接続キャッシュを破棄する
        if (bNetworkError) m_Manager.clearConnectionCache();

        if (statusCode == 404 || statusCode == 410) {
            // 該当スレッドが存在しない(落ちている)場合
            return 1;
        }

        std::cerr << "エラー : " << errorString.toStdString() << std::endl;

        return bNetworkError ? -2 : -1;
    }

    data = pReply->readAll();
    pReply->deleteLater();

    return 0;
}


// ダウンロードしたHTMLの内容から特定の属性の値を取得する
int HtmlFetcher::fetchElement(const QByteArray &data, const QString &_xpath, bool bShiftJIS)
{
    const QString htmlContent = decode(data, bShiftJIS);

    // libxml2の初期化
    xmlInitParser();
    LIBXML_TEST_VERSION

    // 文字列からHTMLドキュメントをパース
    // libxml2ではエンコーディングの自動判定において問題があるため、エンコーディングを明示的に指定する
    xmlDocPtr doc = htmlReadDoc((const xmlChar*)htmlContent.toStdString().c_str(), nullptr, "UTF-8", HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING);
    if (doc == nullptr) {
        std::cerr << QString("エラー: スレッドURLからHTMLのパースに失敗しました").toStdString() << std::endl;
        return -1;
    }

    // XPathで特定の要素を検索
    const QByteArray xpath = _xpath.toUtf8();
    xmlXPathObjectPtr result = getNodeset(doc, reinterpret_cast<const xmlChar*>(xpath.constData()));
    if (result == nullptr) {
        std::cerr << QString("エラー: スレッドURLからノードの取得に失敗しました").toStdString() << std::endl;
        xmlFreeDoc(doc);
        return -1;
    }

    // 結果のノードセットからテキストを取得
    xmlNodeSetPtr nodeset = result->nodesetval;
    QString content = "";

    for (auto i = 0; i < nodeset->nodeNr; ++i) {
        xmlNodePtr cur = nodeset->nodeTab[i]->xmlChildrenNode;
        while (cur != nullptr) {
            if (cur->type == XML_TEXT_NODE) {
                auto buffer = QString(((const char*)cur->content));
                content.append(buffer);
            }
            cur = cur->next;
        }
    }

    // 要素を取得
    m_Element = content;

    xmlXPathFreeObject(result);
    xmlFreeDoc(doc);

    return 0;
}


xmlXPathObjectPtr HtmlFetcher::getNodeset(xmlDocPtr doc, const xmlChar *xpath)
{
    xmlXPathContextPtr context = xmlXPathNewContext(doc);
    if (context == nullptr) {
        std::cerr << QString("エラー: XPathコンテキストの作成に失敗しました").toStdString() << std::endl;
        std::cerr << QString("理由: メモリ不足か、無効なドキュメントが渡された可能性があります").toStdString() << std::endl;
        std::cerr << QString("対処法: システムのメモリ状況を確認して、ドキュメントが正しく初期化されているか確認してください").toStdString() << std::endl;
        return nullptr;
    }

    xmlXPathObjectPtr result = xmlXPathEvalExpression(xpath, context);
    xmlXPathFreeContext(context);
    if (result == nullptr) {
        std::cerr << QString("エラー: XPath式の評価に失敗しました").toStdString() << std::endl;
        std::cerr << QString("理由: 無効なXPath式 または 評価中にエラーが発生した可能性があります").toStdString() << std::endl;
        std::cerr << QString("対処法: 以下を確認してください: ").toStdString() << std::endl;
        std::cerr << QString("  1. XPath式の構文が正しいかどうかを確認する").toStdString() << std::endl;
        std::cerr << QString("  2. 式で参照している要素やノードがXMLドキュメント内に存在するかどうかを確認する").toStdString() << std::endl;
        std::cerr << QString("  3. 名前空間が適切に定義されているかどうかを確認する (名前空間を使用している場合)").toStdString() << std::endl;
        std::cerr << QString("XPath式: %1").arg(QString::fromUtf8(reinterpret_cast<const char*>(xpath))).toStdString() << std::endl;
        return nullptr;
    }

    if (xmlXPathNodeSetIsEmpty(result->nodesetval)) {
        xmlXPathFreeObject(result);
        std::cerr << QString("取得した要素が空です").toStdString() << std::endl;
        return nullptr;
    }

    return result;
}


// 新規作成および書き込みしたスレッドからスレッドのパスおよびスレッド番号を取得する
int HtmlFetcher::extractThreadPath(const QString &htmlContent, const QString &bbs)
{
    // HTMLコンテンツをパース
    htmlDocPtr doc = htmlReadDoc((const xmlChar*)htmlContent.toStdString().c_str(), nullptr, "UTF-8", HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING);

    // XPathコンテキストを作成
    xmlXPathContextPtr context = xmlXPathNewContext(doc);

    // http-equivが"Refresh"であるmetaタグを見つけるXPathクエリ
    xmlXPathObjectPtr result = xmlXPathEvalExpression((xmlChar*)"//meta[@http-equiv='Refresh']", context);

    if(result != nullptr && result->nodesetval != nullptr) {
        for(int i = 0; i < result->nodesetval->nodeNr; i++) {
            xmlNodePtr node = result->nodesetval->nodeTab[i];

            // content属性を取得
            xmlChar* content = xmlGetProp(node, (xmlChar*)"content");
            if (content == nullptr) continue;

            std::string contentStr((char*)content);
            xmlFree(content);

            // URLからスレッドパスを抽出
            /// まず、URLの部分を抽出
            /// <数値>;URL=/<ディレクトリ名  例. /path/to/test/read.cgi>/<BBS名>/<スレッド番号  例.  15891277>/<その他スレッドの情報  例. l10#bottom>
            QString url(contentStr.c_str());
            static QRegularExpression re1("URL=(.*)");
            QRegularExpressionMatch urlMatch = re1.match(url);
            if (urlMatch.hasMatch()) {
                // 1番目のキャプチャグループ (URL以降の文字列) を取得
                url = urlMatch.captured(1);
            }

            /// 次に、抽出したURLの部分からスレッドのパスを抽出
            /// 正規表現パターン : 最後の "/" 以前を取得する
            static QRegularExpression regExThreadPath("^(.+/)[^/]+");
            QRegularExpressionMatch MatchThreadPath = regExThreadPath.match(url);
            if (MatchThreadPath.hasMatch()) {
                m_ThreadPath = MatchThreadPath.captured(1);

#ifdef _DEBUG
                std::cout << QString("スレッドのパス : %1").arg(m_ThreadPath).toStdString() << std::endl;
#endif
            }

            /// さらに、抽出したURLの部分からスレッド番号を抽出
            static QRegularExpression regExThreadNum(QString("/%1/([^/]+)/").arg(bbs));
            QRegularExpressionMatch MatchThreadNum = regExThreadNum.match(url);
            if (MatchThreadNum.hasMatch()) {
                m_ThreadNum = MatchThreadNum.captured(1);

#ifdef _DEBUG
                std::cout << QString("スレッド番号 : %1").arg(m_ThreadNum).toStdString() << std::endl;
#endif
            }

//            /// さらに、抽出したURLの部分からスレッド番号を抽出 (C++標準ライブラリを使用する場合)
//            /// デッドコードではあるが、処理をコメントアウトして一時的に保存する
//            auto urlStr = url.toStdString();
//            std::regex regExThreadNum(QString("/[^/]+/%1/([^/]+)/").arg(bbs).toStdString());
//            std::smatch ThreadNumMatch;
//            if (std::regex_search(urlStr, ThreadNumMatch, regExThreadNum) && ThreadNumMatch.size() > 1) {
//                // スレッド番号を取得
//                m_ThreadNum = ThreadNumMatch[1].str().c_str();

//#ifdef _DEBUG
//                std::cout << "スレッド番号 : " << m_ThreadNum.toStdString() << std::endl;
//#endif
//            }
        }
    }

    xmlXPathFreeObject(result);
    xmlXPathFreeContext(context);
    xmlFreeDoc(doc);

    // スレッドのパスおよびスレッド番号の取得に失敗した場合はエラーとする
    if (m_ThreadPath.isEmpty() && m_ThreadNum.isEmpty()) return -1;

    return 0;
}


// 書き込むスレッドの最後尾のレス番号を取得する
int HtmlFetcher::fetchLastThreadNum(const QUrl &url, bool redirect, const QString &_xpath, int elementType)
{
    // リダイレクトを自動的にフォロー
    QNetworkRequest request(url);

    if (redirect) {
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, true);
    }

    // タイムアウトを10[秒]に設定
    request.setTransferTimeout(10000);

    auto pReply = m_Manager.get(request);

    // レスポンス待機
    QEventLoop loop;
    QObject::connect(pReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    // レスポンスの取得
    if (pReply->error() != QNetworkReply::NoError) {
        std::cerr << QString("エラー : %1").arg(pReply->errorString()).toStdString() << std::endl;
        if (isNetworkError(pReply)) m_Manager.clearConnectionCache();
        pReply->deleteLater();

        return -1;
    }

    QString htmlContent = pReply->readAll();

    // libxml2の初期化
    xmlInitParser();
    LIBXML_TEST_VERSION

    // 文字列からHTMLドキュメントをパース
    // libxml2ではエンコーディングの自動判定において問題があるため、エンコーディングを明示的に指定する
    xmlDocPtr doc = htmlReadDoc((const xmlChar*)htmlContent.toStdString().c_str(), nullptr, "UTF-8", HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING);
    if (doc == nullptr) {
        std::cerr << QString("エラー : HTMLドキュメントのパースに失敗").toStdString() << std::endl;
        pReply->deleteLater();

        return -1;
    }

    // XPathで特定の要素を検索
    const QByteArray xpath = _xpath.toUtf8();
    xmlXPathObjectPtr result = getNodeset(doc, reinterpret_cast<const xmlChar*>(xpath.constData()));
    if (result == nullptr) {
        std::cerr << QString("エラー : ノードの取得に失敗").toStdString() << std::endl;
        xmlFreeDoc(doc);
        pReply->deleteLater();

        return -1;
    }

    // 結果のノードセットから最後尾のレス番号を取得
    m_Element.clear();
    xmlNodeSetPtr nodeset = result->nodesetval;

    /// 最後尾のノードセットを取得する
    xmlNodePtr cur = nodeset->nodeTab[nodeset->nodeNr - 1]->xmlChildrenNode;
    if (cur->type == elementType) {
        auto buffer = QString(((const char*)cur->content));
        m_Element.append(buffer);
    }
    else {
        /// XPathで取得したノードセットが最後尾に1つ多く取得される場合があるため、最後尾から1つ前のノードセットを取得する
        cur = nodeset->nodeTab[nodeset->nodeNr - 2]->xmlChildrenNode;
        if (cur->type == elementType) {
            auto buffer = QString(((const char*)cur->content));
            m_Element.append(buffer);
        }
    }

    // libxml2オブジェクトの破棄
    xmlXPathFreeObject(result);
    xmlFreeDoc(doc);

    pReply->deleteLater();

    return 0;
}


// スレッドのパスを取得する
QString HtmlFetcher::GetThreadPath() const
{
    return m_ThreadPath;
}


// スレッド番号を取得する
QString HtmlFetcher::GetThreadNum() const
{
    return m_ThreadNum;
}


// 要素を取得する
QString HtmlFetcher::GetElement() const
{
    return m_Element;
}
