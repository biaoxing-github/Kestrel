#include "core/Git.h"
#include "core/CoreBridge.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <utility>

namespace kestrel {
Git::Git(CoreBridge& bridge, Workspace& workspace, Documents& documents, QObject* parent)
    : QObject(parent)
    , m_bridge(bridge)
    , m_documents(documents)
{
    // 借鉴 VS Code Git 扩展：文件系统事件防抖，显式刷新立即排队；不复制上游代码。
    // https://github.com/microsoft/vscode/blob/main/extensions/git/src/repository.ts
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(200);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] { requestStatus(m_pendingEchoCheck); });
    connect(&workspace, &Workspace::rootChanged, this, &Git::open);
    connect(&documents, &Documents::opened, this, [this](Document* doc, int) { attach(doc); });
    connect(&documents, &Documents::currentChanged, this, [this](Document*) {
        detachDiff();
        invalidateDiff();
        requestDiff();
    });
    connect(&bridge, &CoreBridge::gitStatus, this, [this](quint64 gen, const QJsonObject& value) {
        if (value.value("repoGen").toInteger() != qint64(m_repo) || gen != m_statusGen)
            return;
        const bool preview = value.value("countsPending").toBool();
        if (!preview && m_operationStatusGen && gen >= m_operationStatusGen) {
            m_operationWindow = false;
            m_operationStatusGen = 0;
        }
        const auto state = value.value("state").toString();
        if (state == "error") {
            m_statusReady = false;
            invalidateDiff();
            prepareDiff();
            if (m_status.isEmpty()) {
                m_status = value;
                emit statusChanged(gen, m_status);
            }
            emit message(value.value("message").toString());
            return;
        }
        m_statusReady = state == "ready";
        m_status = value;
        m_root = value.value("root").toString();
        m_gitDir = value.value("gitDir").toString();
        m_commonDir = value.value("gitCommonDir").toString();
        if (preview) {
            emit statusPreview(gen, m_status);
            return;
        }
        emit statusChanged(gen, m_status);
        const auto countsError = value.value("countsError").toString();
        if (!countsError.isEmpty())
            emit message(QStringLiteral("Git 净行数统计失败：%1").arg(countsError));
        const auto identity = diffIdentity();
        if (identity != m_diffIdentity) {
            m_diffIdentity = identity;
            invalidateDiff();
            requestDiff();
        } else if (m_diffVersion < 0) {
            requestDiff();
        }
    });
    connect(&bridge, &CoreBridge::gitDiff, this, [this](quint64 gen, const QJsonObject& value) {
        if (value.value("repoGen").toInteger() != qint64(m_repo) || gen != m_diffGen ||
            value.value("path").toString() != m_diffPath ||
            value.value("contextGen").toInteger() != qint64(m_contextGen) ||
            value.value("headOid") != m_status.value("headOid"))
            return;
        if (!m_diffDoc || m_diffDoc != m_documents.current() ||
            value.value("doc").toInteger() != qint64(m_diffDoc->id()) ||
            value.value("version").toInt() != m_diffDoc->textVersion())
            return;
        m_diffDoc->view()->setGitHunks(value.value("hunks").toArray());
        if (value.value("state") == "error") {
            m_diffVersion = -1;
            emit message(value.value("message").toString());
        }
        emit diffChanged(gen, value);
    });
    connect(&bridge, &CoreBridge::gitOpDone, this, [this](quint64 op, const QJsonObject& result) {
        const bool current = result.value("repoGen").toInteger() == qint64(m_repo);
        // 先安排操作后的唯一一次状态读取，再通知界面可以发下一次写操作。
        if (current)
            m_operationStatusGen = requestStatus(false);
        if (current && op == m_operation) {
            m_operation = 0;
            emit busyChanged(false);
        }
        emit operationFinished(op, result);
        if (!result.value("ok").toBool())
            emit message(result.value("message").toString());
    });
    for (auto* doc : documents.all())
        attach(doc);
    open(workspace.root());
}
Git::~Git()
{
    detachDiff();
}
void Git::deferStartupScan()
{
    m_startupRoot.emplace();
}

void Git::finishStartupScan()
{
    const auto root = std::exchange(m_startupRoot, std::nullopt);
    if (root)
        m_bridge.core().git_open(m_repo, root->toStdString());
}

