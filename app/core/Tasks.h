#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSize>
#include <functional>

namespace kestrel {
class CoreBridge;
class Workspace;
class Documents;
class FileEvents;
class Lsp;
class Settings;
class Session;

struct TaskResources {
    QString tasksFile;
};

// 门面只编排保存和用户动作；识别/模板/进程树在 Rust，界面不读任务文件。
class Tasks : public QObject {
    Q_OBJECT
public:
    Tasks(CoreBridge&, Workspace&, Documents&, Settings&, Session&, QObject* parent = nullptr);
    Tasks(CoreBridge&, Workspace&, Documents&, Settings&, Session&, const TaskResources&, QObject* parent = nullptr);
    ~Tasks() override;
    void setCurrentFile(const QString& path);
    void refresh();
    void run(const QString& taskId, const QSize& terminalCells);
    void runLast(const QSize& terminalCells);
    void build(const QSize& terminalCells);
    void stop(quint64 runId);
    void closeSession(std::function<void()> completed);
    // 状态提交失败时重新接续已回收的原会话，不自动运行任务。
    void open();
    // 仅返回当前工作区已载入的成功配置，不触发工具探测。
    QJsonArray cmakeContexts() const;

signals:
    void listChanged(quint64 gen, const QJsonArray& items);
    void stateChanged(const QJsonObject& state);
    void buildSelectionRequested(quint64 gen, const QJsonArray& items);
    void message(const QString& text);
    void cmakeContextsChanged(const QJsonArray& contexts);

private slots:
    // main 将唯一 FileEvents 的已过滤批次接入；不是 UI 公开调用接口。
    void consumeFileChanges(const QJsonObject& batch);

private:
    enum class Action { None, Run, Last, Build };
    void configure();
    void request(Action action, const QString& taskId, const QSize& cells, const QJsonObject& previous = {});
    void continueAction();
    QJsonObject item(const QString& id) const;
    bool saveProject(const QJsonObject& task);
    CoreBridge& m_bridge;
    Workspace& m_workspace;
    Documents& m_documents;
    Settings& m_settings;
    Session& m_session;
    TaskResources m_resources;
    quint64 m_epoch = 0, m_gen = 0;
    QString m_file, m_listFile;
    QJsonArray m_items;
    QHash<quint64, QJsonObject> m_runs; // 退出按运行身份，不按列表代号丢弃。
    Action m_action = Action::None;
    QString m_taskId;
    QSize m_cells;
    QJsonObject m_previous; // 运行前保存后再识别，不能执行被替换的新命令。
    bool m_listPending = false; // 含Action::None；旧文件回复到达后以新文件接续同一动作。
};

// main与自检共用任务、文档、文件事件和LSP之间的接线。
void connectTaskRuntime(Documents&, Tasks&, Lsp&);
void connectTaskRuntime(FileEvents&, Tasks&);
} // namespace kestrel
