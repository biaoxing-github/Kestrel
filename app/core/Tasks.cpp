#include "core/Tasks.h"

#include "core/CoreBridge.h"
#include "core/FileEvents.h"
#include "core/Lsp.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <utility>
#include <memory>

namespace kestrel {
namespace {
QString normalized(const QString& path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath())).toCaseFolded();
}
bool inside(const QString& path, const QString& root)
{
    const auto p = normalized(path);
    const auto r = normalized(root);
    return p == r || p.startsWith(r.endsWith('/') ? r : r + '/');
}
bool sameCommand(const QJsonObject& a, const QJsonObject& b)
{
    return a.value("command") == b.value("command") && a.value("cwd") == b.value("cwd") &&
           a.value("env") == b.value("env");
}
} // namespace

Tasks::Tasks(CoreBridge& bridge, Workspace& workspace, Documents& documents, Settings& settings, Session& session,
             QObject* parent)
    : Tasks(bridge, workspace, documents, settings, session, TaskResources{}, parent)
{
}

Tasks::Tasks(CoreBridge& bridge, Workspace& workspace, Documents& documents, Settings& settings, Session& session,
             const TaskResources& resources, QObject* parent)
    : QObject(parent)
    , m_bridge(bridge)
    , m_workspace(workspace)
    , m_documents(documents)
    , m_settings(settings)
    , m_session(session)
    , m_resources(resources)
{
    connect(&workspace, &Workspace::rootChanged, this, [this] { open(); });
    connect(&settings, &Settings::changed, this, &Tasks::configure);
    connect(&documents, &Documents::saved, this, [this](Document* doc) {
        // 保存完成立即使模板失效，不等监听50ms归并，随后运行的列表必须读新磁盘版本。
        consumeFileChanges(
            QJsonObject{{"changes", QJsonArray{QJsonObject{{"path", doc->path()}, {"kind", "modify"}}}}});
    });
    connect(&bridge, &CoreBridge::tasksListed, this, [this](quint64 session, const QJsonObject& list) {
        if (session != m_epoch || list.value("gen").toString().toULongLong() != m_gen)
            return;
        if (list.value("file").toString() != m_file) {
            if (m_listPending)
                request(m_action, m_taskId, m_cells, m_previous);
            return;
        }
        m_listPending = false;
        m_items = list.value("items").toArray();
        m_listFile = m_file;
        for (const auto& value : list.value("errors").toArray()) {
            const auto error = value.toObject();
            const auto text = error.value("path").toString() + "：" + error.value("field").toString() + "：" +
                              error.value("message").toString();
            qWarning().noquote() << text;
            emit message(text);
        }
        const auto generation = m_gen;
        emit listChanged(generation, m_items);
        if (m_gen == generation)
            continueAction();
    });
    connect(&bridge, &CoreBridge::taskStateChanged, this, [this](quint64 session, const QJsonObject& state) {
        if (session != m_epoch)
            return;
        const auto runId = state.value("runId").toString().toULongLong();
        const auto status = state.value("state").toString();
        if (status != "starting" && !m_runs.contains(runId))
            return;
        if (status == "starting") {
            // 重跑已经结束旧树；门面不永久累积同一任务的历史运行状态。
            for (auto it = m_runs.begin(); it != m_runs.end();) {
                if (it.value().value("taskId") == state.value("taskId"))
                    it = m_runs.erase(it);
                else
                    ++it;
            }
        }
        m_runs.insert(runId, state);
        if (status == "running") {
            m_session.setWorkspaceValue("workspace.lastTask", m_workspace.root(),
                QJsonObject{{"id", state.value("taskId")}, {"label", state.value("label")}});
        } else if (status == "failed") {
            emit message(state.value("message").toString());
        }
        const auto context = state.value("cmakeContext").toObject();
        if (!context.isEmpty()) {
            const auto root = normalized(context.value("projectRoot").toString());
            const auto operation = m_session.updateWorkspaceValue("workspace.cmakeBuilds", m_workspace.root(), [root, context](const QJsonValue& value) {
                auto projects = value.toObject();
                if (context.value("valid").toBool())
                    projects.insert(root, QJsonObject{{"configurePreset", context.value("configurePreset")},
                        {"binaryDir", normalized(context.value("binaryDir").toString())}});
                else if (normalized(projects.value(root).toObject().value("binaryDir").toString()) == normalized(context.value("binaryDir").toString()))
                    projects.remove(root);
                return projects;
            });
            auto connection = std::make_shared<QMetaObject::Connection>();
            *connection = connect(&m_session, &Session::committed, this, [this, operation, connection](quint64 id, const QString& error) {
                if (id != operation) return;
                disconnect(*connection);
                if (error.isEmpty()) emit cmakeContextsChanged(cmakeContexts());
            });
        }
        emit stateChanged(state);
    });
    open();
}