void Git::detachDiff()
{
    if (!m_syncConnection)
        return;
    disconnect(m_syncConnection);
    m_syncConnection = {};
    m_diffDoc->releaseTextMirror();
}
void Git::consumeFileChanges(const QJsonObject& batch)
{
    if (m_root.isEmpty())
        return;
    const auto inside = [](const QString& path, const QString& root) {
        return !root.isEmpty() &&
               (path.compare(root, Qt::CaseInsensitive) == 0 || path.startsWith(root + '/', Qt::CaseInsensitive));
    };
    bool fullRefresh = batch.value("rescan").toBool();
    bool contextChanged = fullRefresh;
    bool metadata = false, echoCheck = true;
    const QString branchRef = !m_status.value("detached").toBool()
                                  ? m_commonDir + "/refs/heads/" + m_status.value("branch").toString()
                                  : QString();
    for (const auto& value : batch.value("changes").toArray()) {
        const auto change = value.toObject();
        for (const auto& path : {change.value("path").toString(), change.value("oldPath").toString()}) {
            const auto name = QFileInfo(path).fileName();
            contextChanged |=
                (inside(path, m_root) && (name == ".gitattributes" || name == ".gitignore")) ||
                ((inside(path, m_gitDir) || inside(path, m_commonDir)) &&
                 (name == "config" || name == "config.worktree" || name == "attributes" || name == "exclude"));
            if (inside(path, m_gitDir) || inside(path, m_commonDir)) {
                metadata = true;
                echoCheck &= path.compare(m_gitDir + "/index", Qt::CaseInsensitive) == 0 ||
                             path.compare(m_gitDir + "/HEAD", Qt::CaseInsensitive) == 0 ||
                             path.compare(branchRef, Qt::CaseInsensitive) == 0;
            } else if (!change.value("ignored").toBool() && inside(path, m_root)) {
                fullRefresh = true;
            }
        }
    }
    if (contextChanged) {
        m_contextGen = m_next++;
        invalidateDiff();
        fullRefresh = true;
        echoCheck = false;
    }
    if (fullRefresh || (metadata && !m_operationWindow)) {
        m_pendingFullRefresh |= fullRefresh;
        m_pendingEchoCheck &= !fullRefresh && echoCheck;
        m_refreshTimer.start();
    }
}
void Git::open(const QString& workspace)
{
    m_refreshTimer.stop();
    m_repo = m_statusGen = m_next++;
    m_diffGen = m_next++;
    m_contextGen = m_next++;
    m_diffVersion = -1;
    m_diffIdentity = {};
    m_statusReady = false;
    detachDiff();
    m_root.clear();
    m_status = {};
    m_gitDir.clear();
    m_commonDir.clear();
    m_operationWindow = false;
    m_operationStatusGen = 0;
    m_pendingFullRefresh = false;
    m_pendingEchoCheck = true;
    for (auto* doc : m_documents.all())
        doc->view()->setGitHunks({});
    if (m_operation) {
        m_operation = 0;
        emit busyChanged(false);
    }
    emit statusChanged(m_statusGen, {});
    if (m_startupRoot)
        *m_startupRoot = workspace;
    else
        m_bridge.core().git_open(m_repo, workspace.toStdString());
}
void Git::attach(Document* doc)
{
    connect(doc, &Document::textChanged, this, [this, doc] {
        if (doc == m_documents.current()) {
            invalidateDiff();
            prepareDiff();
        }
    });
    connect(doc, &Document::stateChanged, this, [this, doc] {
        // 磁盘状态刷新只由 FileEvents 触发，忽略文件的文档状态不能旁路过滤。
        if (doc == m_documents.current()) {
            // 保存不换正文版本；路径/编码更换则必须废弃旧基准身份。
            if (QDir(m_root).relativeFilePath(doc->path()) != m_diffPath || doc->encoding() != m_diffEncoding)
                invalidateDiff();
            requestDiff();
        }
    });
}
quint64 Git::refresh()
{
    m_contextGen = m_next++;
    invalidateDiff();
    return requestStatus(false);
}
quint64 Git::requestStatus(bool echoCheck)
{
    m_refreshTimer.stop();
    m_pendingFullRefresh = false;
    m_pendingEchoCheck = true;
    if (m_root.isEmpty())
        return 0;
    m_statusGen = m_next++;
    m_bridge.core().git_refresh(m_repo, m_statusGen, echoCheck);
    return m_statusGen;
}
void Git::invalidateDiff()
{
    m_diffGen = m_next++;
    m_diffVersion = -1;
}
bool Git::prepareDiff()
{
    m_diffDoc = m_documents.current();
    m_diffPath.clear();
    const auto skip = [this] {
        invalidateDiff();
        detachDiff();
        if (m_diffDoc)
            m_diffDoc->view()->setGitHunks({});
        return false;
    };
    if (!m_diffDoc)
        return skip();
    if (!m_statusReady || m_root.isEmpty() || m_diffDoc->isDeleted() ||
        QFileInfo(m_diffDoc->path()).size() > 10 * 1024 * 1024 ||
        m_diffDoc->view()->sci(SCI_GETLENGTH) > 10 * 1024 * 1024) {
        return skip();
    }
    m_diffPath = QDir(m_root).relativeFilePath(m_diffDoc->path());
    if (m_diffPath == ".." || m_diffPath.startsWith("../") || QDir::isAbsolutePath(m_diffPath)) {
        return skip();
    }
    // 只有仓库内的当前合格文档才为 Git 保留镜像。
    if (!m_syncConnection) {
        m_diffDoc->retainTextMirror(m_bridge.core());
        m_syncConnection = connect(m_diffDoc, &Document::textSyncReady, this,
                                   [this, doc = m_diffDoc.data()](qint32 version) { submitDiff(doc, version); });
    }
    return true;
}
void Git::requestDiff()
{
    if (!prepareDiff() || m_diffVersion == m_diffDoc->textVersion())
        return;
    if (!m_diffDoc->flushTextSync())
        submitDiff(m_diffDoc, m_diffDoc->textVersion());
}
QJsonObject Git::diffIdentity() const
{
    QJsonObject identity{{"headOid", m_status.value("headOid")}, {"contextGen", qint64(m_contextGen)}};
    if (auto* doc = m_documents.current()) {
        const auto path = QDir(m_root).relativeFilePath(doc->path());
        identity.insert("path", path);
        for (const auto& item : m_status.value("files").toArray()) {
            const auto file = item.toObject();
            if (file.value("path") == path) { identity.insert("file", file); break; }
        }
    }
    return identity;
}
void Git::submitDiff(Document* doc, qint32 version)
{
    if (doc != m_documents.current() || !prepareDiff() || m_diffVersion == version)
        return;
    m_diffVersion = version;
    m_diffEncoding = doc->encoding();
    // 切标签也会提交diff，身份必须与本次输入一起更新，不能等下一次status变化。
    m_diffIdentity = diffIdentity();
    m_diffGen = m_next++;
    m_bridge.core().git_buffer_diff(m_repo, m_diffGen, doc->id(), version, m_diffPath.toStdString(),
                                    doc->encoding().toStdString(), m_contextGen);
}
bool Git::canWrite()
{
    if (m_root.isEmpty() || busy()) {
        emit message(m_root.isEmpty() ? "当前文件夹不在 Git 仓库中" : "Git 操作尚未结束");
        return false;
    }
    return true;
}
void Git::beginOperation()
{
    // 已排队的纯元数据回声由操作后的 status 覆盖；工作区批次仍按原防抖执行。
    if (!m_pendingFullRefresh) {
        m_refreshTimer.stop();
        m_pendingEchoCheck = true;
    }
    m_operationWindow = true;
    m_operationStatusGen = 0;
    m_operation = m_next++;
    emit busyChanged(true);
}
quint64 Git::stage(const QStringList& paths, bool staged)
{
    if (!canWrite())
        return 0;
    if (paths.isEmpty()) {
        emit message("请选择文件");
        return 0;
    }
    beginOperation();
    m_bridge.core().git_stage(
        m_repo, m_operation,
        QJsonDocument(QJsonArray::fromStringList(paths)).toJson(QJsonDocument::Compact).toStdString(), staged);
    return m_operation;
}
quint64 Git::commit(const QString& text)
{
    if (!canWrite())
        return 0;
    bool staged = false, conflict = false;
    for (const auto& item : m_status.value("files").toArray()) {
        const auto f = item.toObject();
        const auto x = f.value("x").toString(), y = f.value("y").toString();
        staged |= x != "." && x != "?";
        conflict |= x == "U" || y == "U" || (x == "A" && y == "A") || (x == "D" && y == "D");
    }
    if (text.trimmed().isEmpty() || !staged || conflict) {
        emit message(conflict ? "请先解决 Git 冲突" : !staged ? "没有已暂存的文件" : "请输入提交信息");
        return 0;
    }
    beginOperation();
    m_bridge.core().git_commit(m_repo, m_operation, text.toStdString());
    return m_operation;
}
} // namespace kestrel
