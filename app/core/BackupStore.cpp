#include "core/BackupStore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QSaveFile>
#include <algorithm>

namespace kestrel {
namespace {

QJsonObject metadata(const BackupMeta& m)
{
    return {
        {"schema", m.schema},
        {"backupId", m.backupId},
        {"workspace", m.workspace},
        {"path", m.path},
        {"encoding", m.encoding},
        {"bom", m.bom},
        {"eol", m.eol},
        {"disk", QJsonObject{{"exists", m.disk.exists},
                             {"mtimeMs", m.disk.mtimeMs ? QJsonValue(*m.disk.mtimeMs) : QJsonValue(QJsonValue::Null)},
                             {"size", m.disk.size}}},
        {"cursor", m.cursor},
        {"firstLine", m.firstLine},
        {"textVersion", m.textVersion},
        {"textBytes", m.textBytes}};
}

std::optional<BackupMeta> parseMetadata(const QByteArray& line)
{
    QJsonParseError error;
    const auto json = QJsonDocument::fromJson(line, &error);
    const auto o = json.object();
    const auto disk = o.value("disk").toObject();
    if (error.error != QJsonParseError::NoError || o.value("schema").toInt() != 1 || !o.value("backupId").isString() ||
        !o.value("workspace").isString() || !o.value("path").isString() || !o.value("encoding").isString() ||
        !o.value("bom").isBool() || !o.value("eol").isString() || !disk.value("exists").isBool() ||
        !disk.value("size").isDouble() || !(disk.value("mtimeMs").isDouble() || disk.value("mtimeMs").isNull()) ||
        !o.value("cursor").isDouble() || !o.value("firstLine").isDouble() || !o.value("textVersion").isDouble() ||
        !o.value("textBytes").isDouble())
        return std::nullopt;
    return BackupMeta{1,
                      o.value("backupId").toString(),
                      o.value("workspace").toString(),
                      o.value("path").toString(),
                      o.value("encoding").toString(),
                      o.value("eol").toString(),
                      o.value("bom").toBool(),
                      {disk.value("exists").toBool(),
                       disk.value("mtimeMs").isNull() ? std::nullopt : std::optional(disk.value("mtimeMs").toInteger()),
                       disk.value("size").toInteger()},
                      o.value("cursor").toInteger(),
                      o.value("firstLine").toInt(),
                      o.value("textVersion").toInt(),
                      o.value("textBytes").toInteger()};
}

} // namespace

QString BackupStore::workspaceKey(const QString& root)
{
    const auto normalized =
        root.isEmpty() ? QStringLiteral("<no-workspace>")
                       : QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(root).absoluteFilePath())).toCaseFolded();
    return QString::fromLatin1(QCryptographicHash::hash(normalized.toUtf8(), QCryptographicHash::Sha1).toHex());
}
QString BackupStore::instanceDirectory(const QString& backupRoot, const QString& instanceIdentity)
{
    const auto key =
        QCryptographicHash::hash(instanceIdentity.toCaseFolded().toUtf8(), QCryptographicHash::Sha1).toHex();
    return QDir(backupRoot).filePath("instances/" + QString::fromLatin1(key));
}