Tasks::~Tasks()
{
    m_bridge.core().tasks_close(m_epoch);
}

void Tasks::closeSession(std::function<void()> completed)
{
    const auto epoch = m_epoch;
    m_action = Action::None;
    m_listPending = false;
    ++m_gen;
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(&m_bridge, &CoreBridge::tasksClosed, this, [epoch, completed = std::move(completed), connection](quint64 id) {
        if (id != epoch) return;
        QObject::disconnect(*connection);
        completed();
    });
    m_bridge.core().tasks_close(epoch);
}

void Tasks::open()
{
    if (m_epoch)
        m_bridge.core().tasks_close(m_epoch);
    ++m_epoch;
    ++m_gen;
    m_action = Action::None;
    m_listPending = false;
    m_items = {};
    m_runs.clear();
    m_listFile.clear();
    const auto file = !m_resources.tasksFile.isEmpty() ? m_resources.tasksFile
                      : m_workspace.root().isEmpty()   ? QString{}
                                                       : QDir(m_workspace.root()).filePath(".kestrel/tasks.json");
    m_bridge.core().tasks_open(m_epoch, m_workspace.root().toStdString(), file.toStdString());
    configure();
    emit listChanged(m_gen, m_items);
    emit cmakeContextsChanged(cmakeContexts());
}

QJsonArray Tasks::cmakeContexts() const
{
    QJsonArray result;
    const auto projects = m_session.workspaceValue("workspace.cmakeBuilds", m_workspace.root()).toObject();
    for (auto it = projects.begin(); it != projects.end(); ++it) {
        auto context = it.value().toObject();
        context.insert("projectRoot", it.key());
        result.append(context);
    }
    return result;
}

void Tasks::configure()
{
    const auto python = m_settings.value("lsp").toObject().value("python").toObject();
    const auto path = python.value("settings").toObject().value("python").toObject().value("pythonPath").toString();
    const QJsonObject config{{"roots", python.value("roots")}, {"pythonPath", path}};
    m_bridge.core().tasks_configure(m_epoch, QJsonDocument(config).toJson(QJsonDocument::Compact).toStdString());
}

void Tasks::setCurrentFile(const QString& path)
{
    if (m_file == path)
        return;
    m_file = path;
    // 正在识别的列表先完成以填充工作区缓存；其旧文件回复到达后，再以相同动作和新文件查列表。
    // 不取消探测子进程，避免标签切换重复执行 Cargo metadata/CMake/VsDevCmd。
}

void Tasks::request(Action action, const QString& taskId, const QSize& cells, const QJsonObject& previous)
{
    m_action = action;
    m_taskId = taskId;
    m_cells = cells;
    m_previous = previous;
    m_listPending = true;
    m_bridge.core().tasks_list(m_epoch, ++m_gen, m_file.toStdString());
}
void Tasks::refresh()
{
    // 用户显式重新识别要能发现新装工具；运行前的内部复核仍复用有效缓存。
    consumeFileChanges(QJsonObject{{"rescan", true}});
    request(Action::None, {}, {});
}
void Tasks::consumeFileChanges(const QJsonObject& batch)
{
    m_bridge.core().tasks_invalidate(m_epoch, QJsonDocument(batch).toJson(QJsonDocument::Compact).toStdString());
}
QJsonObject Tasks::item(const QString& id) const
{
    for (const auto& value : m_items)
        if (value.toObject().value("id").toString() == id)
            return value.toObject();
    return {};
}

