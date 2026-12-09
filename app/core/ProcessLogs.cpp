#include "core/ProcessLogs.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>

namespace kestrel {
namespace {
QString runDirectory(const QString& root)
{
    return QDir(root).filePath(QDateTime::currentDateTimeUtc().toString("yyyyMMddTHHmmsszzzZ") + '-' + QString::number(QCoreApplication::applicationPid()));
}
} // namespace

ProcessLogs::ProcessLogs(const QString& root)
    : m_root(root), m_directory(runDirectory(root)), m_lock(m_directory + ".lock")
{
    m_lock.setStaleLockTime(0);
    if (!QDir().mkpath(m_root) || !m_lock.tryLock(0) || !QDir().mkpath(m_directory))
        m_error = QStringLiteral("无法建立本进程日志目录：%1（锁错误%2）").arg(m_directory).arg(int(m_lock.error()));
}

void ProcessLogs::prune()
{
    const QDir root(m_root);
    const auto directories = root.entryList({"????????T??????*Z-*"}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
    int ended = 0;
    for (const auto& name : directories) {
        QLockFile lock(root.filePath(name + ".lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock(0)) {
            if (lock.error() != QLockFile::LockFailedError) qWarning().noquote() << "无法核对日志锁：" << lock.fileName();
            continue;
        }
        if (++ended <= 10) continue;
        if (!QDir(root.filePath(name)).removeRecursively()) qWarning().noquote() << "清理日志目录失败：" << root.filePath(name);
    }
}
} // namespace kestrel
