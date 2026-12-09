#include "shell/Sidebar.h"

#include <QButtonGroup>
#include <QHBoxLayout>
#include <QPushButton>
#include <QStackedWidget>
#include <QVBoxLayout>

#include "panels/FileTreePanel.h"
#include "panels/GitPanel.h"
#include "panels/SearchPanel.h"
#include "theme/Icons.h"

namespace kestrel {

Sidebar::Sidebar(const Theme& theme, FileIcons& fileIcons, const Workspace& workspace, Git& git, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_fileIcons(fileIcons)
    , m_git(git)
{
    setObjectName("Sidebar");
    setAttribute(Qt::WA_StyledBackground);
    setMinimumWidth(180);

    // 原型 .sidebar-tabs-wrap + .segmented-tabs：紧凑 3 格分段切换器（文件 / Git / 搜索）
    auto* tabsWrap = new QWidget(this);
    auto* wrapLayout = new QHBoxLayout(tabsWrap);
    wrapLayout->setContentsMargins(10, 8, 10, 6);
    wrapLayout->setSpacing(0);

    auto* segmented = new QWidget(tabsWrap);
    segmented->setObjectName("SegmentedTabs");
    segmented->setAttribute(Qt::WA_StyledBackground);
    auto* segLayout = new QHBoxLayout(segmented);
    segLayout->setContentsMargins(2, 2, 2, 2);
    segLayout->setSpacing(2);

    auto makeTab = [&](const QString& label) {
        auto* btn = new QPushButton(label, segmented);
        btn->setObjectName("SegTab");
        btn->setCheckable(true);
        btn->setFocusPolicy(Qt::NoFocus);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setFixedHeight(24);
        btn->setIconSize({12, 12});
        return btn;
    };

    m_explorerTab = makeTab(QStringLiteral(" 文件"));
    m_gitTab = makeTab(QStringLiteral(" Git"));
    m_searchTab = makeTab(QStringLiteral(" 搜索"));
    m_explorerTab->setChecked(true);
    segLayout->addWidget(m_explorerTab, 1);
    segLayout->addWidget(m_gitTab, 1);
    segLayout->addWidget(m_searchTab, 1);
    wrapLayout->addWidget(segmented);

    m_tabs = new QButtonGroup(this);
    m_tabs->setExclusive(true);
    m_tabs->addButton(m_explorerTab, int(Page::Explorer));
    m_tabs->addButton(m_searchTab, int(Page::Search));
    m_tabs->addButton(m_gitTab, int(Page::Git));

    // 首帧仅构造默认可见的文件树；搜索与 Git 面板以轻占位推迟到首次切换/访问时按需创建。
    m_fileTree = new FileTreePanel(theme, fileIcons, workspace, this);
    m_searchPlaceholder = new QWidget(this);
    m_gitPlaceholder = new QWidget(this);

    m_stack = new QStackedWidget(this);
    m_stack->addWidget(m_fileTree);
    m_stack->addWidget(m_searchPlaceholder);
    m_stack->addWidget(m_gitPlaceholder);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(tabsWrap);
    layout->addWidget(m_stack, 1);

    connect(m_tabs, &QButtonGroup::idClicked, this, [this](int id) {
        if (Page(id) == Page::Search)
            ensureSearchPanel();
        else if (Page(id) == Page::Git)
            ensureGitPanel();
        m_stack->setCurrentIndex(id);
        emit pageChanged(Page(id));
    });

    applyTheme(theme);
}

Sidebar::Page Sidebar::currentPage() const
{
    return Page(m_stack->currentIndex());
}

void Sidebar::setCurrentPage(Page page)
{
    const int idx = int(page);
    if (page == Page::Search)
        ensureSearchPanel();
    else if (page == Page::Git)
        ensureGitPanel();
    if (m_stack->currentIndex() == idx)
        return;
    m_stack->setCurrentIndex(idx);
    if (auto* btn = m_tabs->button(idx))
        btn->setChecked(true);
    emit pageChanged(page);
}

SearchPanel* Sidebar::searchPanel() const
{
    return const_cast<Sidebar*>(this)->ensureSearchPanel();
}

GitPanel* Sidebar::gitPanel() const
{
    return const_cast<Sidebar*>(this)->ensureGitPanel();
}

SearchPanel* Sidebar::ensureSearchPanel()
{
    if (m_searchPanel)
        return m_searchPanel;
    const int cur = m_stack->currentIndex();
    m_searchPanel = new SearchPanel(m_theme, m_fileIcons, m_stack);
    m_stack->removeWidget(m_searchPlaceholder);
    delete m_searchPlaceholder;
    m_searchPlaceholder = nullptr;
    m_stack->insertWidget(int(Page::Search), m_searchPanel);
    m_stack->setCurrentIndex(cur);
    emit searchPanelCreated(m_searchPanel);
    return m_searchPanel;
}

GitPanel* Sidebar::ensureGitPanel()
{
    if (m_gitPanel)
        return m_gitPanel;
    const int cur = m_stack->currentIndex();
    m_gitPanel = new GitPanel(m_theme, m_fileIcons, m_git, m_stack);
    m_stack->removeWidget(m_gitPlaceholder);
    delete m_gitPlaceholder;
    m_gitPlaceholder = nullptr;
    m_stack->insertWidget(int(Page::Git), m_gitPanel);
    m_stack->setCurrentIndex(cur);
    emit gitPanelCreated(m_gitPanel);
    return m_gitPanel;
}

void Sidebar::applyTheme(const Theme& theme)
{
    m_theme = theme;
    const QColor fg = theme.color("fg-secondary");
    const QColor active = theme.color("fg-primary");
    m_explorerTab->setIcon(icons::make("folder", fg, active, 12));
    m_gitTab->setIcon(icons::make("git-branch", fg, active, 12));
    m_searchTab->setIcon(icons::make("search", fg, active, 12));
    m_fileTree->applyTheme(theme);
    if (m_searchPanel)
        m_searchPanel->applyTheme(theme);
    if (m_gitPanel)
        m_gitPanel->applyTheme(theme);
}

} // namespace kestrel
