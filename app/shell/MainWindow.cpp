#include "shell/MainWindow.h"

#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QCloseEvent>
#include <QCursor>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QMoveEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStyle>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>
#include <QWKWidgets/widgetwindowagent.h>
#include <algorithm>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include "core/Commands.h"
#include "core/CoreBridge.h"
#include "core/FileEvents.h"
#include "core/Git.h"
#include "core/Lsp.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Tasks.h"
#include "core/Workspace.h"
#include "editor/CompletionPopup.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "editor/HoverPopup.h"
#include "panels/FileTreePanel.h"
#include "panels/GitPanel.h"
#include "panels/ProblemsPanel.h"
#include "panels/SearchPanel.h"
#include "panels/TerminalView.h"
#include "shell/Breadcrumb.h"
#include "shell/CommandPalette.h"
#include "shell/FindBar.h"
#include "shell/LspInstallToast.h"
#include "shell/NotificationBar.h"
#include "shell/SettingsOverlay.h"
#include "shell/Sidebar.h"
#include "shell/StatusBar.h"
#include "shell/TabBar.h"
#include "shell/ThemeMenu.h"
#include "shell/TitleBar.h"
#include "shell/WelcomePage.h"
#include "theme/FileIcons.h"
#include "theme/Icons.h"
#include "theme/ThemeManager.h"

namespace kestrel {

namespace {

constexpr int kDefaultSidebarWidth = 252;
constexpr int kDefaultDrawerHeight = 194;

TabItem makeTabItem(const Document* doc)
{
    return {doc->id(),       QFileInfo(doc->path()).fileName(), doc->path(), doc->isModified(), doc->isReadOnly(),
            doc->isDeleted()};
}

// 仅作人类可读预览格式化命令数组（绝不反解析回 argv）。
QString formatTaskCommand(const QJsonArray& command)
{
    QStringList parts;
    parts.reserve(command.size());
    for (const QJsonValue& v : command) {
        const QString s = v.toString();
        if (s.isEmpty()) {
            parts.append(QStringLiteral("\"\""));
        } else {
            bool needsQuotes = false;
            for (const QChar c : s) {
                if (c.isSpace() || c == QLatin1Char('"')) {
                    needsQuotes = true;
                    break;
                }
            }
            if (needsQuotes) {
                QString escaped = s;
                escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
                parts.append(QLatin1Char('"') + escaped + QLatin1Char('"'));
            } else {
                parts.append(s);
            }
        }
    }
    return parts.join(QLatin1Char(' '));
}

QString formatTaskEnv(const QJsonObject& env)
{
    if (env.isEmpty())
        return {};
    QStringList keys = env.keys();
    std::sort(keys.begin(), keys.end());
    QStringList pairs;
    pairs.reserve(keys.size());
    for (const QString& k : keys)
        pairs.append(QStringLiteral("%1=%2").arg(k, env.value(k).toString()));
    return pairs.join(QStringLiteral(", "));
}

bool isTaskActiveState(const QString& state)
{
    return state == QStringLiteral("starting") || state == QStringLiteral("running") ||
           state == QStringLiteral("stopping");
}

void repolishWidget(QWidget* w)
{
    if (!w)
        return;
    w->style()->unpolish(w);
    w->style()->polish(w);
    w->update();
}

// 仅在窗口最小化时恢复，保留最小化前的普通或最大化状态；未最小化时不改动几何与布局。
void restoreIfMinimized(QWidget* window)
{
#ifdef Q_OS_WIN
    const auto hwnd = reinterpret_cast<HWND>(window->winId());
    if (::IsIconic(hwnd) || window->isMinimized()) {
        // Windows 任务栏最小化窗口无法仅靠 raise()/show() 恢复；SW_RESTORE 会还原到最小化前的普通或最大化状态。
        ::ShowWindow(hwnd, SW_RESTORE);
        if (window->isMinimized())
            window->setWindowState(window->windowState() & ~Qt::WindowMinimized);
    }
#else
    if (window->isMinimized()) {
        if (window->windowState() & Qt::WindowMaximized)
            window->showMaximized();
        else
            window->showNormal();
    }
#endif
}

// 抬升并尝试将目标顶层窗口切到前台；Windows 拒绝前台切换时只记录日志，不强抢焦点。
void bringWindowToFront(QWidget* window)
{
    restoreIfMinimized(window);
    window->raise();
    window->activateWindow();
#ifdef Q_OS_WIN
    const auto hwnd = reinterpret_cast<HWND>(window->winId());
    if (::GetForegroundWindow() != hwnd && !::SetForegroundWindow(hwnd))
        qWarning() << "外部打开未能将窗口切到前台（SetForegroundWindow 被系统拒绝），保留打开流程";
#endif
}

QString formatWindowTitle(const QString& root)
{
    if (root.isEmpty())
        return QStringLiteral("Kestrel — 无项目");
    return QStringLiteral("%1 — Kestrel").arg(WelcomePage::folderDisplayName(root));
}

} // namespace

MainWindow::MainWindow(const AppContext& context, QWidget* parent)
    : QWidget(parent)
    , m_ctx(context)
    , m_fileIcons(std::make_unique<FileIcons>(context.themes.current()))
{
    const Theme& initialTheme = m_ctx.themes.current();

    setObjectName("MainWindow");
    const QString initialRoot =
        m_ctx.workspace.root().isEmpty() ? m_ctx.windows.root() : m_ctx.workspace.root();
    m_layoutRoot = initialRoot;
    setWindowTitle(formatWindowTitle(initialRoot));
    setAttribute(Qt::WA_StyledBackground);

    m_ctx.commands.bindWindow(this);
    setupCommands();

    m_windowAgent = new QWK::WidgetWindowAgent(this);
    if (!m_windowAgent->setup(this))
        qWarning() << "QWindowKit 初始化失败，窗口将没有自定义标题栏行为";

    auto* cycleAction = m_ctx.commands.findChild<QAction*>("theme.cycle");
    auto* modeAction = m_ctx.commands.findChild<QAction*>("theme.toggleMode");
    m_titleBar = new TitleBar(this, m_ctx.themes, {cycleAction, modeAction});
    m_windowAgent->setTitleBar(m_titleBar);
    m_windowAgent->setSystemButton(QWK::WindowAgentBase::Minimize, m_titleBar->minButton());
    m_windowAgent->setSystemButton(QWK::WindowAgentBase::Maximize, m_titleBar->maxButton());
    m_windowAgent->setSystemButton(QWK::WindowAgentBase::Close, m_titleBar->closeButton());
    for (QWidget* w : m_titleBar->interactiveWidgets())
        m_windowAgent->setHitTestVisible(w);

    // 水平拆分：左侧 252px 侧栏 | 右侧主舞台
    m_hSplitter = new QSplitter(Qt::Horizontal, this);
    m_hSplitter->setObjectName("WorkbenchSplitter");
    m_hSplitter->setHandleWidth(1);
    m_hSplitter->setChildrenCollapsible(false);

    m_sidebar = new Sidebar(initialTheme, *m_fileIcons, m_ctx.workspace, m_ctx.git, m_hSplitter);
    m_hSplitter->addWidget(m_sidebar);

    // 右侧垂直拆分：上方编辑区（标签栏 + 面包屑 + 提示条 + 编辑器堆栈） | 下方底部终端抽屉
    m_vSplitter = new QSplitter(Qt::Vertical, m_hSplitter);
    m_vSplitter->setObjectName("WorkbenchSplitter");
    m_vSplitter->setHandleWidth(1);
    m_vSplitter->setChildrenCollapsible(false);

    auto* editorArea = new QWidget(m_vSplitter);
    editorArea->setObjectName("EditorArea");
    editorArea->setAttribute(Qt::WA_StyledBackground);
    auto* editorAreaLayout = new QVBoxLayout(editorArea);
    editorAreaLayout->setContentsMargins(0, 0, 0, 0);
    editorAreaLayout->setSpacing(0);

    m_tabBar = new TabBar(initialTheme, *m_fileIcons, editorArea);
    m_tabBar->hide();
    m_breadcrumb = new Breadcrumb(initialTheme, editorArea);
    m_breadcrumb->hide();
    m_notificationBar = new NotificationBar(initialTheme, editorArea);

    m_editorHost = new QWidget(editorArea);
    auto* hostLayout = new QVBoxLayout(m_editorHost);
    hostLayout->setContentsMargins(0, 0, 0, 0);
    hostLayout->setSpacing(0);

    m_editorStack = new QStackedWidget(m_editorHost);
    m_welcomePage = new WelcomePage(initialTheme, m_ctx.commands, m_ctx.workspace, m_editorStack);
    connect(m_welcomePage, &WelcomePage::recentProjectRequested, this, &MainWindow::switchToRecentProject);
    connect(m_welcomePage, &WelcomePage::recentProjectNewWindowRequested, this, &MainWindow::openInNewWindow);
    m_editorStack->addWidget(m_welcomePage);
    m_editorStack->setCurrentWidget(m_welcomePage);
    hostLayout->addWidget(m_editorStack);

    // FindBar / LspInstallToast / m_emptyEditor 等首帧隐藏的重控件改为首次使用时按需构造。

    editorAreaLayout->addWidget(m_tabBar);
    editorAreaLayout->addWidget(m_breadcrumb);
    editorAreaLayout->addWidget(m_notificationBar);
    editorAreaLayout->addWidget(m_editorHost, 1);

    // 底部抽屉容器（初始隐藏；包含“终端”和“诊断”双页签，TerminalView 仍仅在首次切换到终端时懒加载）
    m_drawer = new QWidget(m_vSplitter);
    m_drawer->setObjectName("BottomDrawer");
    m_drawer->setAttribute(Qt::WA_StyledBackground);
    m_drawer->hide();

    auto* drawerHeader = new QWidget(m_drawer);
    drawerHeader->setObjectName("DrawerHeader");
    drawerHeader->setAttribute(Qt::WA_StyledBackground);
    drawerHeader->setFixedHeight(32);
    auto* headerLayout = new QHBoxLayout(drawerHeader);
    headerLayout->setContentsMargins(10, 0, 10, 0);
    headerLayout->setSpacing(4);

    m_terminalTabBtn = new QPushButton(QStringLiteral("终端"), drawerHeader);
    m_terminalTabBtn->setObjectName("DrawerTabBtn");
    m_terminalTabBtn->setCheckable(true);
    m_terminalTabBtn->setChecked(true);
    m_terminalTabBtn->setFlat(true);
    m_terminalTabBtn->setFocusPolicy(Qt::NoFocus);
    m_terminalTabBtn->setCursor(Qt::PointingHandCursor);
    m_terminalTabBtn->setFixedHeight(24);
    connect(m_terminalTabBtn, &QPushButton::clicked, this, [this] {
        if (m_drawer->isHidden() || m_drawerStack->currentWidget() != m_terminalHost)
            toggleTerminal();
        else
            m_terminalTabBtn->setChecked(true);
    });

    m_problemsTabBtn = new QPushButton(QStringLiteral("诊断 0"), drawerHeader);
    m_problemsTabBtn->setObjectName("DrawerTabBtn");
    m_problemsTabBtn->setCheckable(true);
    m_problemsTabBtn->setChecked(false);
    m_problemsTabBtn->setFlat(true);
    m_problemsTabBtn->setFocusPolicy(Qt::NoFocus);
    m_problemsTabBtn->setCursor(Qt::PointingHandCursor);
    m_problemsTabBtn->setFixedHeight(24);
    connect(m_problemsTabBtn, &QPushButton::clicked, this, &MainWindow::showProblems);

    m_drawerClose = new QToolButton(drawerHeader);
    m_drawerClose->setObjectName("TitleIconButton");
    m_drawerClose->setAutoRaise(true);
    m_drawerClose->setFocusPolicy(Qt::NoFocus);
    m_drawerClose->setCursor(Qt::PointingHandCursor);
    m_drawerClose->setFixedSize(26, 26);
    m_drawerClose->setIconSize({11, 11});
    m_drawerClose->setToolTip(QStringLiteral("收起底部面板"));
    connect(m_drawerClose, &QToolButton::clicked, this, &MainWindow::closeDrawer);

    headerLayout->addWidget(m_terminalTabBtn);
    headerLayout->addWidget(m_problemsTabBtn);
    headerLayout->addStretch();
    headerLayout->addWidget(m_drawerClose);

    m_drawerStack = new QStackedWidget(m_drawer);
    m_terminalHost = new QWidget(m_drawerStack);
    auto* termHostLayout = new QVBoxLayout(m_terminalHost);
    termHostLayout->setContentsMargins(0, 0, 0, 0);
    termHostLayout->setSpacing(0);

    // 终端抽屉内的标签容器（4.18 R1：参考 VS Code terminalTabsList.ts / terminalTaskSystem.ts，MIT）：
    // 仅存在任务标签时显示，交互 shell 与各任务拥有独立标签页且互不覆盖输出。
    m_terminalTabsBar = new QWidget(m_terminalHost);
    m_terminalTabsBar->setObjectName("TerminalTabsBar");
    m_terminalTabsBar->setAttribute(Qt::WA_StyledBackground);
    m_terminalTabsBar->setFixedHeight(28);
    m_terminalTabsLayout = new QHBoxLayout(m_terminalTabsBar);
    m_terminalTabsLayout->setContentsMargins(8, 2, 8, 2);
    m_terminalTabsLayout->setSpacing(4);

    m_shellTabPill = new QWidget(m_terminalTabsBar);
    m_shellTabPill->setObjectName("TerminalTabPill");
    m_shellTabPill->setAttribute(Qt::WA_StyledBackground);
    m_shellTabPill->setFixedHeight(22);
    auto* shellPillLayout = new QHBoxLayout(m_shellTabPill);
    shellPillLayout->setContentsMargins(6, 0, 6, 0);
    shellPillLayout->setSpacing(4);
    m_shellTabBtn = new QPushButton(QStringLiteral("终端"), m_shellTabPill);
    m_shellTabBtn->setObjectName("TerminalTabBtn");
    m_shellTabBtn->setFlat(true);
    m_shellTabBtn->setFocusPolicy(Qt::NoFocus);
    m_shellTabBtn->setCursor(Qt::PointingHandCursor);
    m_shellTabBtn->setIconSize({11, 11});
    connect(m_shellTabBtn, &QPushButton::clicked, this, [this] { activateShellTab(true); });
    shellPillLayout->addWidget(m_shellTabBtn);

    m_taskStopBtn = new QPushButton(QStringLiteral("停止"), m_terminalTabsBar);
    m_taskStopBtn->setObjectName("TerminalStopBtn");
    m_taskStopBtn->setFlat(true);
    m_taskStopBtn->setFocusPolicy(Qt::NoFocus);
    m_taskStopBtn->setCursor(Qt::PointingHandCursor);
    m_taskStopBtn->setIconSize({10, 10});
    m_taskStopBtn->setToolTip(QStringLiteral("停止当前任务（Shift+F5）"));
    m_taskStopBtn->hide();
    connect(m_taskStopBtn, &QPushButton::clicked, this, &MainWindow::stopActiveTask);

    m_terminalTabsLayout->addWidget(m_shellTabPill);
    m_terminalTabsLayout->addStretch(1);
    m_terminalTabsLayout->addWidget(m_taskStopBtn);
    m_terminalTabsBar->hide();

    m_terminalStack = new QStackedWidget(m_terminalHost);
    termHostLayout->addWidget(m_terminalTabsBar);
    termHostLayout->addWidget(m_terminalStack, 1);

    m_drawerStack->addWidget(m_terminalHost);
    m_drawerStack->setCurrentWidget(m_terminalHost);

    auto* drawerLayout = new QVBoxLayout(m_drawer);
    drawerLayout->setContentsMargins(0, 0, 0, 0);
    drawerLayout->setSpacing(0);
    drawerLayout->addWidget(drawerHeader);
    drawerLayout->addWidget(m_drawerStack, 1);

    m_vSplitter->addWidget(editorArea);
    m_vSplitter->addWidget(m_drawer);
    m_vSplitter->setStretchFactor(0, 1);
    m_vSplitter->setStretchFactor(1, 0);

    m_hSplitter->addWidget(m_vSplitter);
    m_hSplitter->setStretchFactor(0, 0);
    m_hSplitter->setStretchFactor(1, 1);
    m_hSplitter->setSizes({m_sidebarWidth, 1028});

    m_statusBar = new StatusBar(initialTheme, this);
    m_statusBar->clearDocumentInfo();
    m_statusBar->showMessage(QStringLiteral("Kestrel %1 · core %2")
                                 .arg(KESTREL_VERSION, QString::fromStdString(std::string(core_version()))));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_titleBar);
    layout->addWidget(m_hSplitter, 1);
    layout->addWidget(m_statusBar);

