#include "editor/Documents.h"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>

#include "core/BackupStore.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/EditorView.h"
#include "theme/ThemeManager.h"

namespace kestrel {
Documents::Documents(ThemeManager& themes, Settings& settings, Workspace& workspace, Session& session, QObject* parent)
    : Documents(themes, settings, workspace, session,
                BackupStore::instanceDirectory(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
                                                   "/backup", SingleInstance::serverName()), parent)
{
}

Documents::Documents(ThemeManager& themes, Settings& settings, Workspace& workspace, Session& session,
                     QString backupDirectory, QObject* parent)
    : QObject(parent)
    , m_themes(themes)
    , m_settings(settings)
    , m_workspace(workspace)
    , m_session(session)
    , m_backups(new BackupStore(std::move(backupDirectory), this))
    , m_parking(std::make_unique<QWidget>())
{
    m_parking->hide();
    connect(m_backups, &BackupStore::failed, this,
            [this](const QString& path, const QString& operation, const QString& reason) {
                emit message(QStringLiteral("未保存内容备份%1失败：%2：%3").arg(operation, path, reason));
            });
    m_checkpoint.setSingleShot(true);
    m_checkpoint.setInterval(250);
    connect(&m_checkpoint, &QTimer::timeout, this, &Documents::saveSession);
    connect(qApp, &QCoreApplication::aboutToQuit, this, &Documents::saveSession);
    connect(qApp, &QCoreApplication::aboutToQuit, m_backups, &BackupStore::finish);
    connect(&themes, &ThemeManager::themeChanged, this, [this](const Theme& theme) {
        for (auto* doc : m_docs)
            doc->view()->applyTheme(theme);
    });
    connect(&settings, &Settings::changed, this, [this] {
        for (auto* doc : m_docs)
            doc->view()->applySettings(m_settings);
    });
    connect(&workspace, &Workspace::rootChanged, this, [this] {
        saveSession();
        m_backups->finish();
        restoreSession();
    });
}

Documents::~Documents()
{
    m_backups->finish();
    qDeleteAll(m_docs);
}

Document* Documents::create(const QString& path)
{
    auto* doc = new Document(m_nextId++, path, m_themes.current(), m_parking.get(), this);
    doc->view()->applySettings(m_settings);
    connect(doc, &Document::cursorMoved, this, [this] {
        if (!m_restoring)
            m_checkpoint.start();
    });
    connect(doc->view(), &ScintillaEditBase::verticalScrolled, this, [this] {
        if (!m_restoring)
            m_checkpoint.start();
    });
    connect(doc->view(), &EditorView::message, this, &Documents::message);
    doc->m_backupDelay.setSingleShot(true);
    doc->m_backupDelay.setInterval(1000);
    doc->m_backupLimit.setSingleShot(true);
    doc->m_backupLimit.setInterval(5000);
    connect(doc, &Document::textChanged, this, [this, doc] { scheduleBackup(doc); });
    connect(doc, &Document::modifiedChanged, this, [this, doc](bool modified) {
        if (!doc->m_loading && !modified)
            discardBackup(doc);
    });
    connect(&doc->m_backupDelay, &QTimer::timeout, this, [this, doc] { writeBackup(doc); });
    connect(&doc->m_backupLimit, &QTimer::timeout, this, [this, doc] { writeBackup(doc); });
    return doc;
}

bool Documents::load(Document* doc, Mode mode, bool useBackup, QString* failure)
{
    if (useBackup && doc->m_recovery) {
        const auto snapshot = m_backups->read(doc->m_backupWorkspace, doc->m_backupId);
        if (!snapshot)
            return false;
        doc->restore(*snapshot);
        doc->view()->sci(SCI_GOTOPOS, uptr_t(std::clamp<qint64>(snapshot->meta.cursor, 0, snapshot->utf8.size())));
        doc->view()->sci(SCI_SETFIRSTVISIBLELINE, snapshot->meta.firstLine);
        diskChanged(doc, {}, true);
        if (!doc->m_externalChangePending)
            emit message(QStringLiteral("已恢复未保存内容：%1").arg(doc->path()));
        return true;
    }
    const qint64 bytes = QFileInfo(doc->path()).size();
    if (mode == Mode::Normal &&
        bytes > std::min(50.0, m_settings.value("files.largeFileMB").toDouble()) * 1024 * 1024) {
        if (failure)
            *failure = QStringLiteral("文件超过当前大文件阈值，未重新加载：%1").arg(doc->path());
        emit largeFile(doc->path(), bytes);
        return false;
    }
    const QString error = doc->load(mode == Mode::ForceReadOnly);
    if (!error.isEmpty()) {
        if (failure)
            *failure = error;
        else
            emit message(error);
        return false;
    }
    doc->view()->sci(SCI_GOTOPOS, doc->m_restoreCursor);
    doc->view()->sci(SCI_SETFIRSTVISIBLELINE, doc->m_restoreLine);
    return true;
}

Document* Documents::open(const QString& path, Mode mode)
{
    const QString absolute = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    for (auto* doc : m_docs) {
        if (doc->path().compare(absolute, Qt::CaseInsensitive) == 0) {
            if (!doc->m_loaded && !load(doc, mode))
                return nullptr;
            setCurrent(doc);
            return doc;
        }
    }
    auto* doc = create(absolute);
    if (!load(doc, mode)) {
        delete doc;
        return nullptr;
    }
    m_docs.append(doc);
    emit opened(doc, int(m_docs.size()) - 1);
    setCurrent(doc);
    return doc;
}

Document* Documents::openAt(const QString& path, int line, int byteColumn, int byteLength)
{
    auto* doc = open(QDir::isAbsolutePath(path) ? path : QDir(m_workspace.root()).filePath(path));
    if (doc) {
        auto* view = doc->view();
        const auto start = view->sci(SCI_POSITIONFROMLINE, line - 1) + byteColumn;
        view->sci(SCI_SETSEL, start, start + byteLength);
        view->sci(SCI_SCROLLCARET);
    }
    return doc;
}

QString Documents::settingsWriteError(const QString& path) const
{
    for (auto* doc : m_docs) {
        if (doc->path().compare(path, Qt::CaseInsensitive) == 0 && (doc->isModified() || doc->m_externalChangePending))
            return QStringLiteral("settings.json 有未保存修改或待处理的外部修改，请先保存或放弃修改");
    }
    return {};
}

bool Documents::save(Document* doc)
{
    return saveAs(doc, doc->path());
}

bool Documents::saveAs(Document* doc, const QString& path)
{
    if (!doc->m_loaded && !load(doc, Mode::Normal))
        return false;
    // 恢复正文首次加载可能刚发出外改提示；用户接受基线前不得覆盖磁盘。
    if (doc->m_externalChangePending)
        return false;
    const QString absolute = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    for (auto* other : m_docs) {
        if (other != doc && other->path().compare(absolute, Qt::CaseInsensitive) == 0) {
            emit message(QStringLiteral("另一个标签已打开此文件：%1").arg(absolute));
            return false;
        }
    }
    bool accepted = true;
    emit saving(doc, &accepted);
    if (!accepted)
        return false;
    const QString error = doc->write(absolute);
    if (!error.isEmpty()) {
        qWarning().noquote() << error;
        emit message(error);
        return false;
    }
    discardBackup(doc);
    emit saved(doc);
    bool settingsOk = true;
    if (absolute.compare(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/settings.json",
                         Qt::CaseInsensitive) == 0) {
        const QString settingsError = m_settings.reload();
        if (!settingsError.isEmpty()) {
            emit message(settingsError);
            settingsOk = false;
        }
    }
    if (settingsOk)
        emit message(doc->m_saveWarning.isEmpty() ? QStringLiteral("已保存 %1 · %2").arg(doc->path(), doc->encoding())
                                                  : doc->m_saveWarning);
    m_checkpoint.start();
    return true;
}

void Documents::setCurrent(Document* doc)
{
    if (doc && !doc->m_loaded && !load(doc, Mode::Normal))
        return;
    if (m_current == doc)
        return;
    m_current = doc;
    emit currentChanged(doc);
    if (!m_restoring)
        m_checkpoint.start();
}

bool Documents::confirmModified(QWidget* parent)
{
    QList<Document*> modified;
    QStringList paths;
    for (auto* doc : m_docs) {
        if (doc->isModified()) {
            modified.append(doc);
            paths.append(doc->path());
        }
    }
    if (modified.isEmpty())
        return true;

    QMessageBox dialog(QMessageBox::Question, "未保存的修改", "保存以下文件的修改？\n\n" + paths.join('\n'),
                       QMessageBox::NoButton, parent);
    dialog.setTextFormat(Qt::PlainText);
    auto* saveAll = dialog.addButton("全部保存", QMessageBox::AcceptRole);
    auto* discard = dialog.addButton("不保存", QMessageBox::DestructiveRole);
    auto* cancel = dialog.addButton("取消", QMessageBox::RejectRole);
    dialog.setDefaultButton(cancel);
    dialog.setEscapeButton(cancel);
    dialog.exec();
    if (dialog.clickedButton() == saveAll) {
        for (auto* doc : modified)
            if (!save(doc))
                return false;
        return true;
    }
    if (dialog.clickedButton() == discard) {
        // 保留仍在磁盘上的标签及位置，立即恢复磁盘内容；已删除的文件才关闭。
        for (auto* doc : modified) {
            if (!QFileInfo::exists(doc->path())) {
                close(doc);
                continue;
            }
            reload(doc);
            if (doc->isModified())
                return false; // 读取失败时 reload 已报告原因，不放行到恢复断言。
        }
        return true;
    }
    return false;
}

void Documents::close(Document* doc)
{
    discardBackup(doc);
    const int index = int(m_docs.indexOf(doc));
    m_docs.removeAt(index);
    if (m_current == doc) {
        setCurrent(nullptr);
        if (!m_docs.isEmpty())
            setCurrent(m_docs[std::min(index, int(m_docs.size()) - 1)]);
    }
    emit closed(doc); // 信号接收方立即移除标签和控件。
    // Ctrl+W 的接收者正是编辑器；等本轮输入事件结束再销毁，避免释放事件访问已销毁控件。
    doc->deleteLater();
    if (!m_restoring)
        m_checkpoint.start();
}

void Documents::move(int from, int to)
{
    m_docs.move(from, to);
    m_checkpoint.start();
}

void Documents::consumeFileChanges(const QJsonObject& batch)
{
    // 旧会话排空后保持冻结；切换失败会重新恢复并读取最新磁盘状态。
    if (!m_sessionActive) return;
    const auto changes = batch.value("changes").toArray();
    for (auto* doc : m_docs)
        diskChanged(doc, changes, batch.value("rescan").toBool());
}

void Documents::diskChanged(Document* doc, const QJsonArray& changes, bool rescan)
{
    const auto contains = [](const QString& path, const QString& prefix) {
        return path.compare(prefix, Qt::CaseInsensitive) == 0 || path.startsWith(prefix + '/', Qt::CaseInsensitive);
    };
    QFileInfo info(doc->path());
    bool affected = rescan;
    // 保留通知中的 rename 次序，连续改名可顺序映射同一文档。
    for (const auto& value : changes) {
        const auto change = value.toObject();
        const auto path = change.value("path").toString(), old = change.value("oldPath").toString();
        if (change.value("kind") == "rename" && contains(doc->path(), old)) {
            const bool caseOnly = old != path && old.compare(path, Qt::CaseInsensitive) == 0;
            // 同目录替换会先把原名移到备份；原名仍存在时保留标签，用同一快照核对保存基线。
            if (!caseOnly && doc->path().compare(old, Qt::CaseInsensitive) == 0 && info.exists()) {
                affected = true;
                continue;
            }
            doc->m_path = path + doc->path().mid(old.size());
            info.setFile(doc->path());
            affected = true;
            emit doc->stateChanged();
            if (doc->isModified())
                writeBackup(doc);
            m_checkpoint.start();
        }
        if (contains(doc->path(), path))
            affected = true;
    }
    if (!affected || !doc->m_loaded)
        return;
    if (!info.exists()) {
        if (!doc->m_deleted) {
            doc->m_deleted = true;
            emit doc->stateChanged();
        }
        return;
    }
    if (!doc->m_deleted && info.lastModified() == doc->m_savedMtime && info.size() == doc->m_savedSize)
        return;
    const bool deleted = doc->m_deleted;
    doc->m_deleted = false;
    if (deleted)
        emit doc->stateChanged();
    if (doc->isModified()) {
        if (!doc->m_externalChangePending) {
            doc->m_externalChangePending = true;
            emit doc->externalChange();
        }
    } else
        reload(doc);
}

void Documents::reload(Document* doc)
{
    const auto error = reloadError(doc);
    if (!error.isEmpty())
        emit message(error);
}

QString Documents::reloadError(Document* doc)
{
    doc->m_restoreCursor = int(doc->view()->sci(SCI_GETCURRENTPOS));
    doc->m_restoreLine = int(doc->view()->sci(SCI_GETFIRSTVISIBLELINE));
    QString error;
    if (load(doc, doc->m_forceReadOnly ? Mode::ForceReadOnly : Mode::Normal, false, &error))
        discardBackup(doc);
    return error;
}

void Documents::keepMine(Document* doc)
{
    doc->rememberDisk();
    emit doc->stateChanged();
    if (doc->isModified())
        writeBackup(doc);
}

bool Documents::backupEligible(Document* doc)
{
    if (doc->m_loading || !doc->isLoaded())
        return false;
    if (!doc->isModified() || doc->isReadOnly()) {
        discardBackup(doc);
        return false;
    }
    const bool tooLarge = doc->view()->sci(SCI_GETLENGTH) > 10 * 1024 * 1024;
    if (tooLarge) {
        discardBackup(doc);
        if (!doc->m_backupTooLarge)
            emit message(QStringLiteral("此文件超过 10 MiB，不进行崩溃备份：%1").arg(doc->path()));
    }
    doc->m_backupTooLarge = tooLarge;
    return !tooLarge;
}

void Documents::scheduleBackup(Document* doc)
{
    if (!backupEligible(doc))
        return;
    doc->m_backupDelay.start();
    // 连续输入只能推迟停顿截止，不能让第一次待备份编辑一直没有快照。
    if (!doc->m_backupLimit.isActive())
        doc->m_backupLimit.start();
}

void Documents::writeBackup(Document* doc)
{
    doc->m_backupDelay.stop();
    doc->m_backupLimit.stop();
    if (doc->m_recovery) {
        // 未激活的恢复标签也可能随目录改名；正文仍取旧快照，不装入编辑器。
        auto snapshot = m_backups->read(doc->m_backupWorkspace, doc->m_backupId);
        if (snapshot) {
            snapshot->meta.path = doc->path();
            doc->m_recovery = snapshot->meta;
            m_backups->write(std::move(*snapshot));
        }
        return;
    }
    if (!backupEligible(doc))
        return;
    if (doc->m_backupId.isEmpty()) {
        doc->m_backupId = QUuid::createUuid().toString(QUuid::Id128);
        doc->m_backupWorkspace = m_sessionRoot;
    }
    auto bytes = doc->snapshotUtf8();
    const bool exists = doc->m_savedMtime.isValid();
    BackupMeta meta{1,
                    doc->m_backupId,
                    doc->m_backupWorkspace,
                    doc->path(),
                    doc->encoding(),
                    doc->eol(),
                    doc->bom(),
                    {exists, exists ? std::optional(doc->m_savedMtime.toMSecsSinceEpoch()) : std::nullopt,
                     exists ? doc->m_savedSize : -1},
                    doc->view()->sci(SCI_GETCURRENTPOS),
                    int(doc->view()->sci(SCI_GETFIRSTVISIBLELINE)),
                    doc->textVersion(),
                    bytes.size()};
    m_backups->write({std::move(meta), std::move(bytes)});
}

void Documents::discardBackup(Document* doc)
{
    doc->m_backupDelay.stop();
    doc->m_backupLimit.stop();
    if (!doc->m_backupId.isEmpty()) {
        m_backups->discard(doc->m_backupWorkspace, doc->m_backupId);
        doc->m_backupId.clear();
    }
    doc->m_recovery.reset();
}

void Documents::saveSession()
{
    if (m_restoring || !m_sessionActive)
        return;
    QJsonArray tabs;
    int active = -1;
    for (auto* doc : m_docs) {
        if (doc == m_current)
            active = int(tabs.size());
        const bool loaded = doc->m_loaded && doc->view();
        tabs.append(
            QJsonObject{{"path", doc->path()},
                        {"cursor", loaded ? int(doc->view()->sci(SCI_GETCURRENTPOS)) : doc->m_restoreCursor},
                        {"firstLine", loaded ? int(doc->view()->sci(SCI_GETFIRSTVISIBLELINE)) : doc->m_restoreLine}});
    }
    m_session.setWorkspaceValue("workspace.tabs", m_sessionRoot, QJsonObject{{"tabs", tabs}, {"active", active}});
}

void Documents::prepareWorkspaceChange()
{
    m_checkpoint.stop();
    saveSession();
    for (auto* doc : m_docs) {
        doc->m_backupDelay.stop();
        doc->m_backupLimit.stop();
    }
    m_backups->finish();
    m_sessionActive = false;
}

void Documents::restoreSession()
{
    Q_ASSERT(std::none_of(m_docs.begin(), m_docs.end(), [](Document* doc) { return doc->isModified(); }));
    m_restoring = true;
    m_checkpoint.stop();
    // 切换工作区前由 rootChanged 连接保存旧标签；恢复时不写回空的中间状态。
    m_current = nullptr;
    emit currentChanged(nullptr);
    for (auto* doc : std::as_const(m_docs)) {
        emit closed(doc);
        delete doc;
    }
    m_docs.clear();
    m_sessionRoot = m_workspace.root();
    m_sessionActive = true;
    const auto saved = m_session.workspaceValue("workspace.tabs", m_sessionRoot).toObject();
    const auto tabs = saved.value("tabs").toArray();
    const int activeIndex = saved.value("active").toInt(-1);
    Document* active = nullptr;
    for (int index = 0; index < tabs.size(); ++index) {
        const auto entry = tabs[index];
        const auto tab = entry.toObject();
        const QString path = tab.value("path").toString();
        if (!QFileInfo::exists(path))
            continue;
        auto* doc = create(path);
        doc->m_restoreCursor = tab.value("cursor").toInt();
        doc->m_restoreLine = tab.value("firstLine").toInt();
        m_docs.append(doc);
        if (index == activeIndex)
            active = doc;
        emit opened(doc, int(m_docs.size()) - 1);
    }
    for (const auto& meta : m_backups->scan(m_sessionRoot)) {
        Document* doc = nullptr;
        for (auto* existing : std::as_const(m_docs))
            if (existing->path().compare(meta.path, Qt::CaseInsensitive) == 0) {
                doc = existing;
                break;
            }
        const bool appended = !doc;
        if (!doc) {
            doc = create(meta.path);
            m_docs.append(doc);
        }
        doc->m_backupId = meta.backupId;
        doc->m_backupWorkspace = meta.workspace;
        doc->m_recovery = meta;
        doc->m_encoding = meta.encoding;
        doc->m_bom = meta.bom;
        doc->m_deleted = !QFileInfo::exists(meta.path);
        doc->m_restoreCursor = int(meta.cursor);
        doc->m_restoreLine = meta.firstLine;
        if (appended)
            emit opened(doc, int(m_docs.size()) - 1);
        else
            emit doc->modifiedChanged(true);
    }
    if (!m_docs.isEmpty())
        setCurrent(active ? active : m_docs.first());
    else
        emit currentChanged(nullptr);
    m_restoring = false;
}
} // namespace kestrel
