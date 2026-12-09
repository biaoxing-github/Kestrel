#pragma once

#include <QList>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QPushButton;
class QToolButton;
class QVBoxLayout;

namespace kestrel {

class Commands;
class Workspace;

// 空编辑区欢迎页（参考 Lite XL：左 Logo + 打开文件夹，右最近项目与快捷键常用命令列表）。
class WelcomePage : public QWidget {
    Q_OBJECT

public:
    WelcomePage(const Theme& theme, Commands& commands, Workspace& workspace, QWidget* parent = nullptr);

    void applyTheme(const Theme& theme);
    void refreshShortcuts();
    void refreshRecent();
    static QString folderDisplayName(const QString& path);

signals:
    void recentProjectRequested(const QString& path);
    void recentProjectNewWindowRequested(const QString& path);

protected:
    void showEvent(QShowEvent* event) override;

private:
    struct CommandRow {
        QString id;
        const char* iconName;
        QLabel* iconLabel;
        QLabel* shortcutChip;
    };

    Commands& m_commands;
    Workspace& m_workspace;
    Theme m_theme;
    QLabel* m_logo;
    QPushButton* m_openFolderBtn;
    QWidget* m_recentSection;
    QVBoxLayout* m_recentLayout;
    QList<QLabel*> m_recentIcons;
    QList<QToolButton*> m_recentNewWinButtons;
    QList<CommandRow> m_rows;
};

} // namespace kestrel
