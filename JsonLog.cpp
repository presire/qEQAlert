#include <cerrno>
#include <cstring>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSaveFile>
#include "JsonLog.h"


namespace
{
    // 壊れたログを同じディレクトリへ複製する (同名ファイルは上書きしない)
    // 元のファイルは、所有者と権限を引き継いで初期化するために残す
    bool backupBrokenFile(const QString &fileName, QString &backupPath)
    {
        const QString timestamp = QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
        const QString basePath  = fileName + ".broken-" + timestamp;

        for (int suffix = 0; ; ++suffix) {
            const QString candidate = suffix == 0 ? basePath : QString("%1-%2").arg(basePath).arg(suffix);
            if (QFileInfo::exists(candidate)) continue;

            if (QFile::copy(fileName, candidate)) {
                backupPath = candidate;
                return true;
            }

            // 名前の衝突で失敗した場合のみ別名を試し、それ以外の失敗は退避失敗とする
            if (!QFileInfo::exists(candidate)) return false;
        }
    }
}


bool JsonLog::readArray(const QString &fileName, QJsonArray &jsonArray, ReadStatus *pStatus)
{
    jsonArray = QJsonArray();
    if (pStatus != nullptr) *pStatus = ReadStatus::Loaded;

    if (!QFileInfo::exists(fileName)) {
        if (pStatus != nullptr) *pStatus = ReadStatus::Missing;
        return true;
    }

    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly)) {
        // 存在確認後に削除された場合もファイル無しとして扱う
        if (!QFileInfo::exists(fileName)) {
            if (pStatus != nullptr) *pStatus = ReadStatus::Missing;
            return true;
        }
        std::cerr << QString("エラー : ログファイルのオープンに失敗しました %1 : %2")
                     .arg(fileName, file.errorString()).toStdString() << std::endl;
        return false;
    }

    const QByteArray jsonData = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        std::cerr << QString("エラー : ログファイルの読み込みに失敗しました %1 : %2")
                     .arg(fileName, file.errorString()).toStdString() << std::endl;
        file.close();
        return false;
    }

    file.close();

    // 0バイトまたは空白のみのファイルは空の配列として扱う
    if (jsonData.trimmed().isEmpty()) {
        if (pStatus != nullptr) *pStatus = ReadStatus::Empty;
        return true;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(jsonData, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
        const QString reason = parseError.error != QJsonParseError::NoError
                                   ? parseError.errorString()
                                   : QString("JSON配列ではありません");

        QString backupPath;
        if (!backupBrokenFile(fileName, backupPath)) {
            std::cerr << QString("エラー : ログファイルが不正です (%1)。退避にも失敗しました : %2")
                         .arg(reason, fileName).toStdString() << std::endl;
            return false;
        }

        // 初期化できない場合は、読み込むたびに退避ファイルが増えないように削除する
        if (!writeArray(fileName, jsonArray)) {
            QFile::remove(backupPath);
            return false;
        }

        std::cerr << QString("警告 : ログファイルが不正なJSON配列のため退避しました (%1)。退避先 : %2")
                     .arg(reason, backupPath).toStdString() << std::endl;
        if (pStatus != nullptr) *pStatus = ReadStatus::Recovered;
        return true;
    }

    jsonArray = document.array();
    if (pStatus != nullptr) *pStatus = ReadStatus::Loaded;
    return true;
}


bool JsonLog::writeArray(const QString &fileName, const QJsonArray &jsonArray)
{
    // QSaveFile は一時ファイルを新しいファイルに置き換えるため、既存ファイルの属性を引き継ぐ
    struct stat st {};
    const QByteArray nativePath = QFile::encodeName(fileName);
    const bool hasExisting = (::stat(nativePath.constData(), &st) == 0);

    QSaveFile file(fileName);
    if (!file.open(QIODevice::WriteOnly)) {
        std::cerr << QString("エラー : ログファイルのオープンに失敗しました %1 : %2")
                     .arg(fileName, file.errorString()).toStdString() << std::endl;
        return false;
    }

    if (hasExisting) {
        const int fd = file.handle();
        if (fd >= 0) {
            // 所有者を変更できない場合 (権限不足等) は警告のみで書き込みを続行する
            if (::fchown(fd, st.st_uid, st.st_gid) != 0) {
                std::cerr << QString("警告 : ログファイルの所有者を引き継げませんでした %1 : %2")
                             .arg(fileName, QString::fromLocal8Bit(std::strerror(errno))).toStdString() << std::endl;
            }
            // fchown でセットビットが解除される場合があるため、権限は所有者変更後に設定する
            if (::fchmod(fd, st.st_mode & 07777) != 0) {
                std::cerr << QString("警告 : ログファイルの権限を引き継げませんでした %1 : %2")
                             .arg(fileName, QString::fromLocal8Bit(std::strerror(errno))).toStdString() << std::endl;
            }
        }
        else {
            std::cerr << QString("警告 : ログファイルの属性を引き継げませんでした (ハンドル取得失敗) : %1")
                         .arg(fileName).toStdString() << std::endl;
        }
    }

    const QByteArray data = QJsonDocument(jsonArray).toJson();
    const qint64 written = file.write(data);
    if (written != static_cast<qint64>(data.size())) {
        std::cerr << QString("エラー : ログファイルの書き込みに失敗しました %1 : %2")
                     .arg(fileName, file.errorString()).toStdString() << std::endl;
        file.cancelWriting();
        return false;
    }

    if (!file.commit()) {
        std::cerr << QString("エラー : ログファイルの確定に失敗しました %1 : %2")
                     .arg(fileName, file.errorString()).toStdString() << std::endl;
        return false;
    }

    return true;
}
