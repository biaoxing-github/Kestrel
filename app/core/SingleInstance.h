#pragma once

#include <QLocalServer>
#include <QLockFile>
#include <QObject>
#include <QQueue>
#include <QStringList>
#include <QTimer>
#include <QJsonObject>
#include <QJsonArray>
#include <functional>
#include <memory>

class QWidget;

namespace kestrel {

// 锁只决定实例归属；本地 socket 负责一次启动请求，不持久化用户数据。
class SingleInstance : public QObject {
    Q_OBJECT
public:
    enum class StartResult { Primary, Forwarded, Failed };

    // 名称包含 Windows 当前用户 SID 和登录会话，不随工作区/版本改变。
    static QString serverName(const QString& instanceName = QStringLiteral("default"));
    SingleInstance(QString serverName, QString lockDirectory, QObject* parent = nullptr);
    // 启动器接收独立argv和cwd；返回旧启动器，宿主结束接管后可原样恢复。
    using ProcessLauncher = std::function<bool(const QString&, const QStringList&, const QString&)>;
    ProcessLauncher setProcessLauncher(ProcessLauncher launcher);
    ~SingleInstance() override;
    // 业务对象建立前调用一次；次进程的连接、问候和确认共用三秒期限。
    StartResult start(const QString& cwd, const QStringList& args, const QString& fallbackRoot = {});
    QString errorString() const;
    QString root() const { return m_root; }
    QString serviceName() const { return m_name; }
    QString projectService(const QString& root) const;
    // 先预留目标锁；已开项目只激活，调用方保持当前项目和任务。
    enum class Reservation { Acquired, ActivatedOther, Failed };
    Reservation reserveProject(const QString& root);
    bool commitProject();
    void cancelProject();
    bool pauseForSwitch(QWidget* parent);
    void openInNewWindow(const QString& path);
    // 确认退出后异步回收任务/语言服务和状态，成功才注销项目。
    void setCloseHandler(std::function<void(std::function<void(const QString&)>)> handler);
    void setReady();
    // 主窗口完成保存确认后再检查已ACK的排队请求；取消退出恢复窗口继续派发。
    void watchWindow(QWidget* window);

signals:
    // 前置不等模态框关闭；实际打开按下面的信号串行交付。
    void activationRequested();
    void openRequested(const QString& cwd, const QStringList& args);
    // 退出选择框仍在接收请求，列表必须随每次入队更新。
    void pendingChanged();
    void message(const QString& text);

private:
    friend class Workspace;
    struct Request {
        QString cwd;
        QStringList args;
    };
    StartResult forward(const QString& name, const QJsonObject& request, QLockFile* takeover, int timeoutMs = 3000);
    bool listen();
    bool writeRegistration();
    bool writeRegistration(const QString& name, const QString& root);
    // 先备齐可能失败的监听/登记，再提交MRU；commitProject只做已准备资源的交接。
    bool prepareProject();
    void unregister();
    QJsonArray liveInstances();
    void becameActive();
    void acceptConnections();
    void dispatch();

    QString m_name;
    QString m_namespace, m_root, m_reservedRoot;
    QString m_lockDirectory;
    std::unique_ptr<QLockFile> m_lock, m_reservedLock;
    std::unique_ptr<QLocalServer> m_server, m_reservedServer;
    QQueue<Request> m_pending;
    QTimer m_dispatch;
    QString m_error;
    bool m_started = false;
    bool m_ready = false;
    bool m_dispatching = false;
    bool m_stopping = false;
    bool m_confirmingExit = false;
    bool m_paused = false;
    ProcessLauncher m_launcher;
    std::function<void(std::function<void(const QString&)>)> m_closeHandler;
};

} // namespace kestrel
