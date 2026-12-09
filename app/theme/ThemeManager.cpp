#include "theme/ThemeManager.h"

#include <algorithm>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include "kestrel_bridge/bridge.h"
#include "rust/cxx.h"

#include "core/Session.h"

namespace kestrel {

namespace {

const QString kDefaultDark = QStringLiteral("builtin:shadcn-zinc");
const QString kDefaultLight = QStringLiteral("builtin:shadcn-paper");
const QString kKeyCurrent = QStringLiteral("theme.current");
const QString kKeyLastDark = QStringLiteral("theme.lastDark");
const QString kKeyLastLight = QStringLiteral("theme.lastLight");

int groupRank(const Theme& t)
{
    return t.imported ? 0 : (t.dark ? 2 : 1);
} // 菜单顺序：已导入 / 亮色 / 深色

} // namespace

QColor Theme::color(const QString& token) const
{
    const auto it = colors.constFind(token);
    if (it != colors.constEnd())
        return *it;
    qWarning() << "主题缺少颜色令牌" << token;
    return QColor(Qt::magenta); // 显眼的颜色，便于发现漏掉的令牌
}

ThemeManager::ThemeManager(Session& session, QObject* parent)
    : QObject(parent)
    , m_session(session)
{
    connect(&m_session, &Session::committed, this, &ThemeManager::onSessionCommitted);
}

QString ThemeManager::userThemeDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/themes";
}

std::optional<Theme> ThemeManager::compile(const QString& path, const QString& id, bool imported, QString* error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *error = f.errorString();
        return std::nullopt;
    }
    const QByteArray text = f.readAll();
    const QByteArray fallbackName = QFileInfo(path).completeBaseName().toUtf8();
    QJsonObject o;
    try {
        const rust::String out = compile_theme(rust::Str(text.constData(), size_t(text.size())),
                                               rust::Str(fallbackName.constData(), size_t(fallbackName.size())));
        o = QJsonDocument::fromJson(QByteArray(out.data(), qsizetype(out.size()))).object();
    } catch (const std::exception& e) { // rust::Error，或文件不是 UTF-8 时 rust::Str 抛出的异常
        *error = QString::fromUtf8(e.what());
        return std::nullopt;
    }

    Theme t;
    t.id = id;
    t.path = path;
    t.imported = imported;
    t.name = o.value("name").toString();
    t.dark = o.value("dark").toBool();
    const QJsonObject colors = o.value("colors").toObject();
    for (auto it = colors.constBegin(); it != colors.constEnd(); ++it)
        t.colors.insert(it.key(), QColor(it.value().toString()));
    const QJsonArray ansi = o.value("ansi").toArray();
    for (size_t i = 0; i < t.ansi.size(); ++i)
        t.ansi[i] = QColor(ansi.at(qsizetype(i)).toString());
    return t;
}

void ThemeManager::load()
{
    m_themes.clear();
    m_loadErrors.clear();
    auto add = [this](const QString& path, const QString& id, bool imported) {
        QString error;
        if (auto t = compile(path, id, imported, &error)) {
            m_themes.append(std::move(*t));
        } else {
            m_loadErrors << QStringLiteral("主题 %1 加载失败：%2").arg(QFileInfo(path).fileName(), error);
            qWarning().noquote() << m_loadErrors.last();
        }
    };
    for (const QFileInfo& fi : QDir(":/themes", "*.json").entryInfoList(QDir::Files))
        add(fi.filePath(), "builtin:" + fi.completeBaseName(), false);
    for (const QFileInfo& fi : QDir(userThemeDir(), "*.json *.jsonc").entryInfoList(QDir::Files))
        add(fi.filePath(), "user:" + fi.completeBaseName(), true);
    if (m_themes.isEmpty())
        qFatal("没有可用的主题：内置主题资源缺失");
    sort();

    const QString saved = m_session.value(kKeyCurrent).toString();
    m_currentId = indexOf(saved) >= 0 ? saved : (indexOf(kDefaultDark) >= 0 ? kDefaultDark : m_themes.first().id);
    m_lastDarkId = m_session.value(kKeyLastDark).toString();
    m_lastLightId = m_session.value(kKeyLastLight).toString();
    m_committedLastDarkId = m_lastDarkId;
    m_committedLastLightId = m_lastLightId;
    m_pendingCommits.clear();
    m_latestCommitOp = 0;
    qInfo().noquote() << QStringLiteral("已加载 %1 套主题，当前：%2").arg(m_themes.size()).arg(m_currentId);
}