    // 命令面板、补全/悬停浮层、查找栏、安装提示与诊断面板均首帧隐藏，首次使用时按需构造。
    m_lastSearchExclude = m_ctx.settings.value(QStringLiteral("search.exclude")).toArray();
    m_lastFilesExclude = m_ctx.settings.value(QStringLiteral("files.exclude")).toArray();

    // LSP 门面信号接线（Lsp::message 已在 main.cpp 接到 MainWindow::showMessage，此处不重复连接）
    connect(&m_ctx.lsp, &Lsp::statusChanged, this, &MainWindow::onLspStatusChanged);
    connect(&m_ctx.lsp, &Lsp::installProgress, this, &MainWindow::onLspInstallProgress);
    connect(&m_ctx.lsp, &Lsp::serversChanged, this, [this](const QJsonArray& servers) {
        if (m_paletteMode == PaletteMode::LspInstall && m_palette && m_palette->isOpen())
            m_palette->setItems(buildLspInstallItems(servers));
    });
    connect(&m_ctx.lsp, &Lsp::diagnosticsChanged, this,
            [this](const QString& path, Document*, const QJsonArray& diagnostics) {
                if (m_problemsPanel || !diagnostics.isEmpty())
                    ensureProblemsPanel()->setDiagnostics(path, diagnostics);
            });
    connect(&m_ctx.lsp, &Lsp::completionReady, this, &MainWindow::onLspCompletionReady);
    connect(&m_ctx.lsp, &Lsp::hoverReady, this, &MainWindow::onLspHoverReady);
    connect(&m_ctx.lsp, &Lsp::definitionReady, this, &MainWindow::onLspDefinitionReady);

    connect(m_statusBar, &StatusBar::lspStatusClicked, this, [this] {
        // 若正在安装或最近失败的提示被手动关闭，点击状态栏可重新唤出；否则打开安装清单
        if (!m_lastLspStatusLanguage.isEmpty() && m_lastInstallProgress.contains(m_lastLspStatusLanguage)) {
            const QJsonObject p = m_lastInstallProgress.value(m_lastLspStatusLanguage);
            const QString phase = p.value(QStringLiteral("phase")).toString();
            const QStringList langs = sharedLspLanguages(m_lastLspStatusLanguage, p);
            if (phase == QStringLiteral("failed")) {
                const QString err =
                    p.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
                ensureLspToast()->showFailed(m_lastLspStatusLanguage, p.value(QStringLiteral("name")).toString(),
                                             err.isEmpty() ? p.value(QStringLiteral("message")).toString() : err,
                                             langs);
                return;
            }
            if (phase != QStringLiteral("completed")) {
                for (const QString& l : langs)
                    m_toastHiddenByUser.remove(l);
                const QJsonValue totalVal = p.value(QStringLiteral("totalBytes"));
                const qint64 total = (totalVal.isNull() || totalVal.isUndefined()) ? -1 : totalVal.toInteger(-1);
                ensureLspToast()->showInstalling(
                    m_lastLspStatusLanguage, p.value(QStringLiteral("name")).toString(), phase,
                    quint64(std::max<qint64>(0, p.value(QStringLiteral("downloadedBytes")).toInteger())), total,
                    p.value(QStringLiteral("message")).toString(), langs);
                return;
            }
        }
        openLspInstallPalette();
    });

    connect(m_statusBar, &StatusBar::problemsClicked, this, &MainWindow::showProblems);
    connect(m_statusBar, &StatusBar::taskStatusClicked, this, [this] {
        if (!m_activeTaskId.isEmpty() && findTaskTab(m_activeTaskId)) {
            activateTaskTab(m_activeTaskId, true);
            return;
        }
        for (const TaskTab& tab : m_taskTabs) {
            if (isTaskActiveState(tab.state)) {
                activateTaskTab(tab.taskId, true);
                return;
            }
        }
        if (!m_taskTabs.isEmpty())
            activateTaskTab(m_taskTabs.last().taskId, true);
        else
            openTaskPalette();
    });

    // 任务门面信号接线（4.18 R1；Tasks::message 已在 main.cpp 接到 showMessage，此处只处理需重新打开列表的提示）
    connect(&m_ctx.tasks, &Tasks::listChanged, this, &MainWindow::onTasksListChanged);
    connect(&m_ctx.tasks, &Tasks::stateChanged, this, &MainWindow::onTaskStateChanged);
    connect(&m_ctx.tasks, &Tasks::buildSelectionRequested, this, &MainWindow::onTaskBuildSelectionRequested);
    connect(&m_ctx.tasks, &Tasks::message, this, &MainWindow::onTaskMessage);

    // 标题栏与工作区、文件树、搜索面板连线
    connect(m_titleBar, &TitleBar::openFolderRequested, this,
            [this] { m_ctx.commands.run(QStringLiteral("file.openFolder")); });
    connect(m_titleBar, &TitleBar::commandPaletteRequested, this, &MainWindow::openCommandPalette);
    connect(m_titleBar, &TitleBar::sidebarToggleRequested, this, &MainWindow::toggleSidebar);
    connect(m_titleBar, &TitleBar::terminalToggleRequested, this, [this] { toggleTerminal(); });
    connect(m_titleBar->themeMenu(), &ThemeMenu::message, this, &MainWindow::showMessage);

    connect(&m_ctx.workspace, &Workspace::rootChanged, this, &MainWindow::onWorkspaceRootChanged);
    connect(&m_ctx.workspace, &Workspace::recentChanged, this, [this] {
        m_welcomePage->refreshRecent();
        if (m_paletteMode == PaletteMode::RecentProjects && m_palette && m_palette->isOpen())
            m_palette->setItems(buildRecentProjectItems());
    });
    connect(&m_ctx.session, &Session::changed, this, &MainWindow::onSessionChanged);
    connect(&m_ctx.session, &Session::committed, this, &MainWindow::onSessionCommitted);
    connect(&m_ctx.settings, &Settings::changed, this, [this] {
        if (m_emptyEditor)
            m_emptyEditor->applySettings(m_ctx.settings);
        if (m_completionPopup)
            m_completionPopup->applySettings(m_ctx.settings);
        if (m_hoverPopup)
            m_hoverPopup->applySettings(m_ctx.settings);
        m_sidebar->fileTree()->refreshFilter();
        m_welcomePage->refreshShortcuts();
        syncTaskUiState();
        // 用户修改 settings.json 后允许对新配置重新给出一次缺失提示（仍受 state.json 不再提示约束）
        m_promptedMissingLanguages.clear();
        m_pendingMissingPrompts.clear();
        const QJsonArray searchEx = m_ctx.settings.value(QStringLiteral("search.exclude")).toArray();
        const QJsonArray filesEx = m_ctx.settings.value(QStringLiteral("files.exclude")).toArray();
        const bool excludesChanged = (searchEx != m_lastSearchExclude || filesEx != m_lastFilesExclude);
        m_lastSearchExclude = searchEx;
        m_lastFilesExclude = filesEx;
        if (m_paletteMode == PaletteMode::Normal && m_palette && m_palette->isOpen()) {
            if (excludesChanged)
                m_palette->reopenSession(m_ctx.workspace.root(), buildCommandPaletteItems());
            else
                m_palette->setItems(buildCommandPaletteItems());
        }
    });
    connect(m_sidebar->fileTree(), &FileTreePanel::openFolderRequested, this,
            [this] { m_ctx.commands.run(QStringLiteral("file.openFolder")); });
    connect(m_sidebar->fileTree(), &FileTreePanel::fileActivated, this,
            [this](const QString& path) { m_ctx.documents.open(path); });
    // 4.14 唯一监听门面接入文件树；Documents / Git 合并后可复用同一 fileEvents() 实例
    m_fileEvents = new FileEvents(m_ctx.bridge, m_ctx.workspace, m_ctx.settings, m_ctx.documents, m_ctx.git, this);
    connect(m_fileEvents, &FileEvents::changed, m_sidebar->fileTree(), &FileTreePanel::onFileChanges);
    connect(m_sidebar, &Sidebar::pageChanged, this, [this](Sidebar::Page page) {
        if (page == Sidebar::Page::Git)
            m_ctx.git.refresh();
    });
    connect(m_sidebar, &Sidebar::gitPanelCreated, this, &MainWindow::wireGitPanel);
    connect(m_sidebar, &Sidebar::searchPanelCreated, this, &MainWindow::wireSearchPanel);
    connect(&m_ctx.git, &Git::statusChanged, this, &MainWindow::onGitStatusChanged);
    connect(&m_ctx.git, &Git::statusPreview, this, &MainWindow::onGitStatusChanged);
    connect(m_statusBar, &StatusBar::gitClicked, this, &MainWindow::showGit);

    connect(&m_ctx.bridge, &CoreBridge::fileList, this, [this](quint64 gen, const QStringList& paths, bool done) {
        const QString root = m_ctx.workspace.root();
        // 终端 Java 文件名链接跳转：沿用 legacy listFiles 收集同名文件，多候选交命令面板显式文件选择模式
        if (m_pendingJump.gen == 0 || gen != m_pendingJump.gen)
            return;
        for (const QString& rel : paths) {
            if (QFileInfo(rel).fileName().compare(m_pendingJump.fileName, Qt::CaseInsensitive) == 0)
                m_pendingJump.matches.append(rel);
        }
        if (!done)
            return;
        const PendingFileJump jump = std::exchange(m_pendingJump, {});
        if (jump.matches.isEmpty()) {
            showMessage(QStringLiteral("未找到文件：%1").arg(jump.fileName));
        } else if (jump.matches.size() == 1) {
            openFileAtPos(root + QLatin1Char('/') + jump.matches.first(), jump.line, jump.column, jump.columnUnit);
        } else {
            QList<PaletteItem> items;
            items.reserve(jump.matches.size());
            for (const QString& rel : jump.matches) {
                const QString fullPath = root + QLatin1Char('/') + rel;
                items.append({QStringLiteral("jump:") + rel, QStringLiteral("file"), QStringLiteral("文件"), rel,
                              fullPath, QStringLiteral(":%1").arg(jump.line), m_fileIcons->iconForPath(rel),
                              [this, fullPath, line = jump.line, col = jump.column, unit = jump.columnUnit] {
                                  openFileAtPos(fullPath, line, col, unit);
                              }});
            }
            m_paletteMode = PaletteMode::Picker;
            ensureCommandPalette()->open(std::move(items));
        }
    });

    // 文档生命周期、标签栏（U6）、外部修改提示条（U11）与大文件确认
    connect(&m_ctx.documents, &Documents::opened, this, &MainWindow::onDocumentOpened);
    connect(&m_ctx.documents, &Documents::closed, this, &MainWindow::onDocumentClosed);
    connect(&m_ctx.documents, &Documents::currentChanged, this, &MainWindow::onCurrentDocumentChanged);
    connect(&m_ctx.documents, &Documents::largeFile, this, [this](const QString& path, qint64 bytes) {
        if (dialogs::confirmLargeFile(this, path, bytes))
            m_ctx.documents.open(path, Documents::Mode::ForceReadOnly);
    });
    connect(&m_ctx.documents, &Documents::message, this, &MainWindow::showMessage);

    connect(m_tabBar, &TabBar::currentChanged, this, [this](int index) {
        if (Document* doc = documentById(m_tabBar->itemAt(index).id))
            m_ctx.documents.setCurrent(doc);
    });
    connect(m_tabBar, &TabBar::closeRequested, this,
            [this](int index) { closeDocument(documentById(m_tabBar->itemAt(index).id)); });
    connect(m_tabBar, &TabBar::moved, &m_ctx.documents, &Documents::move);

    connect(m_notificationBar, &NotificationBar::reloadRequested, this, [this] {
        if (Document* doc = m_notifiedDoc) {
            m_externalChangedDocs.remove(doc->id());
            m_notifiedDoc.clear();
            m_ctx.documents.reload(doc);
        }
    });
    connect(m_notificationBar, &NotificationBar::keepMineRequested, this, [this] {
        if (Document* doc = m_notifiedDoc) {
            m_externalChangedDocs.remove(doc->id());
            m_notifiedDoc.clear();
            m_ctx.documents.keepMine(doc);
        }
    });

    // 状态栏换行符切换（U8）
    connect(m_statusBar, &StatusBar::eolChangeRequested, this, [this](const QString& eol) {
        m_ctx.commands.run(eol == QStringLiteral("CRLF") ? QStringLiteral("editor.eolToCrlf")
                                                         : QStringLiteral("editor.eolToLf"));
    });

    // 拖动分隔条时记住最新宽度 / 高度
    connect(m_hSplitter, &QSplitter::splitterMoved, this, [this] {
        if (!m_sidebar->isHidden() && m_sidebar->width() > 0)
            m_sidebarWidth = m_sidebar->width();
    });
    connect(m_vSplitter, &QSplitter::splitterMoved, this, [this] {
        if (!m_drawer->isHidden() && m_drawer->height() > 0)
            m_drawerHeight = m_drawer->height();
    });

    connect(&m_ctx.themes, &ThemeManager::themeChanged, this, &MainWindow::applyTheme);
    connect(&m_ctx.bridge, &CoreBridge::coreError, this, [this](const QString& source, const QString& message) {
        showMessage(QStringLiteral("%1：%2").arg(source, message));
    });

    updateDrawerTitleIcon(initialTheme);
    onWorkspaceRootChanged(m_ctx.workspace.root());
    updateWindowTitle(initialRoot);
    onGitStatusChanged(0, m_ctx.git.status());
    restoreLayout(m_ctx.session);
    m_layoutReady = true;
    if (!m_ctx.themes.loadErrors().isEmpty())
        showMessage(m_ctx.themes.loadErrors().join(QStringLiteral("；")));
}

MainWindow::~MainWindow() = default;

EditorView* MainWindow::editor() const
{
    return m_editor ? m_editor : const_cast<MainWindow*>(this)->ensureEmptyEditor();
}

CommandPalette* MainWindow::commandPalette() const
{
    return const_cast<MainWindow*>(this)->ensureCommandPalette();
}

FindBar* MainWindow::findBar() const
{
    return const_cast<MainWindow*>(this)->ensureFindBar();
}

ProblemsPanel* MainWindow::problemsPanel() const
{
    return const_cast<MainWindow*>(this)->ensureProblemsPanel();
}

CompletionPopup* MainWindow::completionPopup() const
{
    return const_cast<MainWindow*>(this)->ensureCompletionPopup();
}

HoverPopup* MainWindow::hoverPopup() const
{
    return const_cast<MainWindow*>(this)->ensureHoverPopup();
}

LspInstallToast* MainWindow::lspInstallToast() const
{
    return const_cast<MainWindow*>(this)->ensureLspToast();
}

SettingsOverlay* MainWindow::settingsOverlay() const
{
    return const_cast<MainWindow*>(this)->ensureSettingsOverlay();
}

EditorView* MainWindow::ensureEmptyEditor()
{
    if (!m_emptyEditor) {
        m_emptyEditor = new EditorView(m_ctx.themes.current(), m_editorStack);
        m_emptyEditor->applySettings(m_ctx.settings);
        m_editorStack->addWidget(m_emptyEditor);
        connect(m_emptyEditor, &EditorView::message, this, &MainWindow::showMessage);
        if (!m_editor)
            m_editor = m_emptyEditor;
    }
    return m_emptyEditor;
}

CommandPalette* MainWindow::ensureCommandPalette()
{
    if (!m_palette) {
        // 主窗口内浮层命令面板（U9 / 4.13.5，Ctrl+K）；设为 hit-test 可见，隐藏时 QWindowKit 自动忽略。
        m_palette = new CommandPalette(m_ctx.bridge, m_ctx.themes.current(), this, m_titleBar->commandTrigger());
        m_windowAgent->setHitTestVisible(m_palette);
        connect(m_palette, &CommandPalette::closed, this, [this] {
            m_paletteMode = PaletteMode::None;
            // 面板关闭时若之前焦点已失效，将焦点归还编辑区或欢迎页。
            if (isActiveWindow() && !focusWidget()) {
                if (m_ctx.documents.current() && m_editor)
                    m_editor->setFocus();
                else
                    m_welcomePage->setFocus();
            }
        });
        connect(m_palette, &CommandPalette::fileActivated, this,
                [this](const QString& absPath) { m_ctx.documents.open(absPath); });
        connect(m_palette, &CommandPalette::message, this, &MainWindow::showMessage);
    }
    return m_palette;
}

