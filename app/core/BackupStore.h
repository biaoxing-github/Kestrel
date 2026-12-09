#pragma once

#include <QByteArray>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QThread>
#include <deque>
#include <optional>

namespace kestrel {

// 备份记录的是用户最后接受的磁盘状态，不是备份写入时重新查询的状态。
struct DiskBaseline {
    bool exists;
    std::optional<qint64> mtimeMs;
    qint64 size;
};

struct BackupMeta {
    int schema = 1;
    QString backupId, workspace, path, encoding, eol;
    bool bom;
    DiskBaseline disk;
    qint64 cursor;
    int firstLine;
    qint32 textVersion;
    qint64 textBytes;
};
struct BackupSnapshot {
    BackupMeta meta;
    QByteArray utf8;
};

// 只管理本机崩溃快照；调用入口在 UI 线程，写/删由同一工作线程保持顺序。
class BackupStore : public QObject {
    Q_OBJECT
public:
    // 与单实例共用完整SID/session/name身份；摘要仅用于稳定目录命名。
    static QString instanceDirectory(const QString& backupRoot, const QString& instanceIdentity);
    // 服务名和备份目录共用同一工作区身份，避免规范化口径漂移。
    static QString workspaceKey(const QString& root);
    explicit BackupStore(QString directory, QObject* parent = nullptr);
    ~BackupStore() override;
    QList<BackupMeta> scan(const QString& workspace);
    std::optional<BackupSnapshot> read(const QString& workspace, const QString& backupId);
    void write(BackupSnapshot snapshot);
    void discard(const QString& workspace, const QString& backupId);
    // 排空已经入队的动作，不主动生成退出快照；下一次写入可再次懒启动工作者。
    void finish();
signals:
    void written(const QString& backupId, qint32 textVersion);
    void failed(const QString& path, const QString& operation, const QString& reason);

private:
    struct Operation {
        QString file;
        std::optional<BackupSnapshot> snapshot;
    };
    QString filePath(const QString& workspace, const QString& backupId) const;
    void enqueue(Operation operation);
    void drain();
    void report(const QString& path, const QString& operation, const QString& reason);
    QString m_directory;
    QThread m_thread;
    QObject* m_worker = nullptr;
    QMutex m_mutex;
    std::deque<Operation> m_queue;
    bool m_scheduled = false;
};
} // namespace kestrel
