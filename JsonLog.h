#ifndef JSONLOG_H
#define JSONLOG_H

#include <QJsonArray>
#include <QString>


namespace JsonLog
{
    // ログファイルの読込結果
    enum class ReadStatus {
        Loaded,     // JSON配列を読み込んだ
        Missing,    // ファイルが存在しない
        Empty,      // 0バイトまたは空白のみ
        Recovered   // 不正なJSON配列を退避し、空の配列で初期化した
    };

    // ログファイル (JSON配列) を読み込む
    bool readArray(const QString &fileName, QJsonArray &jsonArray, ReadStatus *pStatus = nullptr);

    // ログファイル (JSON配列) を書き込む
    bool writeArray(const QString &fileName, const QJsonArray &jsonArray);
}


#endif // JSONLOG_H