FindBar* MainWindow::ensureFindBar()
{
    if (!m_findBar) {
        // FindBar 浮在编辑区右上角（U10）
        m_findBar = new FindBar(m_ctx.themes.current(), m_editorHost);
        connect(m_findBar, &FindBar::queryChanged, this, &MainWindow::updateFindHighlights);
        connect(m_findBar, &FindBar::findNextRequested, this, [this](bool backward) {
            if (!m_editor)
                return;
            const QString q = m_findBar->query();
            if (q.isEmpty())
                return;
            const FindOptions opts = findOptions();
            const int total = m_editor->highlightAll(q, opts);
            const int cur = total > 0 ? m_editor->findNext(q, opts, backward) : 0;
            m_findBar->setMatchStatus(cur, total);
        });
        connect(m_findBar, &FindBar::replaceRequested, this, [this](const QString& replacement) {
            if (!m_editor)
                return;
            const QString q = m_findBar->query();
            if (q.isEmpty())
                return;
            const FindOptions opts = findOptions();
            m_editor->replaceCurrent(q, replacement, opts);
            const int total = m_editor->highlightAll(q, opts);
            const int cur = total > 0 ? m_editor->findNext(q, opts, false) : 0;
            m_findBar->setMatchStatus(cur, total);
        });
        connect(m_findBar, &FindBar::replaceAllRequested, this, [this](const QString& replacement) {
            if (!m_editor)
                return;
            const QString q = m_findBar->query();
            if (q.isEmpty())
                return;
            const int count = m_editor->replaceAll(q, replacement, findOptions());
            m_findBar->setMatchStatus(0, 0);
            showMessage(QStringLiteral("已替换 %1 处").arg(count));
        });
        connect(m_findBar, &FindBar::closed, this, [this] {
            if (m_editor)
                m_editor->clearHighlights();
            if (m_ctx.documents.current() && m_editor)
                m_editor->setFocus();
            else
                m_welcomePage->setFocus();
        });
    }
    return m_findBar;
}

LspInstallToast* MainWindow::ensureLspToast()
{
    if (!m_lspToast) {
        // LspInstallToast 浮在编辑区右下角（4.17）
        m_lspToast = new LspInstallToast(m_ctx.themes.current(), m_editorHost);
        connect(m_lspToast, &LspInstallToast::installRequested, this, &MainWindow::startLspInstall);
        connect(m_lspToast, &LspInstallToast::retryRequested, this, &MainWindow::startLspInstall);
        connect(m_lspToast, &LspInstallToast::specifyPathRequested, this, &MainWindow::specifyLspPath);
        connect(m_lspToast, &LspInstallToast::dismissForeverRequested, this, &MainWindow::dismissInstallPromptForever);
        connect(m_lspToast, &LspInstallToast::viewLogRequested, this, [this](const QString&) { openLspLog(); });
        connect(m_lspToast, &LspInstallToast::closedByUser, this, [this](const QString& lang) {
            const QStringList langs = sharedLspLanguages(lang);
            for (const QString& l : langs) {
                if (m_installingLanguages.contains(l))
                    m_toastHiddenByUser.insert(l);
            }
            showNextPendingMissingPrompt();
        });
    }
    return m_lspToast;
}

ProblemsPanel* MainWindow::ensureProblemsPanel()
{
    if (!m_problemsPanel) {
        m_problemsPanel = new ProblemsPanel(m_ctx.themes.current(), *m_fileIcons, m_drawerStack);
        m_problemsPanel->setWorkspaceRoot(m_ctx.workspace.root());
        m_drawerStack->addWidget(m_problemsPanel);
        connect(m_problemsPanel, &ProblemsPanel::countsChanged, this, [this](int errors, int warnings) {
            m_statusBar->setDiagnosticCounts(errors, warnings);
            const int total = m_problemsPanel->totalCount();
            m_problemsTabBtn->setText(QStringLiteral("诊断 %1").arg(total));
        });
        connect(m_problemsPanel, &ProblemsPanel::diagnosticActivated, this, &MainWindow::openFileAtLspRange);
    }
    return m_problemsPanel;
}

CompletionPopup* MainWindow::ensureCompletionPopup()
{
    if (!m_completionPopup) {
        m_completionPopup = new CompletionPopup(m_ctx.themes.current(), this);
        m_completionPopup->applySettings(m_ctx.settings);
        connect(m_completionPopup, &CompletionPopup::accepted, this, &MainWindow::applyCompletionItem);
        connect(m_completionPopup, &CompletionPopup::cancelled, &m_ctx.lsp, &Lsp::cancel);
    }
    return m_completionPopup;
}

HoverPopup* MainWindow::ensureHoverPopup()
{
    if (!m_hoverPopup) {
        m_hoverPopup = new HoverPopup(m_ctx.themes.current(), this);
        m_hoverPopup->applySettings(m_ctx.settings);
        connect(m_hoverPopup, &HoverPopup::cancelled, &m_ctx.lsp, &Lsp::cancel);
    }
    return m_hoverPopup;
}

SettingsOverlay* MainWindow::ensureSettingsOverlay()
{
    if (!m_settingsOverlay) {
        m_settingsOverlay =
            new SettingsOverlay(m_ctx.settings, m_ctx.documents, m_ctx.themes, m_ctx.themes.current(), this);
        m_windowAgent->setHitTestVisible(m_settingsOverlay);
        connect(m_settingsOverlay, &SettingsOverlay::openJsonRequested, this,
                [this] { m_ctx.commands.run(QStringLiteral("settings.openJson")); });
        connect(m_settingsOverlay, &SettingsOverlay::closed, this, [this] {
            if (isActiveWindow() && !focusWidget()) {
                if (m_ctx.documents.current() && m_editor)
                    m_editor->setFocus();
                else
                    m_welcomePage->setFocus();
            }
        });
    }
    return m_settingsOverlay;
}

void MainWindow::wireGitPanel(GitPanel* gitPanel)
{
    // Git 面板命令接线（仅消费 AppContext::git，不直连 CoreBridge Git 原始事件）
    connect(gitPanel, &GitPanel::refreshRequested, this, [this] { m_ctx.commands.run(QStringLiteral("git.refresh")); });
    connect(gitPanel, &GitPanel::stageRequested, this, [this] { m_ctx.commands.run(QStringLiteral("git.stage")); });
    connect(gitPanel, &GitPanel::unstageRequested, this, [this] { m_ctx.commands.run(QStringLiteral("git.unstage")); });
    connect(gitPanel, &GitPanel::commitRequested, this, [this] { m_ctx.commands.run(QStringLiteral("git.commit")); });
    connect(gitPanel, &GitPanel::fileActivated, this, [this](const QString& path) { m_ctx.documents.open(path); });
}

void MainWindow::wireSearchPanel(SearchPanel* search)
{
    if (m_ctx.workspace.root().isEmpty())
        search->clearResults(QStringLiteral("请先打开文件夹以搜索项目"));
    connect(search, &SearchPanel::searchRequested, this, [this, search](const QString& query, const QJsonObject& opts) {
        const QString root = m_ctx.workspace.root();
        if (root.isEmpty()) {
            search->clearResults(QStringLiteral("请先打开文件夹以搜索项目"));
            return;
        }
        const quint64 gen = m_ctx.bridge.startSearch(root, query, opts);
        search->setActiveGeneration(gen);
    });
    connect(&m_ctx.bridge, &CoreBridge::searchHits, search, &SearchPanel::appendHits);
    connect(&m_ctx.bridge, &CoreBridge::searchDone, search, &SearchPanel::finishSearch);
    connect(search, &SearchPanel::hitActivated, this,
            [this](const QString& relPath, int line, int byteCol, int byteLen) {
                m_ctx.documents.openAt(relPath, line, byteCol, byteLen);
            });
}

void MainWindow::setupCommands()
{
    auto& cmds = m_ctx.commands;
    cmds.add({QStringLiteral("palette.show"), QStringLiteral("命令面板"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::Key_K), [this] { openCommandPalette(); }});
    cmds.add({QStringLiteral("settings.open"), QStringLiteral("打开设置"), QStringLiteral("设置"),
              QKeySequence(Qt::CTRL | Qt::Key_Comma), [this] { openSettings(); }});
    cmds.add({QStringLiteral("view.toggleSidebar"), QStringLiteral("收起 / 展开侧边栏"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::Key_B), [this] { toggleSidebar(); }});
    cmds.add({QStringLiteral("view.toggleTerminal"), QStringLiteral("显示 / 隐藏终端"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::Key_T), [this] { toggleTerminal(); }});
    cmds.add({QStringLiteral("view.showExplorer"), QStringLiteral("切换到文件树"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_E), [this] { showExplorer(); }});
    cmds.add({QStringLiteral("view.showSearch"), QStringLiteral("切换到项目搜索"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F), [this] { showSearch(); }});
    cmds.add({QStringLiteral("view.showGit"), QStringLiteral("切换到 Git"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_G), [this] { showGit(); }});
    cmds.add({QStringLiteral("git.refresh"), QStringLiteral("刷新 Git 状态"), QStringLiteral("Git"), {}, [this] {
                  m_ctx.git.refresh();
              }});
    cmds.add({QStringLiteral("git.stage"), QStringLiteral("暂存选中文件"), QStringLiteral("Git"), {}, [this] {
                  if (GitPanel* gp = m_sidebar->gitPanelIfCreated())
                      m_ctx.git.stage(gp->selectedWorkingPaths(), true);
              }});
    cmds.add({QStringLiteral("git.unstage"), QStringLiteral("取消暂存选中文件"), QStringLiteral("Git"), {}, [this] {
                  if (GitPanel* gp = m_sidebar->gitPanelIfCreated())
                      m_ctx.git.stage(gp->selectedStagedPaths(), false);
              }});
    cmds.add({QStringLiteral("git.commit"), QStringLiteral("提交已暂存更改"), QStringLiteral("Git"), {}, [this] {
                  if (GitPanel* gp = m_sidebar->gitPanelIfCreated())
                      m_ctx.git.commit(gp->commitMessage());
              }});
    // 仅调用当前活动终端视图（交互终端或任务终端），不为此新建 shell；不注册窗口级 Ctrl+C/V
    // 快捷键避免抢走编辑区/提交框复制粘贴
    cmds.add({QStringLiteral("terminal.copy"), QStringLiteral("复制终端选区"), QStringLiteral("终端"), {}, [this] {
                  if (TerminalView* view = activeTerminalView())
                      view->copySelection();
              }});
    cmds.add({QStringLiteral("terminal.paste"), QStringLiteral("粘贴到终端"), QStringLiteral("终端"), {}, [this] {
                  if (TerminalView* view = activeTerminalView())
                      view->pasteClipboard();
              }});
    // 任务命令（4.18 R1：键位与行为按第 8 小节确认契约注册，支持 keybindings 覆盖）
    cmds.add({QStringLiteral("tasks.show"), QStringLiteral("运行任务…"), QStringLiteral("任务"),
              QKeySequence(Qt::Key_F5), [this] { openTaskPalette(); }});
    cmds.add({QStringLiteral("workspace.openRecent"), QStringLiteral("打开最近项目…"), QStringLiteral("文件"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O), [this] { openRecentProjectsPalette(); }});
    cmds.add({QStringLiteral("window.new"), QStringLiteral("新建窗口"), QStringLiteral("窗口"), {}, [this] {
                  openInNewWindow({});
              }});
    cmds.add({QStringLiteral("workspace.openInNewWindow"),
              QStringLiteral("在新窗口打开项目…"),
              QStringLiteral("文件"),
              {},
              [this] {
                  const QString path = QFileDialog::getExistingDirectory(this, QStringLiteral("在新窗口打开项目"),
                                                                         m_ctx.workspace.root());
                  if (!path.isEmpty())
                      openInNewWindow(path);
              }});
    cmds.add({QStringLiteral("tasks.runLast"), QStringLiteral("运行上次任务"), QStringLiteral("任务"),
              QKeySequence(Qt::CTRL | Qt::Key_F5), [this] { runLastTask(); }});
    cmds.add({QStringLiteral("tasks.build"), QStringLiteral("运行构建任务"), QStringLiteral("任务"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_B), [this] { runBuildTask(); }});
    cmds.add({QStringLiteral("tasks.stop"), QStringLiteral("停止当前任务"), QStringLiteral("任务"),
              QKeySequence(Qt::SHIFT | Qt::Key_F5), [this] { stopActiveTask(); }});
    if (QAction* stopAct = cmds.findChild<QAction*>(QStringLiteral("tasks.stop")))
        stopAct->setEnabled(false);
    cmds.add({QStringLiteral("editor.find"), QStringLiteral("文件内查找"), QStringLiteral("编辑"),
              QKeySequence(Qt::CTRL | Qt::Key_F), [this] {
                  if (m_ctx.documents.current())
                      ensureFindBar()->openFind();
              }});
    cmds.add({QStringLiteral("editor.replace"), QStringLiteral("文件内替换"), QStringLiteral("编辑"),
              QKeySequence(Qt::CTRL | Qt::Key_H), [this] {
                  if (m_ctx.documents.current())
                      ensureFindBar()->openReplace();
              }});
    cmds.add({QStringLiteral("editor.complete"), QStringLiteral("触发代码补全"), QStringLiteral("编辑"),
              QKeySequence(Qt::CTRL | Qt::Key_Space), [this] {
                  Document* doc = m_ctx.documents.current();
                  if (!doc || m_imeComposing)
                      return;
                  if (m_hoverPopup)
                      m_hoverPopup->hidePopup(true);
                  m_pendingCompletionReq = m_ctx.lsp.completion(doc, int(doc->view()->sci(SCI_GETCURRENTPOS)));
              }});
    cmds.add({QStringLiteral("editor.goToDefinition"), QStringLiteral("跳转到定义"), QStringLiteral("编辑"),
              QKeySequence(Qt::Key_F12), [this] {
                  Document* doc = m_ctx.documents.current();
                  if (!doc)
                      return;
                  m_ctx.lsp.definition(doc, int(doc->view()->sci(SCI_GETCURRENTPOS)));
              }});
    cmds.add({QStringLiteral("editor.format"), QStringLiteral("格式化文档"), QStringLiteral("编辑"),
              QKeySequence(Qt::SHIFT | Qt::ALT | Qt::Key_F), [this] {
                  Document* doc = m_ctx.documents.current();
                  if (!doc)
                      return;
                  m_ctx.lsp.format(doc);
              }});
    cmds.add({QStringLiteral("lsp.restart"), QStringLiteral("重启语言服务"), QStringLiteral("语言服务"), {}, [this] {
                  Document* doc = m_ctx.documents.current();
                  if (!doc)
                      return;
                  dismissLspPopups(true);
                  m_ctx.lsp.restart(doc);
              }});
    cmds.add(
        {QStringLiteral("lsp.install"), QStringLiteral("LSP: 安装语言服务…"), QStringLiteral("语言服务"), {}, [this] {
             openLspInstallPalette();
         }});
    cmds.add({QStringLiteral("file.close"), QStringLiteral("关闭标签"), QStringLiteral("文件"),
              QKeySequence(Qt::CTRL | Qt::Key_W), [this] { closeDocument(m_ctx.documents.current()); }});
    cmds.add({QStringLiteral("tab.next"), QStringLiteral("下一个标签"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::Key_Tab), [this] { switchDocument(1); }});
    cmds.add({QStringLiteral("tab.prev"), QStringLiteral("上一个标签"), QStringLiteral("视图"),
              QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Tab), [this] { switchDocument(-1); }});
    cmds.add({QStringLiteral("theme.cycle"), QStringLiteral("轮换主题"), QStringLiteral("主题"),
              QKeySequence(Qt::ALT | Qt::Key_T), [this] { m_ctx.themes.cycle(); }});
    cmds.add(
        {QStringLiteral("theme.toggleMode"), QStringLiteral("切换亮色 / 深色"), QStringLiteral("主题"), {}, [this] {
             m_ctx.themes.toggleLightDark();
         }});
}

void MainWindow::onWorkspaceRootChanged(const QString& root)
{
    if (m_layoutReady && m_layoutRoot.compare(root, Qt::CaseInsensitive) != 0) {
        saveLayoutForRoot(m_ctx.session, m_layoutRoot);
        m_layoutRoot = root;
    }
    m_pendingJump = {};
    // 切换工作区会建立新 LSP 会话：清空本会话主动安装状态、旧安装结果缓存与待弹出缺失提示队列。
    m_userInitiatedInstalls.clear();
    m_lastInstallProgress.clear();
    m_toastHiddenByUser.clear();
    m_pendingMissingPrompts.clear();
    if (m_lspToast && m_lspToast->isVisible())
        m_lspToast->dismiss();
    // 切换工作区后清空旧会话任务标签与状态（Rust 侧 Tasks::open 已停止旧任务树）
    m_openTaskPaletteOnFallback = false;
    m_cachedTasks = {};
    clearAllTaskTabs();
    if ((m_paletteMode == PaletteMode::Tasks || m_paletteMode == PaletteMode::BuildTasks ||
         m_paletteMode == PaletteMode::RecentProjects) &&
        m_palette && m_palette->isOpen()) {
        m_palette->closePalette();
    }
    updateWindowTitle(root);
    m_welcomePage->refreshRecent();
    m_sidebar->fileTree()->setRootPath(root);
    if (SearchPanel* sp = m_sidebar->searchPanelIfCreated())
        sp->clearResults(root.isEmpty() ? QStringLiteral("请先打开文件夹以搜索项目") : QString());
    if (GitPanel* gp = m_sidebar->gitPanelIfCreated())
        gp->clearCommitMessage();
    if (m_problemsPanel)
        m_problemsPanel->setWorkspaceRoot(root);
    if (m_terminal)
        m_terminal->setWorkspaceRoot(root);
    if (Document* doc = m_ctx.documents.current()) {
        m_breadcrumb->setPath(doc->path(), root);
        m_sidebar->fileTree()->setCurrentFile(doc->path());
    } else {
        m_breadcrumb->setPath({}, root);
    }
    if (m_paletteMode == PaletteMode::Normal && m_palette && m_palette->isOpen())
        m_palette->reopenSession(root, buildCommandPaletteItems());
}