bool Tasks::saveProject(const QJsonObject& task)
{
    const auto root = task.value("projectRoot").toString();
    for (auto* doc : m_documents.all()) {
        if (doc->isModified() && inside(doc->path(), root) && !m_documents.save(doc)) {
            emit message(QStringLiteral("任务未运行：请先处理保存失败或外部修改（%1）").arg(doc->path()));
            return false;
        }
    }
    return true;
}

void Tasks::run(const QString& taskId, const QSize& cells)
{
    const auto task = item(taskId);
    if (m_listFile != m_file || task.isEmpty()) {
        emit message(QStringLiteral("任务列表已失效，请重新选择"));
        refresh();
        return;
    }
    if (!task.value("enabled").toBool()) {
        emit message(task.value("reason").toString());
        return;
    }
    const auto epoch = m_epoch;
    const auto file = m_file;
    if (!saveProject(task))
        return;
    if (m_epoch != epoch || m_file != file)
        return; // 保存中的模态确认可能切换上下文，不能续跑旧动作。
    request(Action::Run, taskId, cells, task);
}

void Tasks::runLast(const QSize& cells)
{
    const auto id =
        m_session.workspaceValue("workspace.lastTask", m_workspace.root()).toObject().value("id").toString();
    if (id.isEmpty()) {
        emit message(QStringLiteral("尚无上次任务，请选择任务"));
        refresh();
        return;
    }
    request(Action::Last, id, cells);
}
void Tasks::build(const QSize& cells)
{
    request(Action::Build, {}, cells);
}
void Tasks::stop(quint64 runId)
{
    m_bridge.core().tasks_stop(m_epoch, runId);
}

void Tasks::continueAction()
{
    const auto action = std::exchange(m_action, Action::None);
    if (action == Action::None)
        return;
    if (action == Action::Build) {
        QJsonArray builds;
        for (const auto& task : m_items)
            if (task.toObject().value("group").toString() == "build")
                builds.append(task);
        if (builds.isEmpty())
            emit message(QStringLiteral("当前项目没有构建任务"));
        else if (builds.size() == 1)
            run(builds.first().toObject().value("id").toString(), m_cells);
        else
            emit buildSelectionRequested(m_gen, builds);
        return;
    }
    const auto task = item(m_taskId);
    if (task.isEmpty()) {
        emit message(QStringLiteral("任务已删除或改名，请重新选择"));
        return;
    }
    if (action == Action::Last) {
        run(m_taskId, m_cells);
        return;
    }
    if (!sameCommand(m_previous, task)) {
        emit message(QStringLiteral("任务命令已变化，请确认新列表后重新选择"));
        return;
    }
    m_bridge.core().tasks_run(m_epoch, m_gen, m_taskId.toStdString(), m_file.toStdString(), uint16_t(m_cells.width()),
                              uint16_t(m_cells.height()));
}

void connectTaskRuntime(FileEvents& fileEvents, Tasks& tasks)
{
    QObject::connect(&fileEvents, SIGNAL(changed(QJsonObject)), &tasks, SLOT(consumeFileChanges(QJsonObject)));
}

void connectTaskRuntime(Documents& documents, Tasks& tasks, Lsp& lsp)
{
    QObject::connect(&tasks, &Tasks::cmakeContextsChanged, &lsp, &Lsp::setCmakeContexts);
    QObject::connect(&documents, &Documents::currentChanged, &tasks, [&tasks](Document* doc) {
        tasks.setCurrentFile(doc ? doc->path() : QString{});
    });
    const auto attach = [&documents, &tasks](Document* doc) {
        QObject::connect(doc, &Document::stateChanged, &tasks, [&documents, &tasks, doc] {
            if (documents.current() == doc)
                tasks.setCurrentFile(doc->path());
        });
    };
    QObject::connect(&documents, &Documents::opened, &tasks,
                     [attach](Document* doc, int) { attach(doc); });
    for (auto* doc : documents.all())
        attach(doc);
    tasks.setCurrentFile(documents.current() ? documents.current()->path() : QString{});
}
} // namespace kestrel
