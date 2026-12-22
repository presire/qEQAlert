#ifndef HTMLFETCHER_H
#define HTMLFETCHER_H

#include <QObject>
#include <QCoreApplication>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <memory>


class HtmlFetcher : public QObject
{
    Q_OBJECT

private:  // Variables
    QNetworkAccessManager                   &m_Manager;                             // スレッドのURLにアクセスする共有ネットワークオブジェクト (所有者は呼び出し元)
    QString                                 m_ThreadPath,                           // スレッドのパス
                                            m_ThreadNum;                            // スレッド番号
    QString                                 m_Element;                              // XPathを使用して取得するエレメント

private:  // Methods
    int fetchElement(const QByteArray &data, const QString &_xpath,                 // 取得したHTMLから、特定の属性を取得する
                     bool bShiftJIS);
    xmlXPathObjectPtr getNodeset(xmlDocPtr doc, const xmlChar *xpath);              // ダウンロードしたHTMLの内容から特定の属性の値を取得する

public:   // Methods
    explicit HtmlFetcher(QNetworkAccessManager &manager, QObject *parent = nullptr);
    ~HtmlFetcher() override;
    static bool isNetworkError(const QNetworkReply *reply);                         // ネットワーク層のエラーかどうかを確認する
    static QString decode(const QByteArray &data, bool bShiftJIS);                  // Shift-JISまたはUTF-8のバイト列をデコードする

    // 戻り値  0 : 成功
    //         1 : HTTP 404 または 410 (ページが存在しない)
    //        -1 : その他のHTTPエラー、HTMLのパースまたはXPathの失敗
    //        -2 : ネットワーク層のエラー (タイムアウト、接続断等)
    int     fetch(const QUrl &url, bool redirect, const QString &_xpath,            // Webページにアクセスして、特定の属性を取得する
                  bool bShiftJIS = false);
    int     fetchData(const QUrl &url, bool redirect, QByteArray &data);            // Webページにアクセスして、本文を取得する (戻り値はfetch()と同じ)
    int     extractThreadPath(const QString &htmlContent, const QString &bbs);      // 新規作成したスレッドからスレッドのパスおよびスレッド番号を抽出する
    int     fetchLastThreadNum(const QUrl &url, bool redirect,                      // 書き込むスレッドの最後尾のレス番号を取得する
                               const QString &_xpath, int elementType);

    [[nodiscard]] QString GetThreadPath() const;                                    // スレッドのパスを取得する
    [[nodiscard]] QString GetThreadNum() const;                                     // スレッド番号を取得する
    [[nodiscard]] QString GetElement() const;                                       // 要素を取得する

signals:

public slots:

};

#endif // HTMLFETCHER_H