void MainWindow::onGitStatusChanged(quint64, const QJsonObject& status)
{
    m_statusBar->setGitStatus(status);
    m_sidebar->fileTree()->setGitStatus(status);
}

void MainWindow::openFileAtPos(const QString& path, int line, int column, TerminalColumnUnit columnUnit)
{
    Document* doc = m_ctx.documents.open(path);
    if (!doc)
        return;
    EditorView* view = doc->view();
    const int lineCount = int(view->sci(SCI_GETLINECOUNT));
    const int zeroLine = std::clamp(line - 1, 0, std::max(0, lineCount - 1));
    view->sci(SCI_ENSUREVISIBLEENFORCEPOLICY, zeroLine);
    const sptr_t lineStart = view->sci(SCI_POSITIONFROMLINE, zeroLine);
    const sptr_t lineEnd = view->sci(SCI_GETLINEENDPOSITION, zeroLine);
    sptr_t target = lineStart;
    if (columnUnit == TerminalColumnUnit::Utf8Byte) {
        // UTF-8 字节列（如 Go 工具链）：按本行字节长度夹紧
        target = lineStart + std::clamp<sptr_t>(column - 1, 0, lineEnd - lineStart);
    } else if (columnUnit == TerminalColumnUnit::JavacVisualUtf16) {
        // javac 的 Tab 固定展开到 8 列；非 BMP 字符占两个 UTF-16 单元。
        int visual = 0;
        while (target < lineEnd && visual < column - 1) {
            const sptr_t next = view->sci(SCI_POSITIONAFTER, target);
            const int nextVisual = view->sci(SCI_GETCHARAT, target) == '\t'
                                       ? (visual / 8 + 1) * 8
                                       : visual + int(view->sci(SCI_COUNTCODEUNITS, target, next));
            if (nextVisual > column - 1)
                break;
            visual = nextVisual;
            target = next;
        }
    } else {
        // Unicode 字符列：按字符数推进
        const sptr_t lineChars = view->sci(SCI_COUNTCHARACTERS, lineStart, lineEnd);
        const sptr_t offset = std::clamp<sptr_t>(column - 1, 0, lineChars);
        target = offset > 0 ? view->sci(SCI_POSITIONRELATIVE, lineStart, offset) : lineStart;
    }
    view->sci(SCI_GOTOPOS, target);
    view->sci(SCI_SCROLLCARET);
    view->setFocus();
}

void MainWindow::openFileAtLspRange(const QString& path, const QJsonObject& range)
{
    Document* doc = m_ctx.documents.open(path);
    if (!doc)
        return;
    EditorView* view = doc->view();
    const QJsonObject start = range.value(QStringLiteral("start")).toObject();
    // 复用功能门面提供的 UTF-16 -> 字节位置转换，界面不另写第二套坐标换算
    sptr_t target = view->lspBytePosition(start);
    if (target < 0) {
        const int lineCount = int(view->sci(SCI_GETLINECOUNT));
        const int line = std::clamp(start.value(QStringLiteral("line")).toInt(0), 0, std::max(0, lineCount - 1));
        target = view->sci(SCI_POSITIONFROMLINE, line);
    }
    const int targetLine = int(view->sci(SCI_LINEFROMPOSITION, target));
    view->sci(SCI_ENSUREVISIBLEENFORCEPOLICY, targetLine);
    view->sci(SCI_GOTOPOS, target);
    view->sci(SCI_SCROLLCARET);
    view->setFocus();
}

void MainWindow::onTerminalFileLink(const QString& path, int line, int column, bool fileNameOnly,
                                    TerminalColumnUnit columnUnit)
{
    if (!fileNameOnly) {
        openFileAtPos(path, line, column, columnUnit);
        return;
    }
    const QString root = m_ctx.workspace.root();
    if (root.isEmpty()) {
        showMessage(QStringLiteral("未找到文件：%1").arg(path));
        return;
    }
    if (m_palette && m_palette->isOpen())
        m_palette->closePalette();
    const quint64 gen = m_ctx.bridge.listFiles(root);
    m_pendingJump = {gen, path, line, column, columnUnit, {}};
}

void MainWindow::onDocumentOpened(Document* doc, int index)
{
    m_editorStack->addWidget(doc->view());
    m_tabBar->insertTab(index, makeTabItem(doc));

    EditorView* view = doc->view();
    // 监听编辑器按键、输入法预编辑及视口鼠标/滚轮，协调补全/悬停浮层而不抢占焦点
    view->installEventFilter(this);
    view->viewport()->installEventFilter(this);

    connect(view, &EditorView::lspHoverRequested, this, [this, doc](int bytePos) {
        m_lastHoverDoc = doc;
        m_lastHoverBytePos = bytePos;
    });
    connect(view, &ScintillaEditBase::dwellEnd, this, [this] {
        if (m_hoverPopup && m_hoverPopup->isVisible())
            m_hoverPopup->scheduleHide(QCursor::pos());
    });
    connect(view, &ScintillaEditBase::focusChanged, this, [this](bool focused) {
        if (!focused)
            dismissLspPopups(false);
    });
    connect(view->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { dismissLspPopups(false); });
    connect(view->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { dismissLspPopups(false); });

    connect(doc, &Document::textChanged, this, [this] {
        if (m_hoverPopup && m_hoverPopup->isVisible())
            m_hoverPopup->hidePopup(false);
    });
    // Scintilla 在 updateUi 时才已同步推进 SCI_GETCURRENTPOS，在此按文档版本差执行本地补全过滤与光标越界关闭
    connect(view, &ScintillaEditBase::updateUi, this, [this, doc] {
        if (doc == m_ctx.documents.current())
            syncCompletionOnDocumentChange(doc);
    });
    connect(doc, &Document::modifiedChanged, this, [this, doc](bool modified) {
        if (!modified && m_externalChangedDocs.remove(doc->id()) && doc == m_notifiedDoc)
            syncNotificationBar(doc);
        updateDocumentTab(doc);
    });
    connect(doc, &Document::stateChanged, this, [this, doc] {
        updateDocumentTab(doc);
        if (doc == m_ctx.documents.current()) {
            m_breadcrumb->setPath(doc->path(), m_ctx.workspace.root());
            syncStatusBar(doc);
            m_sidebar->fileTree()->setCurrentFile(doc->path());
        }
    });
    connect(doc, &Document::cursorMoved, this, [this, doc](int line, int column) {
        if (doc == m_ctx.documents.current())
            m_statusBar->setCursorPosition(line, column);
    });
    connect(doc, &Document::externalChange, this, [this, doc] {
        m_externalChangedDocs.insert(doc->id());
        if (doc == m_ctx.documents.current())
            syncNotificationBar(doc);
    });
}

void MainWindow::onDocumentClosed(Document* doc)
{
    if ((m_completionPopup && m_completionPopup->document() == doc) ||
        (m_hoverPopup && m_hoverPopup->document() == doc))
        dismissLspPopups(false);
    if (m_lastHoverDoc == doc) {
        m_lastHoverDoc.clear();
        m_lastHoverBytePos = -1;
    }
    m_externalChangedDocs.remove(doc->id());
    if (m_notifiedDoc == doc)
        syncNotificationBar(nullptr);
    m_editorStack->removeWidget(doc->view());
    const int idx = m_tabBar->indexOf(doc->id());
    if (idx >= 0)
        m_tabBar->removeTab(idx);
}

void MainWindow::onCurrentDocumentChanged(Document* doc)
{
    dismissLspPopups(false);
    m_imeComposing = false;
    if (m_editor)
        m_editor->clearHighlights();
    m_editor = doc ? doc->view() : m_emptyEditor;
    m_editorStack->setCurrentWidget(doc ? static_cast<QWidget*>(doc->view()) : static_cast<QWidget*>(m_welcomePage));
    m_tabBar->setVisible(doc != nullptr);
    m_breadcrumb->setVisible(doc != nullptr);
    m_tabBar->setCurrentIndex(doc ? m_tabBar->indexOf(doc->id()) : -1);

    if (doc) {
        m_breadcrumb->setPath(doc->path(), m_ctx.workspace.root());
        syncStatusBar(doc);
        m_sidebar->fileTree()->setCurrentFile(doc->path());
    } else {
        m_breadcrumb->setPath({}, m_ctx.workspace.root());
        m_statusBar->clearDocumentInfo();
    }
    syncNotificationBar(doc);
    if (m_findBar && m_findBar->isVisible()) {
        if (!doc)
            m_findBar->closeBar();
        else
            updateFindHighlights();
    }
    if (doc)
        m_editor->setFocus();
    else
        m_welcomePage->setFocus();
}

Document* MainWindow::documentById(quint64 id) const
{
    for (Document* doc : m_ctx.documents.all()) {
        if (doc->id() == id)
            return doc;
    }
    return nullptr;
}

void MainWindow::updateDocumentTab(Document* doc)
{
    const int idx = m_tabBar->indexOf(doc->id());
    if (idx >= 0)
        m_tabBar->updateTab(idx, makeTabItem(doc));
}

void MainWindow::syncStatusBar(Document* doc)
{
    m_statusBar->setDocumentInfo(doc->encoding(), doc->bom(), doc->eol(), doc->languageName(), doc->isReadOnly());
    EditorView* view = doc->view();
    const auto pos = view->sci(SCI_GETCURRENTPOS);
    const auto line = view->sci(SCI_LINEFROMPOSITION, pos);
    const auto start = view->sci(SCI_POSITIONFROMLINE, line);
    const int column = int(view->sci(SCI_COUNTCHARACTERS, start, pos)) + 1;
    m_statusBar->setCursorPosition(int(line) + 1, column);
}

void MainWindow::syncNotificationBar(Document* doc)
{
    if (doc && m_externalChangedDocs.contains(doc->id())) {
        m_notifiedDoc = doc;
        m_notificationBar->showExternalChange(QFileInfo(doc->path()).fileName());
    } else {
        m_notifiedDoc.clear();
        m_notificationBar->hide();
    }
}

void MainWindow::switchDocument(int delta)
{
    const QList<Document*> docs = m_ctx.documents.all();
    if (docs.size() <= 1)
        return;
    const int cur = std::max(0, int(docs.indexOf(m_ctx.documents.current())));
    m_ctx.documents.setCurrent(docs[(cur + delta + docs.size()) % docs.size()]);
}

void MainWindow::closeDocument(Document* doc)
{
    if (!doc)
        return;
    if (doc->isModified()) {
        const auto choice = dialogs::confirmCloseUnsaved(this, QFileInfo(doc->path()).fileName());
        if (choice == dialogs::UnsavedChoice::Cancel)
            return;
        if (choice == dialogs::UnsavedChoice::Save && !m_ctx.documents.save(doc))
            return;
    }
    m_ctx.documents.close(doc);
}

FindOptions MainWindow::findOptions() const
{
    if (!m_findBar)
        return {};
    return {m_findBar->caseSensitive(), m_findBar->wholeWord(), m_findBar->regex()};
}

void MainWindow::updateFindHighlights()
{
    if (!m_findBar || !m_editor)
        return;
    const QString q = m_findBar->query();
    if (q.isEmpty()) {
        m_editor->clearHighlights();
        m_findBar->setMatchStatus(0, 0);
        return;
    }
    const int total = m_editor->highlightAll(q, findOptions());
    m_findBar->setMatchStatus(0, total);
}

void MainWindow::saveLayoutForRoot(Session& session, const QString& root) const
{
    const int width = (!m_sidebar->isHidden() && m_sidebar->width() > 0) ? m_sidebar->width() : m_sidebarWidth;
    QString sidebarPage = QStringLiteral("explorer");
    if (m_sidebar->currentPage() == Sidebar::Page::Search)
        sidebarPage = QStringLiteral("search");
    else if (m_sidebar->currentPage() == Sidebar::Page::Git)
        sidebarPage = QStringLiteral("git");
    const int drawerH = (!m_drawer->isHidden() && m_drawer->height() > 0) ? m_drawer->height() : m_drawerHeight;
    const QJsonObject layoutObj{
        {QStringLiteral("geometry"), QString::fromLatin1(saveGeometry().toBase64())},
        {QStringLiteral("maximized"), isMaximized()},
        {QStringLiteral("sidebarWidth"), width},
        {QStringLiteral("sidebarVisible"), !m_sidebar->isHidden()},
        {QStringLiteral("sidebarPage"), sidebarPage},
        {QStringLiteral("drawerHeight"), drawerH},
    };
    session.setWorkspaceValue(QStringLiteral("windows.layout"), root, layoutObj);
}

void MainWindow::saveLayout(Session& session) const
{
    saveLayoutForRoot(session, m_layoutRoot);
}

void MainWindow::restoreLayout(const Session& session)
{
    const QJsonValue projectVal = session.workspaceValue(QStringLiteral("windows.layout"), m_layoutRoot);
    const bool useProject = projectVal.isObject() && !projectVal.toObject().isEmpty();
    const QJsonObject projectObj = useProject ? projectVal.toObject() : QJsonObject{};
    auto readField = [&](const QString& key, const QString& legacyKey) -> QJsonValue {
        return useProject ? projectObj.value(key) : session.value(legacyKey);
    };

    const QString geom = readField(QStringLiteral("geometry"), QStringLiteral("layout.geometry")).toString();
    if (!geom.isEmpty())
        restoreGeometry(QByteArray::fromBase64(geom.toLatin1()));
    if (readField(QStringLiteral("maximized"), QStringLiteral("layout.maximized")).toBool(false))
        setWindowState(windowState() | Qt::WindowMaximized);

    m_sidebarWidth = std::max(
        180,
        readField(QStringLiteral("sidebarWidth"), QStringLiteral("layout.sidebarWidth")).toInt(kDefaultSidebarWidth));
    m_drawerHeight = std::max(
        100,
        readField(QStringLiteral("drawerHeight"), QStringLiteral("layout.drawerHeight")).toInt(kDefaultDrawerHeight));

    const bool visible =
        readField(QStringLiteral("sidebarVisible"), QStringLiteral("layout.sidebarVisible")).toBool(true);
    m_sidebar->setVisible(visible);
    m_titleBar->setSidebarChecked(visible);
    if (visible) {
        const int rightW = std::max(400, m_hSplitter->width() - m_sidebarWidth);
        m_hSplitter->setSizes({m_sidebarWidth, rightW});
    }

    const QString page = readField(QStringLiteral("sidebarPage"), QStringLiteral("layout.sidebarPage")).toString();
    Sidebar::Page restoredPage = Sidebar::Page::Explorer;
    if (page == QStringLiteral("search"))
        restoredPage = Sidebar::Page::Search;
    else if (page == QStringLiteral("git"))
        restoredPage = Sidebar::Page::Git;
    m_sidebar->setCurrentPage(restoredPage);
}

void MainWindow::toggleSidebar()
{
    if (!m_sidebar->isHidden()) {
        if (m_sidebar->width() > 0)
            m_sidebarWidth = m_sidebar->width();
        m_sidebar->hide();
        m_titleBar->setSidebarChecked(false);
        return;
    }
    m_sidebar->show();
    m_titleBar->setSidebarChecked(true);
    const int total = std::max(m_hSplitter->width(), m_sidebarWidth + 400);
    m_hSplitter->setSizes({m_sidebarWidth, total - m_sidebarWidth});
}

bool MainWindow::isSidebarVisible() const
{
    return !m_sidebar->isHidden();
}

int MainWindow::sidebarWidth() const
{
    return !m_sidebar->isHidden() ? m_sidebar->width() : m_sidebarWidth;
}

void MainWindow::toggleTerminal(const QString& shellArgs)
{
    const bool drawerShowingTerminal = !m_drawer->isHidden() && m_drawerStack->currentWidget() == m_terminalHost;
    if (drawerShowingTerminal && shellArgs.isEmpty() &&
        (!m_activeTaskId.isEmpty() || (m_terminal && !m_terminal->isHidden()))) {
        closeDrawer();
        return;
    }
    if (shellArgs.isEmpty() && !m_activeTaskId.isEmpty() && findTaskTab(m_activeTaskId)) {
        activateTaskTab(m_activeTaskId, true);
        return;
    }
    activateShellTab(true, shellArgs);
}