void ThemeManager::sort()
{
    std::stable_sort(m_themes.begin(), m_themes.end(), [](const Theme& a, const Theme& b) {
        if (groupRank(a) != groupRank(b))
            return groupRank(a) < groupRank(b);
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
}

int ThemeManager::indexOf(const QString& id) const
{
    for (qsizetype i = 0; i < m_themes.size(); ++i) {
        if (m_themes[i].id == id)
            return int(i);
    }
    return -1;
}

const Theme& ThemeManager::current() const
{
    return m_themes[std::max(indexOf(m_currentId), 0)];
}

void ThemeManager::setCurrent(const QString& id)
{
    const int i = indexOf(id);
    if (i < 0)
        return;
    const Theme& t = m_themes[i];
    m_currentId = t.id;
    // 在 UI 侧单独记录最新明暗选择，快速连续切换时不从未提交的 Session 快照猜测。
    (t.dark ? m_lastDarkId : m_lastLightId) = t.id;
    const quint64 op =
        m_session.setValues(QJsonObject{{kKeyCurrent, t.id}, {t.dark ? kKeyLastDark : kKeyLastLight, t.id}});
    m_pendingCommits.insert(op, PendingCommit{t.id, t.dark});
    m_latestCommitOp = op;
    emit themeChanged(t);
}

void ThemeManager::onSessionCommitted(quint64 operation, const QString& error)
{
    const auto it = m_pendingCommits.find(operation);
    if (it == m_pendingCommits.end())
        return;
    const PendingCommit pending = it.value();
    m_pendingCommits.erase(it);
    if (error.isEmpty()) {
        (pending.dark ? m_committedLastDarkId : m_committedLastLightId) = pending.id;
        return;
    }
    // 持久化失败不篡改已提交记录；若无更新的未完成提交，按最后已提交状态收口（错误由 Session::failed 统一报告）。
    if (operation == m_latestCommitOp) {
        m_lastDarkId = m_committedLastDarkId;
        m_lastLightId = m_committedLastLightId;
    }
}

void ThemeManager::cycle()
{
    setCurrent(m_themes[(indexOf(m_currentId) + 1) % m_themes.size()].id);
}

QString ThemeManager::pickForMode(bool dark) const
{
    for (const QString& id : {dark ? m_lastDarkId : m_lastLightId, dark ? kDefaultDark : kDefaultLight}) {
        const int i = indexOf(id);
        if (i >= 0 && m_themes[i].dark == dark)
            return id;
    }
    const auto it = std::find_if(m_themes.begin(), m_themes.end(), [dark](const Theme& t) { return t.dark == dark; });
    return it != m_themes.end() ? it->id : QString();
}

void ThemeManager::toggleLightDark()
{
    setCurrent(pickForMode(!current().dark));
}

QString ThemeManager::importFile(const QString& path)
{
    QString error;
    if (!compile(path, {}, true, &error)) // 先校验，不合法的文件不复制
        return error;

    const QFileInfo src(path);
    const QString dest = QDir(userThemeDir()).filePath(src.fileName());
    if (QFileInfo(dest) != src) {
        QDir().mkpath(userThemeDir());
        QFile::remove(dest); // 同名主题视为更新，覆盖旧文件
        if (!QFile::copy(path, dest))
            return QStringLiteral("无法复制到 %1").arg(dest);
    }

    const QString id = "user:" + src.completeBaseName();
    auto t = compile(dest, id, true, &error);
    if (!t)
        return error;
    if (const int i = indexOf(id); i >= 0)
        m_themes[i] = std::move(*t);
    else
        m_themes.append(std::move(*t));
    sort();
    setCurrent(id);
    return {};
}

} // namespace kestrel
