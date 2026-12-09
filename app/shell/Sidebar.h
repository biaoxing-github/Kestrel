#pragma once

#include <QWidget>

#include "theme/Theme.h"

class QButtonGroup;
class QPushButton;
class QStackedWidget;

namespace kestrel {

class FileIcons;
class FileTreePanel;
class Git;
class GitPanel;
class SearchPanel;
class Workspace;

// 左侧边栏（U3，默认宽 252px）：
// 顶部分段切换按钮“文件 / Git / 搜索”，下方用 QStackedWidget 切换内容面板。
class Sidebar : public QWidget {
    Q_OBJECT

public:
    enum class Page { Explorer = 0, Search = 1, Git = 2 };

    Sidebar(const Theme& theme, FileIcons& fileIcons, const Workspace& workspace, Git& git, QWidget* parent = nullptr);

    Page currentPage() const;
    void setCurrentPage(Page page);

    FileTreePanel* fileTree() const { return m_fileTree; }
    SearchPanel* searchPanel() const;
    GitPanel* gitPanel() const;
    SearchPanel* searchPanelIfCreated() const { return m_searchPanel; }
    GitPanel* gitPanelIfCreated() const { return m_gitPanel; }

    void applyTheme(const Theme& theme);

signals:
    void pageChanged(Page page);
    void searchPanelCreated(SearchPanel* panel);
    void gitPanelCreated(GitPanel* panel);

private:
    SearchPanel* ensureSearchPanel();
    GitPanel* ensureGitPanel();

    Theme m_theme;
    FileIcons& m_fileIcons;
    Git& m_git;
    QButtonGroup* m_tabs;
    QPushButton* m_explorerTab;
    QPushButton* m_gitTab;
    QPushButton* m_searchTab;
    QStackedWidget* m_stack;
    FileTreePanel* m_fileTree;
    QWidget* m_searchPlaceholder = nullptr;
    QWidget* m_gitPlaceholder = nullptr;
    SearchPanel* m_searchPanel = nullptr;
    GitPanel* m_gitPanel = nullptr;
};

} // namespace kestrel
