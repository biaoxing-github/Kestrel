#pragma once

#include <QJsonObject>
#include <QObject>
#include <QThread>
#include <functional>

namespace kestrel {

// 程序自己维护的状态文件 state.json（%LOCALAPPDATA%\Kestrel\state.json），用户不需要手改。
// 用户手写的偏好放 settings.json（Phase 1），两者分开，程序就不必改写带注释的 JSONC。
// 每个提交在文件锁内读取最新状态；本进程只发布已提交的快照。
class Session : public QObject {
    Q_OBJECT
public:
    explicit Session(QString path, QObject* parent = nullptr);
    ~Session() override;

    QJsonValue value(const QString& key) const { return m_data.value(key); }
    QJsonValue workspaceValue(const QString& key, const QString& root) const;
    quint64 setValue(const QString& key, const QJsonValue& value);
    quint64 setValues(const QJsonObject& values);
    quint64 setWorkspaceValue(const QString& key, const QString& root, const QJsonValue& value);
    quint64 updateWorkspaceValue(const QString& key, const QString& root, std::function<QJsonValue(const QJsonValue&)> change);
    // 集合和嵌套对象必须在最新值上修改，不能由旧快照拼成整份对象。
    // atCommit仅用于窗口锁的短交接，在UI线程、state锁释放前执行；不得等待后台或弹框。
    quint64 update(const QString& key, std::function<QJsonValue(const QJsonValue&)> change, std::function<void()> atCommit = {});
    quint64 addToSet(const QString& key, const QJsonValue& value);
    quint64 reload();
    // 排空调用时已经入队的提交；只报告其中尚未完成的失败及屏障重载错误，不复用历史错误。
    void whenIdle(std::function<void(const QString&)> callback);
    QString path() const { return m_path; }
    static QString workspacePath(const QString& root);

signals:
    void committed(quint64 operation, const QString& error);
    void changed(const QStringList& keys);
    void failed(const QString& message);
    void message(const QString& text);

private:
    quint64 submit(std::function<void(QJsonObject&)> change, std::function<void()> atCommit = {});
    void publish(quint64 operation, const QJsonObject& data, const QString& error);
    QString m_path;
    QJsonObject m_data;
    QString m_error;
    quint64 m_operation = 0;
    QThread m_thread;
    QObject* m_worker;
};

} // namespace kestrel