void MainWindow::showTerminalDrawer()
{
    m_drawerStack->setCurrentWidget(m_terminalHost);
    m_terminalTabBtn->setChecked(true);
    m_problemsTabBtn->setChecked(false);
    if (m_drawer->isHidden()) {
        m_drawer->show();
        const int total = std::max(m_vSplitter->height(), m_drawerHeight + 240);
        m_vSplitter->setSizes({total - m_drawerHeight, m_drawerHeight});
    }
    m_titleBar->setTerminalChecked(true);
}

void MainWindow::activateShellTab(bool startIfNeeded, const QString& shellArgs)
{
    m_activeTaskId.clear();
    if (!m_terminal && startIfNeeded) {
        m_terminal = new TerminalView(m_ctx.bridge, m_ctx.themes.current(), m_terminalStack);
        m_terminal->setWorkspaceRoot(m_ctx.workspace.root());
        m_terminalStack->addWidget(m_terminal);
        connect(m_terminal, &TerminalView::message, this, &MainWindow::showMessage);
        // 排队投递避免在 TerminalView::mousePressEvent 发射期间同步切换焦点触发 focusOutEvent 清空 m_hover
        connect(m_terminal, &TerminalView::fileLinkActivated, this, &MainWindow::onTerminalFileLink,
                Qt::QueuedConnection);
    }
    showTerminalDrawer();
    if (m_terminal) {
        m_terminalStack->setCurrentWidget(m_terminal);
        m_terminal->show();
        if (startIfNeeded) {
            const QString root = m_ctx.workspace.root();
            const QString cwd = root.isEmpty() ? QDir::currentPath() : root;
            m_terminal->start(cwd, shellArgs);
        }
        m_terminal->setFocus();
    }
    updateTerminalTabSelection();
    syncTaskUiState();
}

void MainWindow::showProblems()
{
    // 展开底部诊断页签不创建 TerminalView，保持未开终端时不产生 shell 子进程
    ProblemsPanel* panel = ensureProblemsPanel();
    m_drawerStack->setCurrentWidget(panel);
    m_terminalTabBtn->setChecked(false);
    m_problemsTabBtn->setChecked(true);
    if (m_drawer->isHidden()) {
        m_drawer->show();
        const int total = std::max(m_vSplitter->height(), m_drawerHeight + 240);
        m_vSplitter->setSizes({total - m_drawerHeight, m_drawerHeight});
    }
    m_titleBar->setTerminalChecked(false);
    panel->treeView()->setFocus();
}

void MainWindow::closeDrawer()
{
    if (!m_drawer->isHidden() && m_drawer->height() > 0)
        m_drawerHeight = m_drawer->height();
    // 同时隐藏 TerminalView 本身，确保 isHidden() 反映真实的抽屉收起状态
    if (m_terminal)
        m_terminal->hide();
    m_drawer->hide();
    m_titleBar->setTerminalChecked(false);
    if (m_ctx.documents.current() && m_editor)
        m_editor->setFocus();
    else
        m_welcomePage->setFocus();
}

void MainWindow::showExplorer()
{
    if (m_sidebar->isHidden())
        toggleSidebar();
    m_sidebar->setCurrentPage(Sidebar::Page::Explorer);
}

void MainWindow::showSearch()
{
    if (m_sidebar->isHidden())
        toggleSidebar();
    m_sidebar->setCurrentPage(Sidebar::Page::Search);
    m_sidebar->searchPanel()->focusInput();
}

void MainWindow::showGit()
{
    if (m_sidebar->isHidden())
        toggleSidebar();
    const bool alreadyGit = m_sidebar->currentPage() == Sidebar::Page::Git;
    m_sidebar->setCurrentPage(Sidebar::Page::Git);
    if (alreadyGit)
        m_ctx.git.refresh();
    m_sidebar->gitPanel()->focusCommitInput();
}

QList<PaletteItem> MainWindow::buildCommandPaletteItems()
{
    QList<PaletteItem> items;
    for (const Command& c : m_ctx.commands.all()) {
        const QString id = c.id;
        items.append({QStringLiteral("cmd:") + id,
                      QStringLiteral("command"),
                      c.group,
                      c.title,
                      {},
                      c.key.toString(QKeySequence::NativeText),
                      {},
                      [this, id] { m_ctx.commands.run(id); }});
    }
    for (const Theme& t : m_ctx.themes.themes()) {
        const QString id = t.id;
        items.append({QStringLiteral("theme:") + id,
                      QStringLiteral("theme"),
                      QStringLiteral("主题"),
                      t.name,
                      {},
                      {},
                      icons::swatch(t),
                      [this, id] { m_ctx.themes.setCurrent(id); }});
    }
    return items;
}

void MainWindow::closeSettingsIfOpen()
{
    if (m_settingsOverlay && m_settingsOverlay->isOpen())
        m_settingsOverlay->closeOverlay();
}

void MainWindow::openCommandPalette()
{
    closeSettingsIfOpen();
    m_pendingJump = {};
    m_paletteMode = PaletteMode::Normal;
    ensureCommandPalette()->open(buildCommandPaletteItems(), m_ctx.workspace.root());
}

void MainWindow::openSettings()
{
    if (m_palette && m_palette->isOpen())
        m_palette->closePalette();
    ensureSettingsOverlay()->open();
}

void MainWindow::showMessage(const QString& text)
{
    m_statusBar->showMessage(text);
}

void MainWindow::activateFromExternalOpen()
{
    // 若主窗口已最小化，先按最小化前状态恢复；未最小化不改尺寸与布局。
    restoreIfMinimized(this);

    // 已有模态框（例如未保存确认框）时直接前置模态框且不抢焦点，外部打开请求由 SingleInstance 等其关闭后交付。
    if (QWidget* modal = QApplication::activeModalWidget()) {
        bringWindowToFront(modal->window());
        return;
    }

    bringWindowToFront(this);
    if (m_ctx.documents.current() && m_editor)
        m_editor->setFocus();
    else
        m_welcomePage->setFocus();
}

// 只读取补全词，不申请磁盘文档的整段连续字符指针。
static QString completionPrefix(EditorView* view, sptr_t start, sptr_t end)
{
    QByteArray bytes(qsizetype(end - start), Qt::Uninitialized);
    if (!bytes.isEmpty()) {
        Sci_TextRangeFull range{{Sci_Position(start), Sci_Position(end)}, bytes.data()};
        view->sci(SCI_GETTEXTRANGEFULL, 0, sptr_t(&range));
    }
    return QString::fromUtf8(bytes);
}

QPoint MainWindow::editorAnchorForBytePos(EditorView* view, int bytePos, int& lineHeight) const
{
    const int line = int(view->sci(SCI_LINEFROMPOSITION, bytePos));
    lineHeight = std::max(14, view->logicalLineHeight(line));
    return view->viewport()->mapToGlobal(view->popupAnchor(bytePos));
}

void MainWindow::onLspCompletionReady(quint64 req, Document* doc, int version, const QJsonObject& result)
{
    if (req == m_pendingCompletionReq)
        m_pendingCompletionReq = 0;
    if (!doc || doc != m_ctx.documents.current() || m_imeComposing || doc->textVersion() != version)
        return;

    // 补全与悬停互斥：展示补全浮层前收起悬停浮层
    if (m_hoverPopup)
        m_hoverPopup->hidePopup(false);

    EditorView* view = doc->view();
    const sptr_t cursor = view->sci(SCI_GETCURRENTPOS);
    const int line = int(view->sci(SCI_LINEFROMPOSITION, cursor));
    const sptr_t wordStart = view->sci(SCI_WORDSTARTPOSITION, cursor, true);
    const sptr_t startByte = (wordStart >= 0 && wordStart <= cursor) ? wordStart : cursor;

    QString prefix;
    if (cursor > startByte) {
        prefix = completionPrefix(view, startByte, cursor);
    }

    int lineHeight = 18;
    const QPoint anchor = editorAnchorForBytePos(view, int(startByte), lineHeight);
    m_lastCompletionFilterVersion = version;
    ensureCompletionPopup()->showCompletion(req, doc, version, line, int(startByte), result, anchor, lineHeight,
                                            prefix);
}

void MainWindow::onLspHoverReady(quint64 req, Document* doc, int version, const QJsonObject& result)
{
    if (req == m_pendingHoverReq)
        m_pendingHoverReq = 0;
    // 补全浮层打开期间或输入法预编辑期间不弹出悬停浮层
    if (!doc || doc != m_ctx.documents.current() || m_imeComposing ||
        (m_completionPopup && m_completionPopup->isVisible()) || doc->textVersion() != version) {
        return;
    }

    const QString md = result.value(QStringLiteral("md")).toString().trimmed();
    if (md.isEmpty()) {
        if (m_hoverPopup)
            m_hoverPopup->hidePopup(false);
        return;
    }

    EditorView* view = doc->view();
    int anchorByte = -1;
    const QJsonObject range = result.value(QStringLiteral("range")).toObject();
    if (!range.isEmpty())
        anchorByte = int(view->lspBytePosition(range.value(QStringLiteral("start")).toObject()));
    if (anchorByte < 0 && m_lastHoverDoc == doc && m_lastHoverBytePos >= 0)
        anchorByte = m_lastHoverBytePos;
    if (anchorByte < 0)
        anchorByte = int(view->sci(SCI_GETCURRENTPOS));

    int lineHeight = 18;
    const QPoint anchor = editorAnchorForBytePos(view, anchorByte, lineHeight);
    ensureHoverPopup()->showHover(req, doc, md, anchor, lineHeight);
}

void MainWindow::onLspDefinitionReady(quint64, Document* doc, int version, const QJsonArray& locations)
{
    if (!doc || doc != m_ctx.documents.current() || doc->textVersion() != version)
        return;
    if (locations.isEmpty()) {
        showMessage(QStringLiteral("未找到定义"));
        return;
    }

    auto pickRange = [](const QJsonObject& loc) {
        const QJsonObject sel = loc.value(QStringLiteral("selectionRange")).toObject();
        return sel.isEmpty() ? loc.value(QStringLiteral("range")).toObject() : sel;
    };

    if (locations.size() == 1) {
        const QJsonObject loc = locations.first().toObject();
        openFileAtLspRange(loc.value(QStringLiteral("path")).toString(), pickRange(loc));
        return;
    }

    // 多个定义目标时复用命令面板供用户选择，不擅自跳转到第一个（参照 2a Java 同名文件选择）
    const QString root = m_ctx.workspace.root();
    QList<PaletteItem> items;
    items.reserve(locations.size());
    for (int i = 0; i < locations.size(); ++i) {
        const QJsonObject loc = locations.at(i).toObject();
        const QString fullPath = QDir::cleanPath(loc.value(QStringLiteral("path")).toString());
        const QJsonObject range = pickRange(loc);
        const int line = range.value(QStringLiteral("start")).toObject().value(QStringLiteral("line")).toInt(0) + 1;
        QString display = fullPath;
        if (!root.isEmpty()) {
            const QString rel = QDir(root).relativeFilePath(fullPath);
            if (!rel.startsWith(QStringLiteral("..")))
                display = rel;
        }
        items.append({QStringLiteral("def:%1:%2:%3").arg(i).arg(fullPath).arg(line), QStringLiteral("file"),
                      QStringLiteral("定义"), display, fullPath, QStringLiteral(":%1").arg(line),
                      m_fileIcons->iconForPath(fullPath),
                      [this, fullPath, range] { openFileAtLspRange(fullPath, range); }});
    }
    dismissLspPopups(false);
    m_paletteMode = PaletteMode::Picker;
    ensureCommandPalette()->open(std::move(items));
}

void MainWindow::onLspStatusChanged(const QJsonObject& status)
{
    m_statusBar->setLspStatus(status);

    const QString state = status.value(QStringLiteral("state")).toString();
    const QString language = status.value(QStringLiteral("language")).toString();
    if (!language.isEmpty())
        m_lastLspStatusLanguage = language;

    if (state == QStringLiteral("ready")) {
        m_installingLanguages.remove(language);
        m_userInitiatedInstalls.remove(language);
        m_toastHiddenByUser.remove(language);
        m_lastInstallProgress.remove(language);
        removePendingMissingPrompt(language);
        if (m_lspToast && m_lspToast->isVisible() && m_lspToast->coversLanguage(language)) {
            m_lspToast->dismiss();
            showNextPendingMissingPrompt();
        }
        return;
    }

    if (state != QStringLiteral("missing") || language.isEmpty())
        return;
    const bool installable = status.value(QStringLiteral("installable")).toBool(false);
    const QString prereq = status.value(QStringLiteral("missingPrerequisite")).toString();
    const QString msg = status.value(QStringLiteral("message")).toString();
    // 共享安装包（如 clangd 同时服务 c/cpp）按 languages 数组整体去重，只弹一张卡片；
    // 显式单语言配置错误仍按单语言独立提示，避免把 lsp.c/lsp.cpp 各自配置混为一谈。
    const QStringList sharedLangs = sharedLspLanguages(language, status);
    const QStringList scopeLangs = installable ? sharedLangs : QStringList{language};

    // 安装进行中、本会话已提示过、或在 state.json“不再提示”列表中时不再弹出缺失提示
    for (const QString& l : scopeLangs) {
        if (m_installingLanguages.contains(l) || m_promptedMissingLanguages.contains(l) || isInstallPromptDismissed(l))
            return;
    }

    const QString srv = serverNameForLanguage(language);

    // 卡片正被其他语言占用时按语言（共享包按整组）排队且不提前写入 m_promptedMissingLanguages，避免覆盖当前卡片。
    if (m_lspToast && m_lspToast->isVisible()) {
        for (const QString& l : scopeLangs) {
            if (m_lspToast->coversLanguage(l))
                return;
        }
        for (PendingMissingPrompt& queued : m_pendingMissingPrompts) {
            bool overlaps = (queued.language == language);
            for (const QString& l : scopeLangs) {
                if (queued.sharedLanguages.contains(l))
                    overlaps = true;
            }
            if (overlaps) {
                queued = {language, scopeLangs, srv, installable, prereq, msg};
                return;
            }
        }
        m_pendingMissingPrompts.append({language, scopeLangs, srv, installable, prereq, msg});
        return;
    }

    removePendingMissingPrompts(scopeLangs);
    for (const QString& l : scopeLangs)
        m_promptedMissingLanguages.insert(l);
    ensureLspToast()->showMissing(language, srv, installable, prereq, msg, scopeLangs);
}

void MainWindow::onLspInstallProgress(const QJsonObject& progress)
{
    m_statusBar->setLspInstallProgress(progress);

    const QString language = progress.value(QStringLiteral("language")).toString();
    const QStringList langs = sharedLspLanguages(language, progress);
    const QString name = progress.value(QStringLiteral("name")).toString();
    const QString phase = progress.value(QStringLiteral("phase")).toString();
    const QString msg = progress.value(QStringLiteral("message")).toString();
    const QString srv = name.isEmpty() ? serverNameForLanguage(language) : name;
    if (!language.isEmpty())
        m_lastLspStatusLanguage = language;

    bool initiatedHere = false;
    for (const QString& l : langs) {
        if (m_userInitiatedInstalls.contains(l)) {
            initiatedHere = true;
            break;
        }
    }

    if (phase == QStringLiteral("completed")) {
        for (const QString& l : langs) {
            m_installingLanguages.remove(l);
            m_userInitiatedInstalls.remove(l);
            m_toastHiddenByUser.remove(l);
            m_lastInstallProgress.remove(l);
        }
        removePendingMissingPrompts(langs);
        if (m_lspToast && m_lspToast->isVisible()) {
            bool matches = false;
            for (const QString& l : langs)
                matches |= m_lspToast->coversLanguage(l);
            if (matches) {
                m_lspToast->dismiss();
                showNextPendingMissingPrompt();
            }
        }
        return;
    }

    if (phase == QStringLiteral("failed")) {
        for (const QString& l : langs) {
            m_installingLanguages.remove(l);
            m_userInitiatedInstalls.remove(l);
            m_toastHiddenByUser.remove(l);
        }
        // 只对本会话用户主动发起的安装显示失败卡片与保存可重唤状态，不把跨会话补发当作当前操作反馈。
        if (!initiatedHere)
            return;
        for (const QString& l : langs)
            m_lastInstallProgress.insert(l, progress);
        const QString errMsg =
            progress.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
        const QString detail = errMsg.isEmpty() ? msg : errMsg;
        qWarning().noquote() << QStringLiteral("LSP 安装失败 [%1/%2]：%3").arg(language, srv, detail);
        // 失败仅由用户点击 [重试] 触发重试，界面绝不自动重试
        ensureLspToast()->showFailed(language, srv, detail, langs);
        return;
    }

    for (const QString& l : langs)
        m_installingLanguages.insert(l);
    removePendingMissingPrompts(langs);
    // 切换工作区后 Rust 补发的进行中进度只更新状态栏，不弹出卡片。
    if (!initiatedHere)
        return;
    for (const QString& l : langs)
        m_lastInstallProgress.insert(l, progress);
    bool hiddenByUser = false;
    for (const QString& l : langs)
        hiddenByUser |= m_toastHiddenByUser.contains(l);
    if (!hiddenByUser) {
        const quint64 downloaded =
            quint64(std::max<qint64>(0, progress.value(QStringLiteral("downloadedBytes")).toInteger()));
        const QJsonValue totalVal = progress.value(QStringLiteral("totalBytes"));
        const qint64 total = (totalVal.isNull() || totalVal.isUndefined()) ? -1 : totalVal.toInteger(-1);
        ensureLspToast()->showInstalling(language, srv, phase, downloaded, total, msg, langs);
    }
}

