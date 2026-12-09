#pragma once

#include <QLockFile>
#include <QString>

namespace kestrel {
// 一次运行一份目录；活动锁放在目录外，清理者可持锁删除旧目录。
class ProcessLogs {
public:
    explicit ProcessLogs(const QString& root);
    QString directory() const { return m_directory; }
    QString error() const { return m_error; }
    void prune();
private:
    QString m_root, m_directory, m_error;
    QLockFile m_lock;
};
} // namespace kestrel
