#include "core/CoreBridge.h"

#include "core/Settings.h"
#include "core/SingleInstance.h"
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

namespace kestrel {

void Waker::wake() const
{
    // 以 m_target 为上下文对象：CoreBridge 销毁后，尚未执行的排队调用会被 Qt 丢弃。
    QMetaObject::invokeMethod(m_target, [t = m_target] { t->drainEvents(); }, Qt::QueuedConnection);
}

CoreBridge::CoreBridge(const QString& logDir, const Settings& settings, QObject* parent)
    : CoreBridge(logDir, settings, LspInstallResources{QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/servers", {}}, parent)
{
}

CoreBridge::CoreBridge(const QString& logDir, const Settings& settings, const QString& instanceIdentity, QObject* parent)
    : CoreBridge(logDir, settings, parent)
{
    m_instanceKey = QString::fromLatin1(QCryptographicHash::hash(instanceIdentity.toCaseFolded().toUtf8(), QCryptographicHash::Sha1).toHex());
}

CoreBridge::CoreBridge(const QString& logDir, const Settings& settings, const LspInstallResources& resources, QObject* parent)
    : QObject(parent)
    , m_core(core_new(std::make_unique<Waker>(this), logDir.toStdString(), resources.serversDir.toStdString(), resources.manifestJson.toStdString()))
    , m_settings(&settings)
    , m_logDirectory(logDir)
    , m_instanceKey(QString::fromLatin1(QCryptographicHash::hash(SingleInstance::serverName().toCaseFolded().toUtf8(), QCryptographicHash::Sha1).toHex()))
{
}

void CoreBridge::drainEvents()
{
    for (const Event& ev : m_core->drain_events()) {
        switch (ev.kind) {
        case EventKind::TasksClosed:
            emit tasksClosed(ev.id);
            break;
        case EventKind::LspSessionClosed:
            emit lspSessionClosed(ev.id);
            break;
        case EventKind::TasksList:
            emit tasksListed(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::TaskState:
            emit taskStateChanged(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::FuzzySnapshot: {
            const auto& s = ev.fuzzy_snapshot;
            if (m_fuzzySession == 0 || s.session != m_fuzzySession || s.generation != m_fuzzyGen ||
                s.snapshot <= m_fuzzySnapshot)
                break;
            m_fuzzySnapshot = s.snapshot;
            emit fuzzySnapshot({s.session, s.generation, s.snapshot, s.total,
                QString::fromUtf8(s.query.data(), qsizetype(s.query.size())), s.done,
                QString::fromUtf8(s.error.data(), qsizetype(s.error.size()))});
            break;
        }
        case EventKind::FuzzyPage: {
            const auto& p = ev.fuzzy_page;
            if (m_fuzzySession == 0 || p.session != m_fuzzySession || p.generation != m_fuzzyGen)
                break;
            FuzzyPageData page{p.session, p.generation, p.snapshot, p.request, p.start, p.total,
                               p.stale || p.snapshot != m_fuzzySnapshot, {}};
            if (!page.stale) {
                page.rows.reserve(qsizetype(p.rows.size()));
                for (const auto& row : p.rows) {
                    FuzzyRowData value{QString::fromUtf8(row.id.data(), qsizetype(row.id.size())), row.kind,
                        QString::fromUtf8(row.title.data(), qsizetype(row.title.size())),
                        QString::fromUtf8(row.path.data(), qsizetype(row.path.size())), {}};
                    value.positions.reserve(qsizetype(row.positions.size()));
                    for (auto position : row.positions)
                        value.positions.append(int(position));
                    page.rows.append(std::move(value));
                }
            }
            emit fuzzyRows(page);
            break;
        }
        case EventKind::FuzzyLocation: {
            const auto& p = ev.fuzzy_location;
            if (m_fuzzySession == 0 || p.session != m_fuzzySession || p.generation != m_fuzzyGen)
                break;
            const bool stale = p.stale || p.snapshot != m_fuzzySnapshot;
            emit fuzzyLocated({p.session, p.generation, p.snapshot, p.request, stale, p.found && !stale, p.row});
            break;
        }
        case EventKind::LspInstallProgress:
            emit lspInstallProgress(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::LspServers:
            emit lspServers(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::LspStatus:
            emit lspStatus(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::Diagnostics:
            emit diagnostics(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::LspResponse:
            emit lspResponse(ev.id, QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::FileChanges:
            emit fileChanges(ev.id,
                             QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::GitStatus:
            emit gitStatus(ev.id,
                           QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::GitDiff:
            emit gitDiff(ev.id,
                         QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::GitOpDone:
            emit gitOpDone(ev.id,
                           QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::SearchHits:
            emit searchHits(ev.id,
                            QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).array());
            break;
        case EventKind::SearchDone:
            emit searchDone(ev.id,
                            QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object());
            break;
        case EventKind::FileList: {
            const auto o = QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object();
            QStringList paths;
            for (const auto& path : o.value("paths").toArray())
                paths.append(path.toString());
            emit fileList(ev.id, paths, o.value("done").toBool());
            break;
        }
        case EventKind::Error: {
            const QJsonObject o =
                QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object();
            emit coreError(o.value("source").toString(), o.value("message").toString());
            break;
        }
        case EventKind::SelfTest:
            emit selfTestEvent(ev.id);
            break;
        case EventKind::TermDirty:
            emit termDirty(ev.id);
            break;
        case EventKind::TermExit: {
            const auto o = QJsonDocument::fromJson(QByteArray(ev.json.data(), qsizetype(ev.json.size()))).object();
            emit termExit(ev.id, o.value("code"));
            break;
        }
        }
    }
}

quint64 CoreBridge::startSearch(const QString& root, const QString& query, const QJsonObject& options)
{
    auto o = options;
    o.insert("query", query);
    o.insert("excludes", m_settings->value("search.exclude"));
    const auto gen = m_nextGen++;
    m_core->search_start(gen, root.toStdString(), QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString());
    return gen;
}

quint64 CoreBridge::listFiles(const QString& root)
{
    auto excludes = m_settings->value("search.exclude").toArray();
    for (const auto& pattern : m_settings->value("files.exclude").toArray())
        excludes.append(pattern);
    const QJsonObject options{{"excludes", excludes}};
    const auto gen = m_nextGen++;
    m_core->list_files(gen, root.toStdString(), QJsonDocument(options).toJson(QJsonDocument::Compact).toStdString());
    return gen;
}

quint64 CoreBridge::openFuzzy(const QString& root)
{
    auto excludes = m_settings->value("search.exclude").toArray();
    for (const auto& pattern : m_settings->value("files.exclude").toArray())
        excludes.append(pattern);
    m_fuzzySession = m_nextGen++;
    m_fuzzyGen = 0;
    m_fuzzySnapshot = 0;
    m_core->fuzzy_open(m_fuzzySession, root.toStdString(),
                       QJsonDocument(QJsonObject{{"excludes", excludes}}).toJson(QJsonDocument::Compact).toStdString());
    return m_fuzzySession;
}

quint64 CoreBridge::queryFuzzy(quint64 session, const QString& query, const QJsonArray& entries)
{
    Q_ASSERT(session == m_fuzzySession && session != 0);
    m_fuzzyGen = m_nextGen++;
    m_fuzzySnapshot = 0;
    m_core->fuzzy_query(session, m_fuzzyGen, query.trimmed().toStdString(),
                        QJsonDocument(entries).toJson(QJsonDocument::Compact).toStdString());
    return m_fuzzyGen;
}

void CoreBridge::closeFuzzy(quint64 session)
{
    if (session == m_fuzzySession) {
        m_fuzzySession = 0;
        m_fuzzyGen = 0;
        m_fuzzySnapshot = 0;
    }
    m_core->fuzzy_close(session);
}

quint64 CoreBridge::requestFuzzyRows(quint64 session, quint64 gen, quint64 snapshot, quint32 start, quint32 count)
{
    Q_ASSERT(session == m_fuzzySession && gen == m_fuzzyGen && session != 0);
    const auto request = m_nextGen++;
    m_core->fuzzy_rows(session, gen, snapshot, request, start, count);
    return request;
}

quint64 CoreBridge::locateFuzzyItem(quint64 session, quint64 gen, quint64 snapshot, const QString& id)
{
    Q_ASSERT(session == m_fuzzySession && gen == m_fuzzyGen && session != 0);
    const auto request = m_nextGen++;
    m_core->fuzzy_locate(session, gen, snapshot, request, id.toStdString());
    return request;
}

int CoreBridge::fuzzyScore(QStringView pattern, QStringView text, QList<int>* positions)
{
    const auto result = fuzzy_score({reinterpret_cast<const uint16_t*>(pattern.utf16()), size_t(pattern.size())},
                                    {reinterpret_cast<const uint16_t*>(text.utf16()), size_t(text.size())});
    if (positions) {
        positions->clear();
        positions->reserve(qsizetype(result.positions.size()));
        for (const auto position : result.positions)
            positions->append(int(position));
    }
    return result.score;
}

} // namespace kestrel