void MainWindow::openLspInstallPalette()
{
    // 命令面板安装入口不受 state.json“不再提示”影响，先异步刷新再展示当前快照
    m_pendingJump = {};
    m_paletteMode = PaletteMode::LspInstall;
    m_ctx.lsp.refreshServers();
    ensureCommandPalette()->open(buildLspInstallItems(m_ctx.lsp.servers()));
}

QList<PaletteItem> MainWindow::buildLspInstallItems(const QJsonArray& servers)
{
    QList<PaletteItem> items;
    if (servers.isEmpty()) {
        items.append({QStringLiteral("lsp:loading"),
                      QStringLiteral("command"),
                      QStringLiteral("语言服务"),
                      QStringLiteral("正在查询语言服务清单…"),
                      {},
                      {},
                      {},
                      [] {}});
    } else {
        // 先按 name+version 汇总共享包安装中状态（如 clangd 同时对应 c/cpp），避免显示两条相互矛盾的状态。
        QSet<QString> installingPackages;
        for (const QJsonValue& val : servers) {
            const QJsonObject obj = val.toObject();
            const QString language = obj.value(QStringLiteral("language")).toString();
            const QStringList langs = sharedLspLanguages(language, obj);
            const QString pkgKey = obj.value(QStringLiteral("name")).toString() + QLatin1Char('|') +
                                   obj.value(QStringLiteral("version")).toString();
            bool pkgInstalling = obj.value(QStringLiteral("installing")).toBool(false);
            for (const QString& l : langs)
                pkgInstalling |= m_installingLanguages.contains(l);
            if (pkgInstalling && !pkgKey.isEmpty())
                installingPackages.insert(pkgKey);
        }

        items.reserve(servers.size());
        for (const QJsonValue& val : servers) {
            const QJsonObject obj = val.toObject();
            const QString language = obj.value(QStringLiteral("language")).toString();
            const QStringList langs = sharedLspLanguages(language, obj);
            const QString name = obj.value(QStringLiteral("name")).toString();
            const QString version = obj.value(QStringLiteral("version")).toString();
            const QString state = obj.value(QStringLiteral("state")).toString();
            const QString source = obj.value(QStringLiteral("source")).toString();
            const QString pkgKey = name + QLatin1Char('|') + version;
            const bool installing =
                obj.value(QStringLiteral("installing")).toBool(false) || installingPackages.contains(pkgKey);
            const bool installable = obj.value(QStringLiteral("installable")).toBool(false);
            const QString prereq = obj.value(QStringLiteral("missingPrerequisite")).toString();
            const QString msg = obj.value(QStringLiteral("message")).toString();

            const QString langLabel = LspInstallToast::languageDisplayName(language);
            // 仅托管或未装条目展示清单固定版本；外部 PATH/自定义不冒称等于清单版本
            const QString title = (state == QStringLiteral("installed") && source != QStringLiteral("managed"))
                                      ? QStringLiteral("%1（%2）").arg(name, langLabel)
                                      : QStringLiteral("%1（%2） · %3").arg(name, langLabel, version);

            QString statusBadge;
            if (installing) {
                statusBadge = QStringLiteral("安装中");
            } else if (state == QStringLiteral("installed")) {
                if (source == QStringLiteral("managed"))
                    statusBadge = QStringLiteral("已装 · 托管");
                else if (source == QStringLiteral("explicit"))
                    statusBadge = QStringLiteral("已装 · 自定义");
                else
                    statusBadge = QStringLiteral("已装 · PATH");
            } else if (state == QStringLiteral("missingPrerequisite")) {
                statusBadge =
                    prereq == QStringLiteral("go") ? QStringLiteral("缺前提：Go") : QStringLiteral("缺前提：JDK 21+");
            } else if (installable) {
                statusBadge = QStringLiteral("未装 · 可安装");
            } else {
                statusBadge = QStringLiteral("未装");
            }

            items.append({QStringLiteral("lsp:%1").arg(language),
                          QStringLiteral("command"),
                          QStringLiteral("语言服务"),
                          title,
                          {},
                          statusBadge,
                          {},
                          [this, language, langs, name, state, installing, installable, prereq, msg] {
                              if (installing) {
                                  for (const QString& l : langs)
                                      m_toastHiddenByUser.remove(l);
                                  showMessage(QStringLiteral("正在安装 %1…").arg(name));
                              } else if (state == QStringLiteral("notInstalled") && installable) {
                                  startLspInstall(language);
                              } else if (state == QStringLiteral("installed")) {
                                  showMessage(QStringLiteral("%1 已安装可用").arg(name));
                              } else {
                                  ensureLspToast()->showMissing(language, name, installable, prereq, msg,
                                                                installable ? langs : QStringList{language});
                              }
                          }});
        }
    }
    return items;
}

QList<PaletteItem> MainWindow::buildRecentProjectItems()
{
    const QStringList paths = m_ctx.workspace.recent();
    const QString currentRoot = m_ctx.workspace.root();
    QList<PaletteItem> items;
    if (paths.isEmpty()) {
        items.append(PaletteItem{QStringLiteral("recent:empty"),
                                 QStringLiteral("command"),
                                 QStringLiteral("项目"),
                                 QStringLiteral("暂无最近项目"),
                                 {},
                                 {},
                                 {},
                                 {},
                                 {},
                                 {},
                                 {}});
        return items;
    }
    items.reserve(paths.size());
    const QIcon folderIcon = m_fileIcons->icon(FileIcons::Folder);
    for (int i = 0; i < paths.size(); ++i) {
        const QString& path = paths[i];
        const QString title = WelcomePage::folderDisplayName(path);
        const bool isCurrent = !currentRoot.isEmpty() && path.compare(currentRoot, Qt::CaseInsensitive) == 0;
        items.append(
            PaletteItem{QStringLiteral("recent:%1").arg(i),
                        QStringLiteral("command"),
                        QStringLiteral("项目"),
                        title,
                        {},
                        isCurrent ? QStringLiteral("当前 · Ctrl+Enter 新窗口") : QStringLiteral("Ctrl+Enter 新窗口"),
                        folderIcon,
                        [this, path] { switchToRecentProject(path); },
                        path,
                        path,
                        [this, path] { openInNewWindow(path); }});
    }
    return items;
}

void MainWindow::openRecentProjectsPalette()
{
    closeSettingsIfOpen();
    // 4.9 契约：使用 CommandPalette explicit item 模式（root 为空），不接进 Ctrl+K 后台模糊会话。
    m_pendingJump = {};
    m_paletteMode = PaletteMode::RecentProjects;
    ensureCommandPalette()->open(buildRecentProjectItems());
}

void MainWindow::switchToRecentProject(const QString& path)
{
    // 统一交由 Workspace::switchTo 异步协调；状态栏提示由 Workspace::switchFinished 统一发出，MRU 由 recentChanged
    // 刷新。
    m_ctx.workspace.switchTo(path, m_ctx.documents, this, Workspace::SwitchSource::Recent);
}

void MainWindow::openInNewWindow(const QString& path)
{
    m_ctx.windows.openInNewWindow(path);
}

void MainWindow::updateWindowTitle(const QString& root)
{
    setWindowTitle(formatWindowTitle(root));
    m_titleBar->setWorkspaceName(root.isEmpty() ? QString() : WelcomePage::folderDisplayName(root), root);
}

QString MainWindow::commandShortcutText(const QString& cmdId) const
{
    for (const Command& c : m_ctx.commands.all()) {
        if (c.id == cmdId)
            return c.key.toString(QKeySequence::NativeText);
    }
    return {};
}

void MainWindow::openTaskPalette(bool triggerRefresh)
{
    closeSettingsIfOpen();
    m_pendingJump = {};
    m_openTaskPaletteOnFallback = false;
    m_paletteMode = PaletteMode::Tasks;
    if (triggerRefresh)
        m_ctx.tasks.refresh();
    // 仅传显式任务条目（root 为空），不扫描工作区文件，且等待异步 refresh 结果到达后原位刷新。
    QList<PaletteItem> initial = m_cachedTasks.isEmpty() && triggerRefresh
                                     ? QList<PaletteItem>{PaletteItem{QStringLiteral("task:loading"),
                                                                      QStringLiteral("command"),
                                                                      QStringLiteral("任务"),
                                                                      QStringLiteral("正在识别项目任务…"),
                                                                      {},
                                                                      {},
                                                                      {},
                                                                      [] {},
                                                                      {},
                                                                      {}}}
                                     : buildTaskPaletteItems(m_cachedTasks, true);
    ensureCommandPalette()->open(std::move(initial));
}

QList<PaletteItem> MainWindow::buildTaskPaletteItems(const QJsonArray& items, bool includeControls)
{
    auto shortcutOf = [this](const QString& cmdId) { return commandShortcutText(cmdId); };

    // 按 4.18 分组排序：自定义（user）→ 构建（build）→ 测试（test）→ 运行（run），组内保持稳定顺序。
    // 参考 microsoft/vscode taskQuickPick.ts（MIT，Copyright (c) Microsoft Corporation）的分组与描述/详情组织。
    QHash<QString, int> labelCount;
    for (const QJsonValue& val : items) {
        const QString lbl = val.toObject().value(QStringLiteral("label")).toString();
        labelCount[lbl] = labelCount.value(lbl, 0) + 1;
    }

    QList<QJsonObject> sorted;
    sorted.reserve(items.size());
    for (const QJsonValue& val : items)
        sorted.append(val.toObject());

    auto isCmakeConfigure = [](const QJsonObject& obj) {
        const QString id = obj.value(QStringLiteral("id")).toString();
        return id.startsWith(QStringLiteral("auto:cmake:")) && id.contains(QStringLiteral(":configure:"));
    };
    auto rankOf = [&isCmakeConfigure](const QJsonObject& obj) {
        if (obj.value(QStringLiteral("source")).toString() == QStringLiteral("user"))
            return 0;
        if (isCmakeConfigure(obj))
            return 1;
        const QString g = obj.value(QStringLiteral("group")).toString();
        if (g == QStringLiteral("build"))
            return 2;
        if (g == QStringLiteral("test"))
            return 3;
        return 4;
    };
    std::stable_sort(sorted.begin(), sorted.end(),
                     [&rankOf](const QJsonObject& a, const QJsonObject& b) { return rankOf(a) < rankOf(b); });

    const QString wsRoot = m_ctx.workspace.root();
    QList<PaletteItem> result;
    result.reserve(sorted.size() + 2);

    for (const QJsonObject& obj : sorted) {
        const QString taskId = obj.value(QStringLiteral("id")).toString();
        const QString label = obj.value(QStringLiteral("label")).toString();
        const QString source = obj.value(QStringLiteral("source")).toString();
        const QString group = obj.value(QStringLiteral("group")).toString();
        const QString projectRoot = obj.value(QStringLiteral("projectRoot")).toString();
        const QString cwd = obj.value(QStringLiteral("cwd")).toString();
        const QJsonArray cmdArr = obj.value(QStringLiteral("command")).toArray();
        const QJsonObject envObj = obj.value(QStringLiteral("env")).toObject();
        const bool enabled = obj.value(QStringLiteral("enabled")).toBool(true);
        const QString reason = obj.value(QStringLiteral("reason")).toString();

        const bool isUser = source == QStringLiteral("user");
        const QString groupLabel = isUser                             ? QStringLiteral("自定义")
                                   : isCmakeConfigure(obj)            ? QStringLiteral("配置")
                                   : group == QStringLiteral("build") ? QStringLiteral("构建")
                                   : group == QStringLiteral("test")  ? QStringLiteral("测试")
                                                                      : QStringLiteral("运行");

        QString displayLabel = label;
        if (labelCount.value(label, 0) > 1) {
            QString qualifier = isUser ? QStringLiteral("自定义") : projectRoot;
            if (!isUser && !wsRoot.isEmpty() && !projectRoot.isEmpty()) {
                const QString rel = QDir(wsRoot).relativeFilePath(projectRoot);
                qualifier = (rel.isEmpty() || rel == QStringLiteral(".")) ? QStringLiteral("根目录") : rel;
            }
            displayLabel = QStringLiteral("%1（%2）").arg(label, qualifier);
        }

        const QString cmdPreview = formatTaskCommand(cmdArr);
        const QString envPreview = formatTaskEnv(envObj);
        const QString sourceDesc =
            isUser ? QStringLiteral("自定义（.kestrel/tasks.json）")
                   : ((projectRoot.isEmpty() || projectRoot == cwd) ? QStringLiteral("自动识别")
                                                                    : QStringLiteral("自动识别 · %1").arg(projectRoot));

        QStringList detailLines;
        detailLines << QStringLiteral("命令：%1").arg(cmdPreview);
        detailLines << QStringLiteral("目录：%1  ·  来源：%2").arg(cwd, sourceDesc);
        if (!envPreview.isEmpty())
            detailLines << QStringLiteral("环境：%1").arg(envPreview);
        if (!enabled && !reason.isEmpty())
            detailLines << QStringLiteral("不可用：%1").arg(reason);

        const QString rowDesc =
            enabled ? cmdPreview : QStringLiteral("[不可用] %1").arg(reason.isEmpty() ? cmdPreview : reason);

        result.append(PaletteItem{QStringLiteral("task:%1").arg(taskId),
                                  QStringLiteral("command"),
                                  groupLabel,
                                  QStringLiteral("运行：%1").arg(displayLabel),
                                  {},
                                  {},
                                  {},
                                  [this, taskId] { runTaskById(taskId); },
                                  rowDesc,
                                  detailLines.join(QLatin1Char('\n'))});
    }

    if (includeControls) {
        if (const quint64 stopRunId = activeStoppableTaskRunId(); stopRunId != 0) {
            const TaskTab* active = findTaskTab(m_activeTaskId);
            const QString activeLabel = active ? active->label : QString();
            result.append(PaletteItem{QStringLiteral("task-action:stop"),
                                      QStringLiteral("command"),
                                      QStringLiteral("任务"),
                                      QStringLiteral("停止当前任务"),
                                      {},
                                      shortcutOf(QStringLiteral("tasks.stop")),
                                      {},
                                      [this] { stopActiveTask(); },
                                      activeLabel,
                                      QStringLiteral("停止当前活动任务终端：%1").arg(activeLabel)});
        }
        result.append(PaletteItem{QStringLiteral("task-action:runLast"),
                                  QStringLiteral("command"),
                                  QStringLiteral("任务"),
                                  QStringLiteral("运行上次任务"),
                                  {},
                                  shortcutOf(QStringLiteral("tasks.runLast")),
                                  {},
                                  [this] { runLastTask(); },
                                  QStringLiteral("按当前上下文重新运行上次执行的任务"),
                                  QString()});
    }

    if (result.isEmpty()) {
        result.append(PaletteItem{QStringLiteral("task:empty"),
                                  QStringLiteral("command"),
                                  QStringLiteral("任务"),
                                  QStringLiteral("当前目录没有可运行任务"),
                                  {},
                                  {},
                                  {},
                                  [] {},
                                  QStringLiteral("可在根目录创建 .kestrel/tasks.json 自定义任务"),
                                  QString()});
    }
    return result;
}

void MainWindow::runTaskById(const QString& taskId)
{
    m_openTaskPaletteOnFallback = true;
    m_ctx.tasks.run(taskId, taskTerminalGridSize());
}

void MainWindow::runLastTask()
{
    m_openTaskPaletteOnFallback = true;
    m_ctx.tasks.runLast(taskTerminalGridSize());
}

void MainWindow::runBuildTask()
{
    m_openTaskPaletteOnFallback = false;
    m_ctx.tasks.build(taskTerminalGridSize());
}

void MainWindow::stopActiveTask()
{
    if (const quint64 runId = activeStoppableTaskRunId(); runId != 0)
        m_ctx.tasks.stop(runId);
}

QSize MainWindow::taskTerminalGridSize() const
{
    if (const TerminalView* view = activeTerminalView(); view && view->width() > 32 && view->height() > 24)
        return view->gridSize();
    const int w = std::max(320, m_vSplitter ? m_vSplitter->width() : width());
    const int h = std::max(100, m_drawerHeight - 60);
    return {std::clamp((w - 16) / 7, 40, 300), std::clamp((h - 16) / 17, 6, 80)};
}

