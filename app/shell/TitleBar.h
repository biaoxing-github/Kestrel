#pragma once

#include <QWidget>

class QAction;
class QLabel;
class QPushButton;
class QToolButton;

namespace kestrel {

class ThemeManager;
class ThemeMenu;
struct Theme;

// 38px 一体化无边框标题栏（U2，严格对照原型 Section 1 .titlebar）：
// 左侧：22×22 品牌箭头徽标 + 可点击工作区按钮（带下拉箭头）；
// 居中：260–420px shadcn Command 入口（“搜索文件、命令…” + 18px Ctrl K 胶囊）；
// 右侧：侧栏开关、终端开关、主题选择胶囊（9px 色点 + 主题名 + 下拉箭头）、明暗切换 + 1px 分隔线 + 系统窗口按钮。
// 所有可点击控件通过 interactiveWidgets() 交给 QWindowKit 设为 hit-test 可见。
class TitleBar : public QWidget {
    Q_OBJECT

public:
    TitleBar(QWidget* window, ThemeManager& themes, QList<QAction*> themeActions);

    QList<QWidget*> interactiveWidgets() const;
    QToolButton* minButton() const { return m_min; }
    QToolButton* maxButton() const { return m_max; }
    QToolButton* closeButton() const { return m_close; }
    QWidget* commandTrigger() const;
    ThemeMenu* themeMenu() const { return m_themeMenu; }

    void setWorkspaceName(const QString& name, const QString& fullPath = {});
    void setSidebarChecked(bool visible);
    void setTerminalChecked(bool visible);
    void applyTheme(const Theme& theme);

signals:
    void openFolderRequested();
    void commandPaletteRequested();
    void sidebarToggleRequested();
    void terminalToggleRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void updateMaxIcon();
    void popupThemeMenu();

    QWidget* m_window;
    QLabel* m_brand;
    QPushButton* m_workspaceButton;
    QLabel* m_workspaceLabel;
    QLabel* m_workspaceChevron;
    QPushButton* m_commandTrigger;
    QLabel* m_commandIcon;
    QPushButton* m_themeButton;
    QLabel* m_themeDot;
    QLabel* m_themeName;
    QLabel* m_themeChevron;
    ThemeMenu* m_themeMenu;
    QToolButton* m_sidebarButton;
    QToolButton* m_terminalButton;
    QToolButton* m_modeButton;
    QToolButton* m_min;
    QToolButton* m_max;
    QToolButton* m_close;
    QColor m_icon;
    QColor m_iconHover;
    QColor m_muted;
};

} // namespace kestrel
