#include "core/Lsp.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSet>
#include <Scintilla.h>
#include <algorithm>
#include <memory>

#include "core/CoreBridge.h"
#include "core/Settings.h"
#include "core/Workspace.h"
#include "core/BackupStore.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"

namespace kestrel {
namespace {
QString identity(Document* doc, const QString& kind) { return QString::number(doc->id()) + '/' + kind; }
}

Lsp::Lsp(CoreBridge& bridge, Workspace& workspace, Documents& documents, Settings& settings,
         JavaCatalog javaCatalog, QObject* parent)
    : QObject(parent), m_bridge(bridge), m_workspace(workspace), m_documents(documents), m_settings(settings)
    , m_deferJavaCatalog(javaCatalog == JavaCatalog::AfterFirstFrame)
{
    connect(&workspace, &Workspace::rootChanged, this, [this] { configure(); });
    connect(&settings, &Settings::changed, this, [this] {
        if (!m_closed && m_config != configuration()) configure();
    });
    connect(&documents, &Documents::opened, this, [this](Document* doc, int) { attach(doc); });
    connect(&documents, &Documents::currentChanged, this, [this](Document* doc) { if (doc) synchronize(doc); });
    connect(&documents, &Documents::closed, this, &Lsp::close);
    connect(&documents, &Documents::saved, this, [this](Document* doc) {
        synchronize(doc);
        if (m_synced.contains(doc)) { flush(doc); m_bridge.core().lsp_save(m_session, doc->id()); }
    });
    connect(&documents, &Documents::saving, this, [this](Document* doc, bool* accepted) {
        if (!m_settings.value("editor.formatOnSave").toBool() || !m_synced.contains(doc)) return;
        m_formatFinished = m_formatSuccess = false;
        m_waitingFormat = format(doc);
        if (!m_waitingFormat) { *accepted = false; emit message(QStringLiteral("格式化保存失败：文档没有可用的语言服务")); return; }
        QElapsedTimer wait; wait.start();
        while (!m_formatFinished && wait.elapsed() < 2000) QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 10);
        *accepted = m_formatFinished && m_formatSuccess;
        if (!*accepted) { cancel(m_waitingFormat); emit message(QStringLiteral("格式化保存失败或超时，未写入文件")); }
        m_waitingFormat = 0;
    });
    connect(&bridge, &CoreBridge::lspStatus, this, [this](quint64 session, const QJsonObject& value) {
        if (session != m_session) return;
        const auto root = value.value("root").toString();
        const auto language = value.value("language").toString();
        const auto generation = quint64(value.value("serverGen").toInteger());
        const auto state = value.value("state").toString();
        const auto serverKey = root.toCaseFolded() + '/' + language;
        if (generation < m_servers.value(serverKey)) return;
        if (state == "starting" || state == "ready") m_servers.insert(serverKey, generation);
        if (state == "error" || state == "stopped") { m_servers.remove(serverKey); m_serverTriggers.remove(serverKey); }
        QStringList triggers;
        if (state == "ready") {
            for (const auto& c : value.value("triggerCharacters").toArray()) triggers.append(c.toString());
            m_serverTriggers.insert(serverKey, triggers);
        }
        if (state == "error" || state == "stopped" || state == "missing") {
            const auto ids = m_pending.keys();
            for (auto id : ids) {
                auto* doc = m_pending[id].doc.data();
                const auto synced = m_synced.constFind(doc);
                if (synced != m_synced.cend() && !synced->root.compare(root, Qt::CaseInsensitive) && synced->language == language)
                    cancel(id);
            }
        }
        for (auto it = m_synced.begin(); it != m_synced.end(); ++it) {
            if (it->root.compare(root, Qt::CaseInsensitive) || it->language != language) continue;
            if (generation < it->server) return;
            it->server = generation;
            if (state == "ready") {
                it->triggers = triggers;
                it.key()->view()->setLspTriggers(triggers);
            } else if (state == "error" || state == "stopped") {
                it.key()->view()->setLspTriggers({});
                it->triggers.clear();
                clearDiagnostics(it.key());
            }
        }
        if (state == "starting" || state == "error" || state == "stopped") {
            // 重启清除Problems保留项；不同服务的路径不互相清除。
            const auto paths = m_diagnostics.keys();
            for (const auto& path : paths) {
                const auto owner = m_diagnosticServers.value(path);
                if (owner == generation || (state == "starting" && owner &&
                    !m_servers.values().contains(owner))) {
                    m_diagnostics.remove(path); m_diagnosticServers.remove(path);
                    emit diagnosticsChanged(path, nullptr, {});
                }
            }
        }
        emit statusChanged(value);
        if (!value.value("message").toString().isEmpty() && (state != "missing" || !m_missing.contains(language)))
            emit message(value.value("message").toString());
        if (state == "missing") m_missing.insert(language);
    });
    connect(&bridge, &CoreBridge::diagnostics, this, [this](quint64 session, const QJsonObject& value) {
        if (session != m_session) return;
        if (!m_servers.values().contains(quint64(value.value("serverGen").toInteger()))) return;
        const QString path = value.value("path").toString();
        Document* doc = nullptr;
        for (auto* candidate : m_documents.all()) if (candidate->path().compare(path, Qt::CaseInsensitive) == 0) { doc = candidate; break; }
        if (doc) {
            const auto found = m_synced.constFind(doc);
            if (found == m_synced.cend()) doc = nullptr;
            else {
                if (found->server != quint64(value.value("serverGen").toInteger())) return;
                const auto version = value.value("version");
                if ((!version.isNull() && version.toInt() != doc->textVersion()) ||
                    (version.isNull() && found->version != doc->textVersion())) return;
            }
        }
        const auto items = value.value("items").toArray();
        if (doc && (!items.isEmpty() || !m_diagnostics.value(path).isEmpty())) doc->view()->setDiagnostics(items);
        if (items.isEmpty()) { m_diagnostics.remove(path); m_diagnosticServers.remove(path); }
        else { m_diagnostics.insert(path, items); m_diagnosticServers.insert(path, quint64(value.value("serverGen").toInteger())); }
        emit diagnosticsChanged(path, doc, items);
    });
    connect(&bridge, &CoreBridge::lspResponse, this, &Lsp::receive);
    connect(&bridge, &CoreBridge::lspInstallProgress, this, [this](quint64 session, const QJsonObject& value) {
        if (session != m_session) return;
        if (value.value("phase") == "completed") {
            m_missing.remove(value.value("language").toString());
            for (const auto& language : value.value("languages").toArray()) m_missing.remove(language.toString());
        }
        emit installProgress(value);
    });
    connect(&bridge, &CoreBridge::lspServers, this, [this](quint64 session, const QJsonObject& value) {
        if (session != m_session) return;
        const auto items = value.value("items").toArray();
        if (m_catalog == items) return;
        m_catalog = items;
        emit serversChanged(m_catalog);
    });
    configure();
    for (auto* doc : documents.all()) attach(doc);
}
Lsp::~Lsp()
{
    for (auto* doc : m_synced.keys()) close(doc);
    // Core的LSP析构随后用同一shutdown/exit路径回收线程和子进程。
    m_bridge.core().lsp_configure(++m_session, "", "{}", false);
}
void Lsp::configure()
{
    const auto config = configuration();
    const bool reset = m_closed || !m_session || m_workspaceRoot != m_workspace.root();
    m_closed = false;
    QSet<QString> affected;
    for (const auto& language : {QStringLiteral("go"), QStringLiteral("python"), QStringLiteral("java"), QStringLiteral("c"), QStringLiteral("cpp")})
        if (reset || config.value(language) != m_config.value(language)) affected.insert(language);
    // 新会话或该语言配置变更后，允许重新提示找不到服务的原因。
    if (reset) m_missing.clear();
    else for (const auto& language : affected) m_missing.remove(language);
    // 同会话配置更新不换session，未受影响的实例、请求和诊断继续有效。
    for (auto* doc : m_synced.keys()) if (affected.contains(m_synced.value(doc).language)) { clearDiagnostics(doc); close(doc); }
    for (const auto& key : m_servers.keys()) if (affected.contains(key.section('/', -1))) {
        const auto generation = m_servers.take(key); m_serverTriggers.remove(key);
        for (const auto& path : m_diagnosticServers.keys()) if (m_diagnosticServers.value(path) == generation) {
            m_diagnostics.remove(path); m_diagnosticServers.remove(path); emit diagnosticsChanged(path, nullptr, {});
        }
    }
    if (reset) { ++m_session; m_pending.clear(); m_latest.clear(); }
    m_config = config; m_workspaceRoot = m_workspace.root();
    m_bridge.core().lsp_configure(m_session, m_workspace.root().toStdString(), QJsonDocument(m_config).toJson(QJsonDocument::Compact).toStdString(), m_deferJavaCatalog);
    if (reset) {
        m_cmakeContexts = {};
        m_waitingForCmakeContexts = true;
    } else {
        setCmakeContexts(m_cmakeContexts);
    }
    for (auto* doc : m_documents.all()) synchronize(doc);
}
QJsonObject Lsp::configuration() const
{
    auto config = m_settings.value("lsp").toObject();
    config.insert("instanceKey", m_bridge.instanceKey());
    config.insert("workspaceKey", BackupStore::workspaceKey(m_workspace.root()));
    for (const auto& language : {QStringLiteral("go"), QStringLiteral("python"), QStringLiteral("java"), QStringLiteral("c"), QStringLiteral("cpp")}) {
        auto options = config.value(language).toObject();
        options.insert("commandExplicit", m_settings.hasLspCommand(language));
        config.insert(language, options);
    }
    return config;
}
void Lsp::install(const QString& language) { m_bridge.core().lsp_install(m_session, language.toStdString()); }
void Lsp::refreshServers()
{
    m_deferJavaCatalog = false;
    m_bridge.core().lsp_servers(m_session);
}
void Lsp::finishStartup()
{
    if (m_deferJavaCatalog)
        refreshServers();
}
void Lsp::closeSession(std::function<void()> completed)
{
    m_closed = true;
    const auto session = m_session;
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(&m_bridge, &CoreBridge::lspSessionClosed, this, [session, completed = std::move(completed), connection](quint64 id) {
        if (id != session) return;
        QObject::disconnect(*connection);
        completed();
    });
    for (auto* doc : m_synced.keys()) close(doc);
    m_synced.clear();
    m_pending.clear();
    m_bridge.core().lsp_close_session(session);
}
void Lsp::resumeSession()
{
    Q_ASSERT(m_closed);
    configure();
}
void Lsp::setCmakeContexts(const QJsonArray& contexts)
{
    if (!m_waitingForCmakeContexts && m_cmakeContexts == contexts)
        return;
    m_cmakeContexts = contexts;
    m_bridge.core().lsp_cmake_contexts(m_session, QJsonDocument(contexts).toJson(QJsonDocument::Compact).toStdString());
    if (m_waitingForCmakeContexts) {
        m_waitingForCmakeContexts = false;
        for (auto* doc : m_documents.all()) {
            const auto language = doc->languageName().toLower();
            if (language == "c" || language == "cpp")
                synchronize(doc);
        }
    }
}
QString Lsp::rootFor(const QString& path, const QString& language) const
{
    const auto roots = m_config.value(language).toObject().value("roots").toArray();
    QDir directory(QFileInfo(path).absolutePath());
    const auto original = directory;
    if (language == "c" || language == "cpp") {
        const QJsonArray defaults{"CMakePresets.json", "CMakeUserPresets.json", "compile_commands.json", ".clangd", "CMakeLists.txt"};
        const auto workspace = m_workspace.root().isEmpty() ? QString{} : QDir::cleanPath(m_workspace.root());
        const bool bounded = !workspace.isEmpty() && (original.path().compare(workspace, Qt::CaseInsensitive) == 0 ||
            original.path().startsWith(workspace + '/', Qt::CaseInsensitive));
        auto find = [&](const QJsonArray& markers) -> QString {
            QDir current = original;
            do {
                for (const auto& marker : markers) if (QFileInfo::exists(current.filePath(marker.toString()))) return current.path();
                if (bounded && current.path().compare(workspace, Qt::CaseInsensitive) == 0) break;
            } while (current.cdUp());
            return {};
        };
        auto result = roots == defaults ? find(QJsonArray{"CMakePresets.json", "CMakeUserPresets.json", "compile_commands.json", ".clangd"}) : find(roots);
        if (result.isEmpty() && roots == defaults) result = find(QJsonArray{"CMakeLists.txt"});
        if (result.isEmpty()) result = find(QJsonArray{".git"});
        return result.isEmpty() ? (workspace.isEmpty() ? original.path() : workspace) : result;
    }
    do { for (const auto& marker : roots) if (QFileInfo::exists(directory.filePath(marker.toString()))) return directory.path(); } while (directory.cdUp());
    directory = original;
    do { if (QFileInfo::exists(directory.filePath(".git"))) return directory.path(); } while (directory.cdUp());
    return m_workspace.root().isEmpty() ? original.path() : m_workspace.root();
}
void Lsp::attach(Document* doc)
{
    connect(doc, &Document::stateChanged, this, [this, doc] { synchronize(doc); });
    connect(doc, &Document::textChanged, this, [this, doc] {
        clearDiagnostics(doc);
        const auto ids = m_pending.keys();
        for (auto id : ids) if (m_pending[id].doc == doc) cancel(id);
        synchronize(doc);
    });
    connect(doc->view(), &EditorView::lspCompletionRequested, this, [this, doc](int position) { completion(doc, position); });
    connect(doc->view(), &EditorView::lspHoverRequested, this, [this, doc](int position) { hover(doc, position); });
    connect(doc->view(), &EditorView::lspDefinitionRequested, this, [this, doc](int position) { definition(doc, position); });
    connect(doc->view(), &EditorView::lspCancelRequested, this, [this, doc] {
        const auto ids = m_pending.keys(); for (auto id : ids) if (m_pending[id].doc == doc && m_pending[id].kind != "formatting") cancel(id);
    });
    connect(doc->view(), &EditorView::lspHoverCancelRequested, this, [this, doc] {
        const auto ids = m_pending.keys(); for (auto id : ids) if (m_pending[id].doc == doc && m_pending[id].kind == "hover") cancel(id);
    });
    synchronize(doc);
}
void Lsp::synchronize(Document* doc)
{
    // Documents先处理rootChanged，创建标签时Lsp尚未收到新配置，不能以旧工作区身份启动服务。
    if (m_closed || m_workspaceRoot != m_workspace.root()) return;
    const auto language = doc->languageName().toLower();
    const bool eligible = doc->isLoaded() && !doc->isReadOnly() && doc->view()->sci(SCI_GETLENGTH) <= 10*1024*1024 &&
        (language == "go" || language == "python" || language == "java" || language == "c" || language == "cpp");
    doc->view()->setLspEligible(eligible);
    if (!eligible) { close(doc); return; }
    if (m_waitingForCmakeContexts && (language == "c" || language == "cpp")) return;
    if (m_synced.contains(doc)) {
        const auto& current = m_synced[doc];
        if (current.path == doc->path() && current.language == language) return;
        close(doc);
    }
    Synced synced;
    synced.path = doc->path(); synced.language = language; synced.root = rootFor(doc->path(), language); synced.version = doc->textVersion();
    // 同一服务ready后打开的第二份文档不会再次收到ready，沿用该服务的实例与能力。
    const auto serverKey = synced.root.toCaseFolded() + '/' + language;
    synced.server = m_servers.value(serverKey); synced.triggers = m_serverTriggers.value(serverKey);
    doc->view()->setLspTriggers(synced.triggers);
    doc->retainTextMirror(m_bridge.core());
    synced.sync = connect(doc, &Document::textSyncReady, this, [this, doc](qint32 version) {
        auto it = m_synced.find(doc);
        if (it == m_synced.end() || it->version == version) return;
        m_bridge.core().lsp_flush(m_session, doc->id(), version);
        it->version = version;
    });
    m_synced.insert(doc, synced);
    m_bridge.core().lsp_open(m_session, doc->id(), doc->textVersion(), doc->path().toStdString(), language.toStdString());
}
void Lsp::close(Document* doc)
{
    if (!m_synced.contains(doc)) return;
    const auto state = m_synced.take(doc); disconnect(state.sync);
    m_bridge.core().lsp_close(m_session, doc->id());
    doc->releaseTextMirror();
    const auto ids = m_pending.keys(); for (auto id : ids) if (m_pending[id].doc == doc) cancel(id);
    if (!m_diagnostics.value(state.path).isEmpty()) doc->view()->setDiagnostics({});
    if (m_diagnostics.contains(state.path)) emit diagnosticsChanged(state.path, nullptr, m_diagnostics.value(state.path));
}
void Lsp::clearDiagnostics(Document* doc)
{
    if (!m_diagnostics.value(doc->path()).isEmpty()) doc->view()->setDiagnostics({});
    if (m_diagnostics.contains(doc->path())) { m_diagnostics.remove(doc->path()); m_diagnosticServers.remove(doc->path()); emit diagnosticsChanged(doc->path(), doc, {}); }
}
void Lsp::flush(Document* doc)
{
    doc->flushTextSync();
}
quint64 Lsp::request(Document* doc, const QString& kind, const QJsonObject& params)
{
    if (!doc) return 0;
    synchronize(doc);
    if (!m_synced.contains(doc)) return 0;
    flush(doc);
    const auto key = identity(doc, kind);
    if (m_latest.contains(key)) cancel(m_latest.value(key));
    const auto id = m_next++;
    m_latest.insert(key, id); m_pending.insert(id, {doc, doc->textVersion(), kind});
    m_bridge.core().lsp_request(m_session, id, doc->id(), doc->textVersion(), kind.toStdString(), QJsonDocument(params).toJson(QJsonDocument::Compact).toStdString());
    return id;
}
quint64 Lsp::completion(Document* doc, int position)
{
    if (!doc) return 0;
    auto params = doc->view()->lspPosition(position);
    params.insert("triggerKind", 1);
    const auto previous = doc->view()->sci(SCI_POSITIONBEFORE, position);
    // 只读触发字符，不把整个文档的 gap 搬到文末。
    const auto* text = reinterpret_cast<const char*>(doc->view()->sci(SCI_GETRANGEPOINTER, previous, position - previous));
    const auto character = QString::fromUtf8(text, position - previous);
    if (m_synced.value(doc).triggers.contains(character)) {
        params.insert("triggerKind", 2); params.insert("triggerCharacter", character);
    }
    return request(doc, "completion", params);
}
quint64 Lsp::hover(Document* doc, int position) { return doc ? request(doc, "hover", doc->view()->lspPosition(position)) : 0; }
quint64 Lsp::definition(Document* doc, int position) { return doc ? request(doc, "definition", doc->view()->lspPosition(position)) : 0; }
quint64 Lsp::format(Document* doc) { return request(doc, "formatting", {{"tabSize", m_settings.value("editor.tabSize")}, {"insertSpaces", m_settings.value("editor.insertSpaces")}}); }
void Lsp::cancel(quint64 id)
{
    if (m_pending.contains(id)) {
        const auto pending = m_pending.take(id);
        if (pending.doc && m_latest.value(identity(pending.doc, pending.kind)) == id)
            m_latest.remove(identity(pending.doc, pending.kind));
    }
    finishFormat(id, false); m_bridge.core().lsp_cancel(m_session, id);
}
void Lsp::restart(Document* doc)
{
    if (!doc) return;
    synchronize(doc);
    if (!m_synced.contains(doc)) return;
    flush(doc); m_bridge.core().lsp_restart(m_session, doc->id());
}
void Lsp::receive(quint64 id, const QJsonObject& value)
{
    if (!m_pending.contains(id)) return;
    const auto pending = m_pending.take(id);
    auto* doc = pending.doc.data();
    const bool valid = doc && m_synced.contains(doc) && value.value("session").toInteger() == qint64(m_session) &&
        value.value("doc").toInteger() == qint64(doc->id()) && value.value("version").toInt() == doc->textVersion() &&
        pending.version == doc->textVersion() && m_latest.value(identity(doc, pending.kind)) == id &&
        value.value("serverGen").toInteger() == qint64(m_synced[doc].server);
    if (!valid) { finishFormat(id, false); return; }
    m_latest.remove(identity(doc, pending.kind));
    if (!value.value("error").isNull()) {
        emit message(value.value("error").toObject().value("message").toString()); finishFormat(id, false); return;
    }
    if (pending.kind == "formatting") { finishFormat(id, applyEdits(doc, pending.version, value.value("result").toArray())); }
    else if (pending.kind == "hover") emit hoverReady(id, doc, pending.version, value.value("result").toObject());
    else if (pending.kind == "definition") emit definitionReady(id, doc, pending.version, value.value("result").toArray());
    else if (pending.kind == "completion") {
        auto result = value.value("result").toObject(); auto items = result.value("items").toArray();
        auto* view = doc->view(); const auto cursor = view->sci(SCI_GETCURRENTPOS);
        const auto start = view->sci(SCI_WORDSTARTPOSITION, cursor, true);
        for (int i = 0; i < items.size(); ++i) { auto item = items[i].toObject();
            if (item.value("textEdit").isNull()) item.insert("textEdit", QJsonObject{{"range", QJsonObject{{"start", view->lspPosition(int(start))}, {"end", view->lspPosition(int(cursor))}}}, {"text", item.value("insert")}});
            items[i] = item;
        }
        result.insert("items", items); emit completionReady(id, doc, pending.version, result);
    }
}
void Lsp::finishFormat(quint64 id, bool success)
{
    if (id == m_waitingFormat) { m_formatFinished = true; m_formatSuccess = success; }
}
bool Lsp::applyEdits(Document* doc, int version, const QJsonArray& edits)
{
    if (!doc || doc->isReadOnly() || doc->textVersion() != version) return false;
    struct Edit { sptr_t start, end; QByteArray text; int order; };
    QList<Edit> prepared; auto* view = doc->view();
    for (int i = 0; i < edits.size(); ++i) {
        const auto edit = edits[i].toObject(), range = edit.value("range").toObject();
        const auto start = view->lspBytePosition(range.value("start").toObject()), end = view->lspBytePosition(range.value("end").toObject());
        if (start < 0 || end < start || !edit.value("text").isString()) { emit message(QStringLiteral("语言服务返回了非法编辑范围，未应用")); return false; }
        prepared.append({start, end, edit.value("text").toString().toUtf8(), i});
    }
    std::sort(prepared.begin(), prepared.end(), [](const Edit& a, const Edit& b) {
        if (a.start != b.start) return a.start < b.start;
        return a.end == b.end ? a.order < b.order : a.end < b.end;
    });
    for (int i = 1; i < prepared.size(); ++i) if (prepared[i].start < prepared[i-1].end) {
        emit message(QStringLiteral("语言服务返回了重叠编辑，整批未应用")); return false;
    }
    view->sci(SCI_BEGINUNDOACTION);
    for (auto it = prepared.crbegin(); it != prepared.crend(); ++it) {
        view->sci(SCI_SETTARGETSTART, it->start); view->sci(SCI_SETTARGETEND, it->end);
        view->sci(SCI_REPLACETARGET, uptr_t(it->text.size()), sptr_t(it->text.constData()));
    }
    view->sci(SCI_ENDUNDOACTION); return true;
}
} // namespace kestrel