quint64 MainWindow::activeStoppableTaskRunId() const
{
    if (m_activeTaskId.isEmpty())
        return 0;
    const TaskTab* tab = findTaskTab(m_activeTaskId);
    if (!tab || tab->runId == 0)
        return 0;
    return (tab->state == QStringLiteral("starting") || tab->state == QStringLiteral("running")) ? tab->runId : 0;
}

TerminalView* MainWindow::activeTerminalView() const
{
    if (!m_activeTaskId.isEmpty()) {
        if (const TaskTab* tab = findTaskTab(m_activeTaskId))
            return tab->view;
    }
    return m_terminal;
}

void MainWindow::onTasksListChanged(quint64, const QJsonArray& items)
{
    m_cachedTasks = items;
    if (m_paletteMode == PaletteMode::Tasks && m_palette && m_palette->isOpen())
        m_palette->setItems(buildTaskPaletteItems(items, true));
}

void MainWindow::onTaskBuildSelectionRequested(quint64, const QJsonArray& items)
{
    m_pendingJump = {};
    m_openTaskPaletteOnFallback = false;
    m_paletteMode = PaletteMode::BuildTasks;
    ensureCommandPalette()->open(buildTaskPaletteItems(items, false));
}

void MainWindow::onTaskMessage(const QString& text)
{
    if (!m_openTaskPaletteOnFallback)
        return;
    // 无上次任务、任务被删/改名或命令已变化时按 4.18 自动打开任务列表让用户重新选择。
    if (text == QStringLiteral("尚无上次任务，请选择任务") || text == QStringLiteral("任务列表已失效，请重新选择") ||
        text == QStringLiteral("任务已删除或改名，请重新选择") ||
        text == QStringLiteral("任务命令已变化，请确认新列表后重新选择")) {
        m_openTaskPaletteOnFallback = false;
        openTaskPalette(false);
    }
}

MainWindow::TaskTab* MainWindow::findTaskTab(const QString& taskId)
{
    for (TaskTab& tab : m_taskTabs) {
        if (tab.taskId == taskId)
            return &tab;
    }
    return nullptr;
}

const MainWindow::TaskTab* MainWindow::findTaskTab(const QString& taskId) const
{
    for (const TaskTab& tab : m_taskTabs) {
        if (tab.taskId == taskId)
            return &tab;
    }
    return nullptr;
}

MainWindow::TaskTab& MainWindow::ensureTaskTab(const QString& taskId, const QString& label)
{
    if (TaskTab* existing = findTaskTab(taskId)) {
        if (!label.isEmpty())
            existing->label = label;
        return *existing;
    }

    TaskTab tab;
    tab.taskId = taskId;
    tab.label = label.isEmpty() ? taskId : label;

    tab.pill = new QWidget(m_terminalTabsBar);
    tab.pill->setObjectName("TerminalTabPill");
    tab.pill->setAttribute(Qt::WA_StyledBackground);
    tab.pill->setFixedHeight(22);
    auto* pillLayout = new QHBoxLayout(tab.pill);
    pillLayout->setContentsMargins(6, 0, 4, 0);
    pillLayout->setSpacing(4);

    tab.dot = new QWidget(tab.pill);
    tab.dot->setObjectName("TerminalTabDot");
    tab.dot->setAttribute(Qt::WA_StyledBackground);
    tab.dot->setFixedSize(6, 6);

    tab.button = new QPushButton(tab.label, tab.pill);
    tab.button->setObjectName("TerminalTabBtn");
    tab.button->setFlat(true);
    tab.button->setFocusPolicy(Qt::NoFocus);
    tab.button->setCursor(Qt::PointingHandCursor);
    connect(tab.button, &QPushButton::clicked, this, [this, taskId] { activateTaskTab(taskId, true); });

    tab.closeBtn = new QToolButton(tab.pill);
    tab.closeBtn->setObjectName("TerminalTabClose");
    tab.closeBtn->setAutoRaise(true);
    tab.closeBtn->setFocusPolicy(Qt::NoFocus);
    tab.closeBtn->setCursor(Qt::PointingHandCursor);
    tab.closeBtn->setFixedSize(16, 16);
    tab.closeBtn->setIconSize({10, 10});
    tab.closeBtn->setToolTip(QStringLiteral("关闭任务终端标签（运行中会停止任务）"));
    const Theme& theme = m_ctx.themes.current();
    tab.closeBtn->setIcon(icons::make("x", theme.color("icon-secondary"), theme.color("fg-primary"), 10));
    connect(tab.closeBtn, &QToolButton::clicked, this, [this, taskId] { closeTaskTab(taskId); });

    pillLayout->addWidget(tab.dot);
    pillLayout->addWidget(tab.button);
    pillLayout->addWidget(tab.closeBtn);

    // 插入到 trailing stretch 与停止按钮之前，保持交互终端标签在首位、任务标签按创建顺序排列。
    const int insertPos = std::max(1, m_terminalTabsLayout->count() - 2);
    m_terminalTabsLayout->insertWidget(insertPos, tab.pill);
    m_terminalTabsBar->show();

    m_taskTabs.append(std::move(tab));
    return m_taskTabs.last();
}

void MainWindow::onTaskStateChanged(const QJsonObject& state)
{
    const QString taskId = state.value(QStringLiteral("taskId")).toString();
    const QString label = state.value(QStringLiteral("label")).toString();
    const QString status = state.value(QStringLiteral("state")).toString();
    const quint64 runId = state.value(QStringLiteral("runId")).toString().toULongLong();
    const quint64 terminalId = state.value(QStringLiteral("terminalId")).toString().toULongLong();
    const QString cwd = state.value(QStringLiteral("cwd")).toString();
    const QString cmdPreview = formatTaskCommand(state.value(QStringLiteral("command")).toArray());

    if (taskId.isEmpty() || runId == 0)
        return;

    if (status == QStringLiteral("starting")) {
        m_openTaskPaletteOnFallback = false;
        TaskTab& tab = ensureTaskTab(taskId, label);
        tab.runId = runId;
        tab.state = status;
        tab.exitCode.reset();
        tab.cwd = cwd;
        tab.commandPreview = cmdPreview;
        updateTaskTabVisual(tab);
        activateTaskTab(taskId, false);
        syncTaskUiState();
        return;
    }

    if (status == QStringLiteral("running")) {
        TaskTab* tab = findTaskTab(taskId);
        // 若用户在 starting 阶段已关闭标签（无对应标签），通知任务线程回收本次 PTY，不重建标签；
        // 若为旧 runId（tab->runId != runId），Rust 重跑时已关闭旧终端，直接忽略。
        if (!tab) {
            if (terminalId != 0)
                m_ctx.bridge.core().term_close(terminalId);
            return;
        }
        if (tab->runId != runId)
            return;
        m_openTaskPaletteOnFallback = false;
        tab->terminalId = terminalId;
        tab->state = status;
        tab->exitCode.reset();
        tab->cwd = cwd;
        tab->commandPreview = cmdPreview;
        if (!tab->view) {
            tab->view = new TerminalView(m_ctx.bridge, m_ctx.themes.current(), m_terminalStack);
            m_terminalStack->addWidget(tab->view);
            connect(tab->view, &TerminalView::message, this, &MainWindow::showMessage);
            connect(tab->view, &TerminalView::fileLinkActivated, this, &MainWindow::onTerminalFileLink,
                    Qt::QueuedConnection);
        }
        // 接管任务已创建的 PTY，重跑时 attachTerminal 会回收旧 ID 并清旧网格，不调用 start()。
        tab->view->attachTerminal(terminalId, cwd);
        updateTaskTabVisual(*tab);
        activateTaskTab(taskId, true);
        syncTaskUiState();
        return;
    }

    TaskTab* tab = findTaskTab(taskId);
    if (!tab || tab->runId != runId)
        return;

    tab->state = status;
    if (status == QStringLiteral("exited")) {
        const QJsonValue codeVal = state.value(QStringLiteral("exitCode"));
        if (!codeVal.isNull() && !codeVal.isUndefined())
            tab->exitCode = codeVal.toInt();
        else
            tab->exitCode.reset();
    }
    updateTaskTabVisual(*tab);
    syncTaskUiState();
}

void MainWindow::activateTaskTab(const QString& taskId, bool focusView)
{
    TaskTab* tab = findTaskTab(taskId);
    if (!tab)
        return;
    m_activeTaskId = taskId;
    showTerminalDrawer();
    if (tab->view) {
        m_terminalStack->setCurrentWidget(tab->view);
        tab->view->show();
        if (focusView)
            tab->view->setFocus();
    }
    updateTerminalTabSelection();
    syncTaskUiState();
}