BackupStore::BackupStore(QString directory, QObject* parent)
    : QObject(parent)
    , m_directory(std::move(directory))
{
}
BackupStore::~BackupStore()
{
    finish();
}
QString BackupStore::filePath(const QString& workspace, const QString& backupId) const
{
    return QDir(m_directory).filePath(workspaceKey(workspace) + '/' + backupId + ".bak");
}
void BackupStore::report(const QString& path, const QString& operation, const QString& reason)
{
    qWarning().noquote() << "崩溃备份" << operation << "失败：" << path << reason;
    emit failed(path, operation, reason);
}
QList<BackupMeta> BackupStore::scan(const QString& workspace)
{
    QList<BackupMeta> result;
    struct Record { BackupMeta meta; QDateTime written; };
    QHash<QString, QList<Record>> groups;
    const QDir directory(QDir(m_directory).filePath(workspaceKey(workspace)));
    for (const auto& info : directory.entryInfoList({"*.bak"}, QDir::Files, QDir::Name)) {
        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly)) {
            report(file.fileName(), "读取", file.errorString());
            continue;
        }
        const auto line = file.readLine();
        auto meta = parseMetadata(line);
        if (!line.endsWith('\n') || !meta || meta->backupId != info.completeBaseName()) {
            report(file.fileName(), "读取", "元数据损坏或格式不受支持");
            continue;
        }
        if (workspaceKey(meta->workspace) != workspaceKey(workspace)) {
            qWarning().noquote() << "跳过其他工作区的崩溃备份：" << file.fileName() << meta->workspace;
            continue;
        }
        const auto path = QDir::cleanPath(QDir::fromNativeSeparators(meta->path)).toCaseFolded();
        groups[path].append({*meta, info.lastModified()});
    }
    for (const auto& records : std::as_const(groups)) {
        const auto latest = std::max_element(records.begin(), records.end(),
            [](const Record& a, const Record& b) { return a.written < b.written; });
        // textVersion 仅在原进程内递增；跨进程只能用已提交备份文件的写入时间。
        if (std::count_if(records.begin(), records.end(),
                         [&](const Record& r) { return r.written == latest->written; }) != 1) {
            report(latest->meta.path, "恢复", "多份备份的最后写入时间相同，已全部保留，需手工选择");
            continue;
        }
        // 有多个版本时，先确认最新正文可读，再清理旧份，不能删掉唯一可读内容。
        if (records.size() > 1 && !read(workspace, latest->meta.backupId))
            continue;
        result.append(latest->meta);
        for (const auto& record : records)
            if (&record != &*latest)
                discard(workspace, record.meta.backupId);
    }
    std::sort(result.begin(), result.end(), [](const BackupMeta& a, const BackupMeta& b) {
        return a.backupId < b.backupId;
    });
    return result;
}
std::optional<BackupSnapshot> BackupStore::read(const QString& workspace, const QString& backupId)
{
    QFile file(filePath(workspace, backupId));
    if (!file.open(QIODevice::ReadOnly)) {
        report(file.fileName(), "读取", file.errorString());
        return std::nullopt;
    }
    const auto line = file.readLine();
    auto meta = parseMetadata(line);
    if (meta && workspaceKey(meta->workspace) != workspaceKey(workspace)) {
        qWarning().noquote() << "跳过其他工作区的崩溃备份：" << file.fileName() << meta->workspace;
        return std::nullopt;
    }
    auto bytes = file.readAll();
    if (!line.endsWith('\n') || !meta || meta->backupId != backupId || meta->textBytes != bytes.size() ||
        !bytes.isValidUtf8() || file.error() != QFileDevice::NoError) {
        report(file.fileName(), "读取", "备份元数据、正文长度或 UTF-8 无效");
        return std::nullopt;
    }
    return BackupSnapshot{*meta, std::move(bytes)};
}
void BackupStore::write(BackupSnapshot snapshot)
{
    const auto file = filePath(snapshot.meta.workspace, snapshot.meta.backupId);
    enqueue({file, std::move(snapshot)});
}
void BackupStore::discard(const QString& workspace, const QString& backupId)
{
    enqueue({filePath(workspace, backupId), std::nullopt});
}
void BackupStore::enqueue(Operation operation)
{
    if (!m_worker) {
        m_worker = new QObject;
        m_worker->moveToThread(&m_thread);
        connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
        m_thread.start();
    }
    QMutexLocker lock(&m_mutex);
    if (operation.snapshot) {
        for (auto it = m_queue.rbegin(); it != m_queue.rend(); ++it) {
            if (it->file != operation.file)
                continue;
            // 同一文档只保留最新待写；遇到删除屏障不能跨过去合并。
            if (it->snapshot) {
                it->snapshot = std::move(operation.snapshot);
                return;
            }
            break;
        }
    }
    m_queue.push_back(std::move(operation));
    if (!m_scheduled) {
        m_scheduled = true;
        QMetaObject::invokeMethod(m_worker, [this] { drain(); }, Qt::QueuedConnection);
    }
}
void BackupStore::drain()
{
    for (;;) {
        Operation op;
        {
            QMutexLocker lock(&m_mutex);
            if (m_queue.empty()) {
                m_scheduled = false;
                return;
            }
            op = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (!op.snapshot) {
            if (QFileInfo::exists(op.file) && !QFile::remove(op.file))
                report(op.file, "删除", "无法删除备份文件");
            continue;
        }
        QSaveFile file(op.file);
        if (!QDir().mkpath(QFileInfo(op.file).absolutePath())) {
            report(op.file, "写入", "无法创建备份目录");
            continue;
        }
        const auto header = QJsonDocument(metadata(op.snapshot->meta)).toJson(QJsonDocument::Compact) + '\n';
        if (!file.open(QIODevice::WriteOnly) || file.write(header) != header.size() ||
            file.write(op.snapshot->utf8) != op.snapshot->utf8.size() || !file.commit()) {
            report(op.file, "写入", file.errorString());
            continue;
        }
        emit written(op.snapshot->meta.backupId, op.snapshot->meta.textVersion);
    }
}
void BackupStore::finish()
{
    if (!m_worker)
        return;
    QMetaObject::invokeMethod(m_worker, [] {}, Qt::BlockingQueuedConnection);
    m_thread.quit();
    m_thread.wait();
    m_worker = nullptr;
}
} // namespace kestrel
