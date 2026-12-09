#include "core/Workspace.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QWidget>
#include <memory>

#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Tasks.h"
#include "core/Lsp.h"
#include "editor/Documents.h"

namespace kestrel {
namespace {
// 只做路径文本规范化，不解析链接或查询目录是否可访问。
QString normalizedPath(const QString& path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath()));
}
} // namespace

Workspace::Workspace(Session& session, const Settings& settings, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_settings(settings)
    , m_excludes(compileExcludes())
{
    connect(&settings, &Settings::changed, this, [this] { m_excludes = compileExcludes(); });
    connect(&session, &Session::changed, this, [this](const QStringList& keys) {
        if (keys.contains("workspace.recent")) emit recentChanged();
    });
}

rust::Box<Excludes> Workspace::compileExcludes() const
{
    // glob 已在 Settings 的输入边界验证，这里只更新根目录对应的匹配器。
    const auto patterns = QJsonDocument(m_settings.value("files.exclude").toArray()).toJson(QJsonDocument::Compact);
    return excludes_new(m_root.toStdString(), patterns.toStdString());
}

bool Workspace::isExcluded(const QString& relPath, bool isDir) const
{
    return excludes_match(*m_excludes, relPath.toStdString(), isDir);
}

bool Workspace::open(const QString& dir)
{
    const QFileInfo info(dir);
    if (!info.isDir()) {
        qWarning().noquote() << "工作区不存在或不是目录：" << dir;
        return false;
    }
    const QString root = normalizedPath(dir);
    if (root == m_root)
        return true;
    m_root = root;
    m_excludes = compileExcludes();
    touchRecent(root);
    emit rootChanged(root);
    return true;
}

quint64 Workspace::touchRecent(const QString& root, std::function<void()> atCommit)
{
    return m_session.update("workspace.recent", [root](const QJsonValue& current) {
        QJsonArray recent{root};
        for (const auto& value : current.toArray()) {
            if (recent.size() == 10) break;
            if (normalizedPath(value.toString()).compare(root, Qt::CaseInsensitive)) recent.append(value);
        }
        return recent;
    }, std::move(atCommit));
}

void Workspace::bindWindows(SingleInstance& windows, Tasks& tasks, Lsp& lsp)
{
    m_windows = &windows;
    m_tasks = &tasks;
    m_lsp = &lsp;
}

void Workspace::initialize(std::function<void(const QString&)> completed)
{
    Q_ASSERT(m_windows && m_root.isEmpty());
    const auto root = m_windows->root();
    if (root.isEmpty()) { completed({}); return; }
    const auto operation = touchRecent(root);
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(&m_session, &Session::committed, this,
        [this, root, operation, completed = std::move(completed), connection](quint64 id, const QString& error) {
            if (id != operation) return;
            disconnect(*connection);
            if (error.isEmpty()) {
                m_root = root;
                m_excludes = compileExcludes();
                emit rootChanged(root);
            }
            completed(error);
        });
}

QStringList Workspace::recent() const
{
    QStringList paths;
    for (const auto& item : m_session.value("workspace.recent").toArray())
        paths.append(normalizedPath(item.toString()));
    return paths;
}

void Workspace::switchTo(const QString& path, Documents& documents, QWidget* parent, SwitchSource source)
{
    if (path.isEmpty())
    {
        emit switchFinished(SwitchOutcome::Cancelled, {});
        return;
    }
    const auto target = normalizedPath(path);
    const bool sameRoot = target.compare(m_root, Qt::CaseInsensitive) == 0;
    if (m_windows && !sameRoot && QFileInfo(target).isDir()) {
        if (m_switching) {
            const auto error = QStringLiteral("正在切换项目，请稍候：%1").arg(target);
            emit switchFinished(SwitchOutcome::Failed, error);
            return;
        }
        m_switching = true;
        const auto reservation = m_windows->reserveProject(target);
        if (reservation != SingleInstance::Reservation::Acquired) {
            m_switching = false;
            const auto outcome = reservation == SingleInstance::Reservation::ActivatedOther ? SwitchOutcome::ActivatedOther : SwitchOutcome::Failed;
            const auto name = QFileInfo(target).fileName();
            const auto message = outcome == SwitchOutcome::Failed ? m_windows->errorString()
                : QStringLiteral("%1 已在其他窗口打开").arg(name.isEmpty() ? target : name);
            emit switchFinished(outcome, message);
            return;
        }
        if (!documents.confirmModified(parent) || !m_windows->pauseForSwitch(parent)) {
            m_windows->cancelProject();
            m_switching = false;
            emit switchFinished(SwitchOutcome::Cancelled, {});
            return;
        }
        if (!m_windows->prepareProject()) {
            const auto error = m_windows->errorString();
            m_windows->cancelProject();
            m_switching = false;
            emit switchFinished(SwitchOutcome::Failed, error);
            return;
        }
        if (parent) parent->setEnabled(false);
        documents.prepareWorkspaceChange();
        const auto remaining = std::make_shared<int>(2);
        const QPointer<QWidget> window(parent);
        const auto finish = [this, &documents, target, window](const QString& error) {
            if (error.isEmpty()) {
                m_root = target;
                m_excludes = compileExcludes();
                emit rootChanged(m_root);
            } else {
                m_windows->cancelProject();
                documents.restoreSession();
                m_lsp->resumeSession();
                m_tasks->open();
            }
            m_switching = false;
            if (window) window->setEnabled(true);
            emit switchFinished(error.isEmpty() ? SwitchOutcome::Switched : SwitchOutcome::Failed, error);
        };
        const auto completed = [this, target, remaining, finish] {
            if (--*remaining) return;
            m_session.whenIdle([this, target, finish](const QString& error) {
                if (!error.isEmpty()) { finish(error); return; }
                const auto operation = touchRecent(target, [this] { m_windows->commitProject(); });
                auto connection = std::make_shared<QMetaObject::Connection>();
                *connection = connect(&m_session, &Session::committed, this,
                    [this, operation, finish, connection](quint64 id, const QString& error) {
                        if (id != operation) return;
                        disconnect(*connection);
                        finish(error);
                    });
            });
        };
        m_tasks->closeSession(completed);
        m_lsp->closeSession(completed);
        return;
    }
    if (!sameRoot && !documents.confirmModified(parent))
    {
        emit switchFinished(SwitchOutcome::Cancelled, {});
        return;
    }
    // 同根保留已存大小写，避免重建标签；open仍检查目录是否已被删除。
    if (open(sameRoot ? m_root : target)) {
        emit switchFinished(sameRoot ? SwitchOutcome::Unchanged : SwitchOutcome::Switched, {});
        return;
    }
    if (source == SwitchSource::Recent) {
        m_session.update("workspace.recent", [target](const QJsonValue& value) {
            QJsonArray paths;
            for (const auto& item : value.toArray())
                if (normalizedPath(item.toString()).compare(target, Qt::CaseInsensitive)) paths.append(item);
            return paths;
        });
        const auto error = QStringLiteral("工作区不存在：%1").arg(target);
        emit switchFinished(SwitchOutcome::Failed, error);
        return;
    }
    const auto error = QStringLiteral("无法打开文件夹：%1").arg(target);
    emit switchFinished(SwitchOutcome::Failed, error);
}
} // namespace kestrel
