#include "core/Session.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <memory>
#include <utility>

namespace kestrel {

namespace {
QString readState(const QString& path, QJsonObject& data)
{
    QFile file(path);
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly)) return file.errorString();
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError) return error.errorString();
    if (!doc.isObject()) return QStringLiteral("状态必须是JSON对象");
    data = doc.object();
    return {};
}

QString workspaceEntry(const QJsonObject& object, const QString& root)
{
    if (object.contains(root)) return root;
    const auto normalized = Session::workspacePath(root);
    if (object.contains(normalized)) return normalized;
    for (auto it = object.begin(); it != object.end(); ++it)
        if (Session::workspacePath(it.key()) == normalized) return it.key();
    return normalized;
}
} // namespace

Session::Session(QString path, QObject* parent)
    : QObject(parent), m_path(std::move(path)), m_worker(new QObject)
{
    m_error = readState(m_path, m_data);
    if (!m_error.isEmpty()) qWarning().noquote() << "state.json读取失败：" << m_error;
    m_thread.setObjectName("session");
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.start();
}

Session::~Session()
{
    // 产品关闭入口已经异步排空；析构不能丢掉剩余写入。
    QMetaObject::invokeMethod(m_worker, [this] { m_thread.quit(); }, Qt::QueuedConnection);
    m_thread.wait();
}

QString Session::workspacePath(const QString& root)
{
    return root.isEmpty() ? QString{} : QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(root).absoluteFilePath())).toCaseFolded();
}

QJsonValue Session::workspaceValue(const QString& key, const QString& root) const
{
    const auto object = m_data.value(key).toObject();
    return object.value(workspaceEntry(object, root));
}

quint64 Session::submit(std::function<void(QJsonObject&)> change, std::function<void()> atCommit)
{
    const auto operation = ++m_operation;
    QMetaObject::invokeMethod(m_worker, [this, operation, change = std::move(change), atCommit = std::move(atCommit)] {
        QJsonObject data;
        QString error;
        if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) error = QStringLiteral("无法建立状态目录");
        auto lock = std::make_shared<QLockFile>(m_path + ".lock");
        lock->setStaleLockTime(0);
        if (error.isEmpty() && !lock->tryLock(3000)) error = QStringLiteral("无法取得状态锁（错误%1）").arg(int(lock->error()));
        if (error.isEmpty()) error = readState(m_path, data);
        if (error.isEmpty() && change) {
            const auto before = data;
            change(data);
            if (data != before) {
                QSaveFile file(m_path);
                const auto bytes = QJsonDocument(data).toJson();
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) error = file.errorString();
            }
        }
        if (atCommit) {
            // 锁随完成消息交给UI；后台不等UI，UI也不等磁盘。交接完成再让其他进程提交。
            QMetaObject::invokeMethod(this, [this, operation, data, error, lock, atCommit] {
                if (error.isEmpty()) atCommit();
                if (lock->isLocked()) lock->unlock();
                publish(operation, data, error);
            }, Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(this, [this, operation, data, error] { publish(operation, data, error); }, Qt::QueuedConnection);
        }
    }, Qt::QueuedConnection);
    return operation;
}

void Session::publish(quint64 operation, const QJsonObject& data, const QString& error)
{
    m_error = error;
    if (error.isEmpty()) {
        QStringList keys;
        for (auto it = data.begin(); it != data.end(); ++it)
            if (m_data.value(it.key()) != it.value()) keys.append(it.key());
        for (auto it = m_data.begin(); it != m_data.end(); ++it)
            if (!data.contains(it.key())) keys.append(it.key());
        m_data = data;
        if (!keys.isEmpty()) emit changed(keys);
    } else {
        qWarning().noquote() << "state.json提交失败：" << error;
        emit failed(QStringLiteral("保存状态失败：%1：%2").arg(m_path, error));
    }
    emit committed(operation, error);
}

quint64 Session::setValue(const QString& key, const QJsonValue& value)
{
    return setValues({{key, value}});
}

quint64 Session::setValues(const QJsonObject& values)
{
    return submit([values](QJsonObject& data) {
        for (auto it = values.begin(); it != values.end(); ++it) data.insert(it.key(), it.value());
    });
}

quint64 Session::update(const QString& key, std::function<QJsonValue(const QJsonValue&)> change, std::function<void()> atCommit)
{
    return submit([key, change = std::move(change)](QJsonObject& data) { data.insert(key, change(data.value(key))); }, std::move(atCommit));
}

quint64 Session::setWorkspaceValue(const QString& key, const QString& root, const QJsonValue& value)
{
    return updateWorkspaceValue(key, root, [value](const QJsonValue&) { return value; });
}

quint64 Session::updateWorkspaceValue(const QString& key, const QString& root, std::function<QJsonValue(const QJsonValue&)> change)
{
    const auto normalized = workspacePath(root);
    return update(key, [this, key, normalized, root, change = std::move(change)](const QJsonValue& current) {
        auto object = current.toObject();
        const auto selected = workspaceEntry(object, root);
        const auto before = object.value(selected);
        QStringList aliases;
        bool conflict = false;
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (workspacePath(it.key()) != normalized) continue;
            aliases.append(it.key());
            conflict |= it.value() != before;
        }
        if (conflict) {
            const auto warning = QStringLiteral("状态%1存在大小写不同且内容冲突的项目键，已保留并使用%2；请检查%3").arg(key, selected, m_path);
            qWarning().noquote() << warning;
            QMetaObject::invokeMethod(this, [this, warning] { emit message(warning); }, Qt::QueuedConnection);
        } else {
            for (const auto& alias : aliases) object.remove(alias);
        }
        object.insert(conflict ? selected : normalized, change(before));
        return object;
    });
}

quint64 Session::addToSet(const QString& key, const QJsonValue& value)
{
    return update(key, [value](const QJsonValue& current) {
        auto list = current.toArray();
        if (!list.contains(value)) list.append(value);
        return list;
    });
}

quint64 Session::reload()
{
    return submit({});
}

void Session::whenIdle(std::function<void(const QString&)> callback)
{
    const auto lastQueued = m_operation;
    const auto operation = reload();
    auto connection = std::make_shared<QMetaObject::Connection>();
    // 已发布的提交不再发信号；每个屏障独立收集其调用窗口内的错误，互不消费。
    *connection = connect(this, &Session::committed, this, [this, lastQueued, operation, callback = std::move(callback), connection, pendingError = QString{}](quint64 id, const QString& error) mutable {
        if (id <= lastQueued && !error.isEmpty()) pendingError = error;
        if (id != operation) return;
        disconnect(*connection);
        const auto failure = error.isEmpty() ? pendingError : error;
        callback(failure);
    });
}

} // namespace kestrel
