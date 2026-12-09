#pragma once

#include <optional>

#include <QHash>
#include <QList>
#include <QObject>

#include "theme/Theme.h"

namespace kestrel {

class Session;

// 主题列表与当前主题。内置主题来自 :/themes/*.json，用户主题来自 %APPDATA%\Kestrel\themes\*.json；
// 都是标准 VS Code color-theme.json，经 Rust compile_theme() 编译。
// 当前主题、最近使用的亮色 / 深色主题记录在 state.json。
class ThemeManager : public QObject {
    Q_OBJECT

public:
    explicit ThemeManager(Session& session, QObject* parent = nullptr);

    // 编译全部主题并恢复上次的选择；不发 themeChanged（启动时由调用方直接应用）。
    void load();

    const QList<Theme>& themes() const { return m_themes; }
    const Theme& current() const;
    QStringList loadErrors() const { return m_loadErrors; }

    void setCurrent(const QString& id);
    void cycle();
    void toggleLightDark();
    // 复制到用户主题目录并切换过去；成功返回空字符串，失败返回原因。
    QString importFile(const QString& path);

    static QString userThemeDir();

signals:
    void themeChanged(const Theme& theme);

private:
    struct PendingCommit {
        QString id;
        bool dark = true;
    };

    static std::optional<Theme> compile(const QString& path, const QString& id, bool imported, QString* error);
    void sort();
    int indexOf(const QString& id) const;
    QString pickForMode(bool dark) const;
    void onSessionCommitted(quint64 operation, const QString& error);

    Session& m_session;
    QList<Theme> m_themes;
    QString m_currentId;
    QString m_lastDarkId;
    QString m_lastLightId;
    QString m_committedLastDarkId;
    QString m_committedLastLightId;
    quint64 m_latestCommitOp = 0;
    QHash<quint64, PendingCommit> m_pendingCommits;
    QStringList m_loadErrors;
};

} // namespace kestrel