void MainWindow::closeTaskTab(const QString& taskId)
{
    int idx = -1;
    for (int i = 0; i < m_taskTabs.size(); ++i) {
        if (m_taskTabs[i].taskId == taskId) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return;

    TaskTab tab = m_taskTabs.takeAt(idx);
    if (isTaskActiveState(tab.state) && tab.runId != 0)
        m_ctx.tasks.stop(tab.runId);
    if (tab.view) {
        m_terminalStack->removeWidget(tab.view);
        delete tab.view;
    }
    if (tab.pill) {
        m_terminalTabsLayout->removeWidget(tab.pill);
        delete tab.pill;
    }

    if (m_taskTabs.isEmpty())
        m_terminalTabsBar->hide();

    if (m_activeTaskId == taskId) {
        m_activeTaskId.clear();
        if (!m_taskTabs.isEmpty()) {
            const int nextIdx = std::min(idx, int(m_taskTabs.size()) - 1);
            activateTaskTab(m_taskTabs[nextIdx].taskId, true);
            return;
        }
        if (m_terminal) {
            m_terminalStack->setCurrentWidget(m_terminal);
            m_terminal->show();
            m_terminal->setFocus();
        } else {
            closeDrawer();
        }
    }
    updateTerminalTabSelection();
    syncTaskUiState();
}

void MainWindow::clearAllTaskTabs()
{
    for (TaskTab& tab : m_taskTabs) {
        if (tab.view) {
            m_terminalStack->removeWidget(tab.view);
            delete tab.view;
        }
        if (tab.pill) {
            m_terminalTabsLayout->removeWidget(tab.pill);
            delete tab.pill;
        }
    }
    m_taskTabs.clear();
    m_activeTaskId.clear();
    m_terminalTabsBar->hide();
    if (m_terminal)
        m_terminalStack->setCurrentWidget(m_terminal);
    updateTerminalTabSelection();
    syncTaskUiState();
}

void MainWindow::updateTaskTabVisual(TaskTab& tab)
{
    QString title = tab.label;
    QString tone = QStringLiteral("muted");
    if (tab.state == QStringLiteral("starting") || tab.state == QStringLiteral("running")) {
        tone = QStringLiteral("running");
    } else if (tab.state == QStringLiteral("stopping")) {
        title = QStringLiteral("%1 · 停止中").arg(tab.label);
        tone = QStringLiteral("stopped");
    } else if (tab.state == QStringLiteral("exited")) {
        if (tab.exitCode.has_value()) {
            title = QStringLiteral("%1 · 退出码 %2").arg(tab.label).arg(*tab.exitCode);
            tone = (*tab.exitCode == 0) ? QStringLiteral("ok") : QStringLiteral("error");
        } else {
            title = QStringLiteral("%1 · 无退出码").arg(tab.label);
            tone = QStringLiteral("muted");
        }
    } else if (tab.state == QStringLiteral("stopped")) {
        title = QStringLiteral("%1 · 已停止").arg(tab.label);
        tone = QStringLiteral("stopped");
    } else if (tab.state == QStringLiteral("failed")) {
        title = QStringLiteral("%1 · 启动失败").arg(tab.label);
        tone = QStringLiteral("error");
    }

    if (tab.button) {
        tab.button->setText(title);
        tab.button->adjustSize();
        const QString tip =
            tab.commandPreview.isEmpty() ? title : QStringLiteral("%1\n%2").arg(title, tab.commandPreview);
        tab.button->setToolTip(tip);
        tab.pill->setToolTip(tip);
    }
    if (tab.dot) {
        const Theme& theme = m_ctx.themes.current();
        const QColor color = tone == QStringLiteral("running")   ? theme.color("status-info")
                             : tone == QStringLiteral("ok")      ? theme.color("status-added")
                             : tone == QStringLiteral("error")   ? theme.color("status-error")
                             : tone == QStringLiteral("stopped") ? theme.color("status-modified")
                                                                 : theme.color("fg-muted");
        tab.dot->setStyleSheet(QStringLiteral("background: %1; border-radius: 3px;").arg(color.name()));
    }
}

void MainWindow::updateTerminalTabSelection()
{
    const bool shellActive = m_activeTaskId.isEmpty();
    m_shellTabPill->setProperty("active", shellActive);
    m_shellTabBtn->setProperty("active", shellActive);
    repolishWidget(m_shellTabPill);
    repolishWidget(m_shellTabBtn);

    for (TaskTab& tab : m_taskTabs) {
        const bool active = !shellActive && tab.taskId == m_activeTaskId;
        tab.pill->setProperty("active", active);
        tab.button->setProperty("active", active);
        repolishWidget(tab.pill);
        repolishWidget(tab.button);
    }
}

void MainWindow::syncTaskUiState()
{
    int runningCount = 0;
    for (const TaskTab& tab : m_taskTabs) {
        if (isTaskActiveState(tab.state))
            ++runningCount;
    }

    const bool canStop = activeStoppableTaskRunId() != 0;
    if (QAction* stopAct = m_ctx.commands.findChild<QAction*>(QStringLiteral("tasks.stop")))
        stopAct->setEnabled(canStop);
    if (m_taskStopBtn)
        m_taskStopBtn->setVisible(canStop);

    const TaskTab* active = m_activeTaskId.isEmpty() ? nullptr : findTaskTab(m_activeTaskId);
    if (active) {
        QString text;
        QString tone = QStringLiteral("muted");
        if (active->state == QStringLiteral("starting") || active->state == QStringLiteral("running")) {
            text = runningCount > 1 ? QStringLiteral("运行中：%1（共 %2 个）").arg(active->label).arg(runningCount)
                                    : QStringLiteral("运行中：%1").arg(active->label);
            tone = QStringLiteral("running");
        } else if (active->state == QStringLiteral("stopping")) {
            text = runningCount > 1 ? QStringLiteral("停止中：%1（共 %2 个）").arg(active->label).arg(runningCount)
                                    : QStringLiteral("停止中：%1").arg(active->label);
            tone = QStringLiteral("stopped");
        } else {
            if (active->state == QStringLiteral("exited")) {
                if (active->exitCode.has_value()) {
                    text = QStringLiteral("%1 · 退出码 %2").arg(active->label).arg(*active->exitCode);
                    tone = (*active->exitCode == 0) ? QStringLiteral("ok") : QStringLiteral("error");
                } else {
                    text = QStringLiteral("%1 · 无退出码").arg(active->label);
                }
            } else if (active->state == QStringLiteral("stopped")) {
                text = QStringLiteral("%1 · 已停止").arg(active->label);
                tone = QStringLiteral("stopped");
            } else if (active->state == QStringLiteral("failed")) {
                text = QStringLiteral("%1 · 启动失败").arg(active->label);
                tone = QStringLiteral("error");
            }
            if (!text.isEmpty() && runningCount > 0)
                text += QStringLiteral("（另有 %1 个运行中）").arg(runningCount);
        }
        const QString showKey = commandShortcutText(QStringLiteral("tasks.show"));
        const QString runHint =
            showKey.isEmpty() ? QStringLiteral("运行任务…") : QStringLiteral("运行任务…（%1）").arg(showKey);
        const QString tip = active->commandPreview.isEmpty()
                                ? QStringLiteral("%1\n%2").arg(text, runHint)
                                : QStringLiteral("%1\n%2\n%3").arg(text, active->commandPreview, runHint);
        m_statusBar->setTaskStatus(text, tone, tip);
        return;
    }

    if (runningCount > 0) {
        const QString showKey = commandShortcutText(QStringLiteral("tasks.show"));
        const QString tip = showKey.isEmpty()
                                ? QStringLiteral("点击切换到正在运行的任务终端")
                                : QStringLiteral("点击切换到正在运行的任务终端\n运行任务…（%1）").arg(showKey);
        const QString text = QStringLiteral("%1 个任务运行中").arg(runningCount);
        m_statusBar->setTaskStatus(text, QStringLiteral("running"), tip);
    } else {
        m_statusBar->clearTaskStatus();
    }
}

void MainWindow::startLspInstall(const QString& language)
{
    if (language.isEmpty())
        return;
    const QStringList langs = sharedLspLanguages(language);
    for (const QString& l : langs) {
        m_toastHiddenByUser.remove(l);
        m_installingLanguages.insert(l);
        m_userInitiatedInstalls.insert(l);
    }
    removePendingMissingPrompts(langs);
    ensureLspToast()->showInstalling(language, serverNameForLanguage(language), QStringLiteral("preparing"), 0, -1, {},
                                     langs);
    m_ctx.lsp.install(language);
}

void MainWindow::specifyLspPath(const QString& language)
{
    const QString langLabel = LspInstallToast::languageDisplayName(language);
    const QString chosen =
        QFileDialog::getOpenFileName(this, QStringLiteral("选择 %1 语言服务可执行文件").arg(langLabel), {},
                                     QStringLiteral("可执行文件 (*.exe *.cmd *.bat);;所有文件 (*.*)"));
    if (chosen.isEmpty())
        return;
    // LSP 路径属于嵌套配置，经独立的 settings.openJson 命令打开供编辑。
    m_ctx.commands.run(QStringLiteral("settings.openJson"));
    showMessage(QStringLiteral("已选择 %1；请在 settings.json 中配置 lsp.%2.command")
                    .arg(QDir::toNativeSeparators(chosen), language));
}

void MainWindow::openLspLog()
{
    const QString logDir = m_ctx.bridge.logDirectory();
    const QString coreLog = logDir + QStringLiteral("/core.log");
    const QString appLog = logDir + QStringLiteral("/app.log");
    const QString target = QFileInfo::exists(coreLog) ? coreLog : (QFileInfo::exists(appLog) ? appLog : QString());
    if (target.isEmpty()) {
        showMessage(QStringLiteral("未找到日志文件：%1").arg(QDir::toNativeSeparators(logDir)));
        return;
    }
    m_ctx.documents.open(target, Documents::Mode::ForceReadOnly);
}

bool MainWindow::isInstallPromptDismissed(const QString& language) const
{
    if (m_pendingDismissedLanguages.contains(language))
        return true;
    const QJsonArray list = m_ctx.session.value(QStringLiteral("lsp.installPromptDismissed")).toArray();
    for (const QJsonValue& val : list) {
        if (val.toString() == language)
            return true;
    }
    return false;
}

void MainWindow::dismissInstallPromptForever(const QString& language)
{
    if (language.isEmpty())
        return;
    // 4.17 第 9 小节与 4.13.3 增补 B：共享安装包（如 C/C++ 的 clangd）按语言集合增量提交，不覆盖整份数组。
    const QStringList langs = sharedLspLanguages(language);
    for (const QString& target : langs) {
        if (isInstallPromptDismissed(target))
            continue;
        m_pendingDismissedLanguages.insert(target);
        const quint64 op = m_ctx.session.addToSet(QStringLiteral("lsp.installPromptDismissed"), target);
        m_pendingDismissOps.insert(op, target);
    }
    removePendingMissingPrompts(langs);
    showNextPendingMissingPrompt();
}

void MainWindow::onSessionCommitted(quint64 operation, const QString& error)
{
    const auto it = m_pendingDismissOps.find(operation);
    if (it == m_pendingDismissOps.end())
        return;
    const QString lang = it.value();
    m_pendingDismissOps.erase(it);
    // 提交成功后已进入 Session 快照，失败时撤销未落盘标记（失败消息由 Session::failed 通知状态栏）。
    bool stillPending = false;
    for (auto p = m_pendingDismissOps.cbegin(); p != m_pendingDismissOps.cend(); ++p) {
        if (p.value() == lang) {
            stillPending = true;
            break;
        }
    }
    if (!stillPending)
        m_pendingDismissedLanguages.remove(lang);
    Q_UNUSED(error);
}

void MainWindow::onSessionChanged(const QStringList& keys)
{
    if (!keys.contains(QStringLiteral("lsp.installPromptDismissed")))
        return;
    QStringList dismissed;
    for (const QJsonValue& val : m_ctx.session.value(QStringLiteral("lsp.installPromptDismissed")).toArray())
        dismissed.append(val.toString());
    if (dismissed.isEmpty())
        return;
    removePendingMissingPrompts(dismissed);
    if (m_lspToast && m_lspToast->isVisible() &&
        (m_lspToast->mode() == LspInstallToast::Mode::MissingInstallable ||
         m_lspToast->mode() == LspInstallToast::Mode::MissingPrerequisite ||
         m_lspToast->mode() == LspInstallToast::Mode::MissingExplicit) &&
        dismissed.contains(m_lspToast->language())) {
        m_lspToast->dismiss();
        showNextPendingMissingPrompt();
    }
}

void MainWindow::removePendingMissingPrompt(const QString& language)
{
    removePendingMissingPrompts(QStringList{language});
}

void MainWindow::removePendingMissingPrompts(const QStringList& languages)
{
    m_pendingMissingPrompts.removeIf([&languages](const PendingMissingPrompt& item) {
        if (languages.contains(item.language))
            return true;
        for (const QString& l : item.sharedLanguages) {
            if (languages.contains(l))
                return true;
        }
        return false;
    });
}

void MainWindow::showNextPendingMissingPrompt()
{
    if (m_lspToast && m_lspToast->isVisible())
        return;
    while (!m_pendingMissingPrompts.isEmpty()) {
        const PendingMissingPrompt next = m_pendingMissingPrompts.takeFirst();
        const QStringList scopeLangs =
            next.sharedLanguages.isEmpty() ? QStringList{next.language} : next.sharedLanguages;
        bool skip = false;
        for (const QString& l : scopeLangs) {
            if (m_installingLanguages.contains(l) || m_promptedMissingLanguages.contains(l) ||
                isInstallPromptDismissed(l)) {
                skip = true;
                break;
            }
        }
        if (skip)
            continue;
        for (const QString& l : scopeLangs)
            m_promptedMissingLanguages.insert(l);
        ensureLspToast()->showMissing(next.language, next.serverName, next.installable, next.missingPrerequisite,
                                      next.detailMessage, scopeLangs);
        return;
    }
}

QString MainWindow::serverNameForLanguage(const QString& language) const
{
    for (const QJsonValue& val : m_ctx.lsp.servers()) {
        const QJsonObject obj = val.toObject();
        if (obj.value(QStringLiteral("language")).toString() == language) {
            const QString name = obj.value(QStringLiteral("name")).toString();
            if (!name.isEmpty())
                return name;
        }
    }
    if (language == QStringLiteral("go"))
        return QStringLiteral("gopls");
    if (language == QStringLiteral("python"))
        return QStringLiteral("basedpyright");
    if (language == QStringLiteral("java"))
        return QStringLiteral("jdtls");
    if (language == QStringLiteral("c") || language == QStringLiteral("cpp"))
        return QStringLiteral("clangd");
    return language;
}

QStringList MainWindow::sharedLspLanguages(const QString& language, const QJsonObject& payload)
{
    QStringList langs;
    for (const QJsonValue& val : payload.value(QStringLiteral("languages")).toArray()) {
        const QString s = val.toString();
        if (!s.isEmpty() && !langs.contains(s))
            langs.append(s);
    }
    if (!langs.isEmpty()) {
        if (!language.isEmpty() && !langs.contains(language))
            langs.append(language);
        for (const QString& l : langs)
            m_sharedLspLanguages.insert(l, langs);
        return langs;
    }
    if (!language.isEmpty() && m_sharedLspLanguages.contains(language))
        return m_sharedLspLanguages.value(language);
    for (const QJsonValue& val : m_ctx.lsp.servers()) {
        const QJsonObject obj = val.toObject();
        if (obj.value(QStringLiteral("language")).toString() == language) {
            for (const QJsonValue& lv : obj.value(QStringLiteral("languages")).toArray()) {
                const QString s = lv.toString();
                if (!s.isEmpty() && !langs.contains(s))
                    langs.append(s);
            }
            if (!langs.isEmpty()) {
                if (!langs.contains(language))
                    langs.append(language);
                for (const QString& l : langs)
                    m_sharedLspLanguages.insert(l, langs);
                return langs;
            }
        }
    }
    return language.isEmpty() ? QStringList{} : QStringList{language};
}

void MainWindow::applyCompletionItem(Document* doc, int baseVersion, const QJsonObject& item)
{
    if (!doc || doc != m_ctx.documents.current())
        return;
    EditorView* view = doc->view();
    QJsonObject primary = item.value(QStringLiteral("textEdit")).toObject();
    if (primary.isEmpty())
        return;

    const int currentVersion = doc->textVersion();
    if (currentVersion != baseVersion) {
        // 继续本地过滤输入后确认插入：按 4.7 约定把主编辑终点延展到当前光标，再走 lsp.applyEdits 一次撤销
        QJsonObject range = primary.value(QStringLiteral("range")).toObject();
        range.insert(QStringLiteral("end"), view->lspPosition(int(view->sci(SCI_GETCURRENTPOS))));
        primary.insert(QStringLiteral("range"), range);
    }

    const QJsonArray additional = item.value(QStringLiteral("additionalTextEdits")).toArray();
    const sptr_t primaryStart = view->lspBytePosition(
        primary.value(QStringLiteral("range")).toObject().value(QStringLiteral("start")).toObject());
    sptr_t caretTarget =
        primaryStart >= 0 ? primaryStart + primary.value(QStringLiteral("text")).toString().toUtf8().size() : -1;

    QJsonArray edits;
    edits.append(primary);
    for (const QJsonValue& val : additional) {
        const QJsonObject extra = val.toObject();
        edits.append(extra);
        if (caretTarget >= 0) {
            const QJsonObject r = extra.value(QStringLiteral("range")).toObject();
            const sptr_t s = view->lspBytePosition(r.value(QStringLiteral("start")).toObject());
            const sptr_t e = view->lspBytePosition(r.value(QStringLiteral("end")).toObject());
            if (s >= 0 && e >= s && e <= primaryStart)
                caretTarget += extra.value(QStringLiteral("text")).toString().toUtf8().size() - (e - s);
        }
    }

    // 界面绝不直接改文本：主编辑与附加编辑一并交由 lsp.applyEdits 保证单次撤销
    if (m_ctx.lsp.applyEdits(doc, currentVersion, edits) && caretTarget >= 0) {
        view->sci(SCI_GOTOPOS, caretTarget);
        view->sci(SCI_SCROLLCARET);
    }
}

void MainWindow::syncCompletionOnDocumentChange(Document* doc)
{
    if (!m_completionPopup || !m_completionPopup->isVisible() || m_completionPopup->document() != doc)
        return;
    EditorView* view = doc->view();
    const sptr_t cursor = view->sci(SCI_GETCURRENTPOS);
    const int line = int(view->sci(SCI_LINEFROMPOSITION, cursor));
    const sptr_t startByte = m_completionPopup->anchorStartByte();
    if (line != m_completionPopup->anchorLine() || cursor < startByte) {
        m_completionPopup->hidePopup(false);
        return;
    }

    const QString prefix = completionPrefix(view, startByte, cursor);
    for (const QChar ch : prefix) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('_')) {
            m_completionPopup->hidePopup(false);
            return;
        }
    }

    const int currentVersion = doc->textVersion();
    if (currentVersion != m_lastCompletionFilterVersion) {
        m_lastCompletionFilterVersion = currentVersion;
        const bool incomplete = m_completionPopup->isIncomplete();
        int lineHeight = 18;
        m_completionPopup->updateAnchor(editorAnchorForBytePos(view, int(startByte), lineHeight), lineHeight);
        m_completionPopup->updateFilter(prefix);
        // 仅服务端标记 incomplete=true 时继续输入才重新向 LSP 发起补全请求；incomplete=false 时纯本地过滤
        if (incomplete)
            m_pendingCompletionReq = m_ctx.lsp.completion(doc, int(cursor));
    }
}

void MainWindow::dismissLspPopups(bool cancelRequests)
{
    if (cancelRequests) {
        if (m_pendingCompletionReq != 0) {
            m_ctx.lsp.cancel(m_pendingCompletionReq);
            m_pendingCompletionReq = 0;
        }
        if (m_pendingHoverReq != 0) {
            m_ctx.lsp.cancel(m_pendingHoverReq);
            m_pendingHoverReq = 0;
        }
    }
    if (m_completionPopup)
        m_completionPopup->hidePopup(cancelRequests);
    if (m_hoverPopup)
        m_hoverPopup->hidePopup(cancelRequests);
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (m_editor && watched == m_editor) {
        if (event->type() == QEvent::InputMethod) {
            // 输入法预编辑期间不弹出且立即收起浮层，避免遮挡候选窗（思路借鉴 Qt Creator）
            const auto* im = static_cast<QInputMethodEvent*>(event);
            m_imeComposing = !im->preeditString().isEmpty();
            if (m_imeComposing)
                dismissLspPopups(true);
        } else if (event->type() == QEvent::KeyPress) {
            const auto* key = static_cast<QKeyEvent*>(event);
            if (m_completionPopup && m_completionPopup->isVisible()) {
                switch (key->key()) {
                case Qt::Key_Down:
                    m_completionPopup->selectNext();
                    return true;
                case Qt::Key_Up:
                    m_completionPopup->selectPrevious();
                    return true;
                case Qt::Key_PageDown:
                    m_completionPopup->selectNextPage();
                    return true;
                case Qt::Key_PageUp:
                    m_completionPopup->selectPreviousPage();
                    return true;
                case Qt::Key_Tab:
                case Qt::Key_Return:
                case Qt::Key_Enter:
                    m_completionPopup->acceptCurrent();
                    return true;
                case Qt::Key_Escape:
                    dismissLspPopups(true);
                    return true;
                default:
                    break;
                }
            } else if (m_hoverPopup && m_hoverPopup->isVisible()) {
                if (key->key() == Qt::Key_Escape) {
                    dismissLspPopups(true);
                    return true;
                }
                if (key->key() != Qt::Key_Control && key->key() != Qt::Key_Shift && key->key() != Qt::Key_Alt &&
                    key->key() != Qt::Key_Meta) {
                    m_hoverPopup->hidePopup(false);
                }
            } else if (key->key() == Qt::Key_Escape && (m_pendingCompletionReq != 0 || m_pendingHoverReq != 0)) {
                dismissLspPopups(true);
            }
        }
    } else if (m_editor && watched == m_editor->viewport()) {
        if (event->type() == QEvent::MouseMove) {
            if (m_hoverPopup && m_hoverPopup->isVisible())
                m_hoverPopup->handleEditorMouseMove(QCursor::pos());
        } else if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::Wheel) {
            dismissLspPopups(false);
        }
    }
    return QWidget::eventFilter(watched, event);
}

void MainWindow::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::ActivationChange) {
        if (isActiveWindow())
            m_ctx.git.refresh();
        else
            dismissLspPopups(false);
    }
}

void MainWindow::moveEvent(QMoveEvent* event)
{
    QWidget::moveEvent(event);
    dismissLspPopups(false);
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    dismissLspPopups(false);
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (!m_ctx.documents.confirmModified(this)) {
        event->ignore();
        return;
    }
    saveLayout(m_ctx.session);
    QWidget::closeEvent(event);
}

void MainWindow::applyTheme(const Theme& theme)
{
    m_fileIcons->applyTheme(theme);
    m_titleBar->applyTheme(theme);
    m_sidebar->applyTheme(theme);
    m_tabBar->applyTheme(theme);
    m_breadcrumb->applyTheme(theme);
    m_notificationBar->applyTheme(theme);
    m_welcomePage->applyTheme(theme);
    if (m_emptyEditor)
        m_emptyEditor->applyTheme(theme);
    if (m_findBar)
        m_findBar->applyTheme(theme);
    if (m_lspToast)
        m_lspToast->applyTheme(theme);
    m_statusBar->applyTheme(theme);
    if (m_palette) {
        m_palette->applyTheme(theme);
        if (m_paletteMode == PaletteMode::Normal && m_palette->isOpen())
            m_palette->setItems(buildCommandPaletteItems());
    }
    if (m_settingsOverlay)
        m_settingsOverlay->applyTheme(theme);
    if (m_completionPopup)
        m_completionPopup->applyTheme(theme);
    if (m_hoverPopup)
        m_hoverPopup->applyTheme(theme);
    if (m_problemsPanel)
        m_problemsPanel->applyTheme(theme);
    updateDrawerTitleIcon(theme);
    if (m_terminal)
        m_terminal->applyTheme(theme);
    for (TaskTab& tab : m_taskTabs) {
        if (tab.view)
            tab.view->applyTheme(theme);
        updateTaskTabVisual(tab);
    }
    syncTaskUiState();
}

void MainWindow::updateDrawerTitleIcon(const Theme& theme)
{
    const QColor fg = theme.color("icon-secondary");
    const QColor hover = theme.color("fg-primary");
    m_drawerClose->setIcon(icons::make("x", fg, hover, 11));
    m_shellTabBtn->setIcon(icons::make("terminal", fg, hover, 11));
    m_taskStopBtn->setIcon(icons::make("square", theme.color("status-error"), theme.color("status-error"), 10));
    for (TaskTab& tab : m_taskTabs) {
        if (tab.closeBtn)
            tab.closeBtn->setIcon(icons::make("x", fg, hover, 10));
    }
}

} // namespace kestrel
