#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QWidget>
#include <memory>
#include <optional>

#include "core/AppContext.h"
#include "panels/TerminalLinks.h"

class QHBoxLayout;
class QLabel;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QToolButton;

namespace QWK {
class WidgetWindowAgent;
}

namespace kestrel {

class Breadcrumb;
class CommandPalette;
class CompletionPopup;
class Document;
class EditorView;
class FileEvents;
class FileIcons;
class FindBar;
struct FindOptions;
class GitPanel;
class HoverPopup;
class LspInstallToast;
class NotificationBar;
struct PaletteItem;
class ProblemsPanel;
class SearchPanel;
class Session;
class SettingsOverlay;
class Sidebar;
class StatusBar;
class TabBar;
class TerminalView;
struct Theme;
class TitleBar;
class WelcomePage;

// 主窗口（U1）：
// 无边框（QWindowKit）+ 38px 标题栏 + 水平拆分（252px 侧栏 | 垂直拆分（编辑区 + 懒加载终端抽屉））+ 24px 状态栏，
// 以及主窗口内浮层命令面板（Ctrl+K）与编辑区右上角查找栏（Ctrl+F/H）。
class MainWindow : public QWidget {
    Q_OBJECT

public:
    explicit MainWindow(const AppContext& context, QWidget* parent = nullptr);
    ~MainWindow() override;

    EditorView* editor() const;
    TitleBar* titleBar() const { return m_titleBar; }
    Sidebar* sidebar() const { return m_sidebar; }
    TabBar* tabBar() const { return m_tabBar; }
    Breadcrumb* breadcrumb() const { return m_breadcrumb; }
    StatusBar* statusBar() const { return m_statusBar; }
    CommandPalette* commandPalette() const;
    FindBar* findBar() const;
    NotificationBar* notificationBar() const { return m_notificationBar; }
    WelcomePage* welcomePage() const { return m_welcomePage; }
    FileEvents* fileEvents() const { return m_fileEvents; }
    ProblemsPanel* problemsPanel() const;
    CompletionPopup* completionPopup() const;
    HoverPopup* hoverPopup() const;
    LspInstallToast* lspInstallToast() const;
    SettingsOverlay* settingsOverlay() const;

    void saveLayout(Session& session) const;
    void restoreLayout(const Session& session);

    void showMessage(const QString& text);
    // 单实例收到外部打开请求时唤起主窗口（恢复最小化、前置窗口或已有模态框、归还编辑区焦点）。
    void activateFromExternalOpen();
    void toggleSidebar();
    bool isSidebarVisible() const;
    int sidebarWidth() const;
    // shellArgs 只在首次展开或退出后重启时传给 TerminalView::start
    void toggleTerminal(const QString& shellArgs = {});
    void showProblems();
    void closeDrawer();
    void showExplorer();
    void showSearch();
    void showGit();
    void openCommandPalette();
    void openSettings();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void moveEvent(QMoveEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    enum class PaletteMode { None, Normal, Picker, LspInstall, Tasks, BuildTasks, RecentProjects };

    struct TaskTab {
        QString taskId;
        QString label;
        QString state;
        QString commandPreview;
        QString cwd;
        quint64 runId = 0;
        quint64 terminalId = 0;
        std::optional<int> exitCode;
        QWidget* pill = nullptr;
        QWidget* dot = nullptr;
        QPushButton* button = nullptr;
        QToolButton* closeBtn = nullptr;
        TerminalView* view = nullptr;
    };

    struct PendingFileJump {
        quint64 gen = 0;
        QString fileName;
        int line = 1;
        int column = 1;
        TerminalColumnUnit columnUnit = TerminalColumnUnit::UnicodeCharacter;
        QStringList matches;
    };

    struct PendingMissingPrompt {
        QString language;
        QStringList sharedLanguages;
        QString serverName;
        bool installable = false;
        QString missingPrerequisite;
        QString detailMessage;
    };

    void setupCommands();
    EditorView* ensureEmptyEditor();
    CommandPalette* ensureCommandPalette();
    FindBar* ensureFindBar();
    LspInstallToast* ensureLspToast();
    ProblemsPanel* ensureProblemsPanel();
    CompletionPopup* ensureCompletionPopup();
    HoverPopup* ensureHoverPopup();
    SettingsOverlay* ensureSettingsOverlay();
    void wireSearchPanel(SearchPanel* search);
    void wireGitPanel(GitPanel* gitPanel);
    void onWorkspaceRootChanged(const QString& root);
    void onGitStatusChanged(quint64 gen, const QJsonObject& status);
    void openFileAtPos(const QString& path, int line, int column, TerminalColumnUnit columnUnit);
    void openFileAtLspRange(const QString& path, const QJsonObject& range);
    void onTerminalFileLink(const QString& path, int line, int column, bool fileNameOnly,
                            TerminalColumnUnit columnUnit);
    void onLspCompletionReady(quint64 req, Document* doc, int version, const QJsonObject& result);
    void onLspHoverReady(quint64 req, Document* doc, int version, const QJsonObject& result);
    void onLspDefinitionReady(quint64 req, Document* doc, int version, const QJsonArray& locations);
    void onLspStatusChanged(const QJsonObject& status);
    void onLspInstallProgress(const QJsonObject& progress);
    QList<PaletteItem> buildCommandPaletteItems();
    QList<PaletteItem> buildLspInstallItems(const QJsonArray& servers);
    QList<PaletteItem> buildRecentProjectItems();
    QList<PaletteItem> buildTaskPaletteItems(const QJsonArray& items, bool includeControls = true);
    void openLspInstallPalette();
    void openRecentProjectsPalette();
    void closeSettingsIfOpen();
    void switchToRecentProject(const QString& path);
    void openInNewWindow(const QString& path);
    void updateWindowTitle(const QString& root);
    void saveLayoutForRoot(Session& session, const QString& root) const;
    void onSessionChanged(const QStringList& keys);
    void onSessionCommitted(quint64 operation, const QString& error);
    QString commandShortcutText(const QString& cmdId) const;
    void openTaskPalette(bool triggerRefresh = true);
    void runTaskById(const QString& taskId);
    void runLastTask();
    void runBuildTask();
    void stopActiveTask();
    QSize taskTerminalGridSize() const;
    quint64 activeStoppableTaskRunId() const;
    TerminalView* activeTerminalView() const;
    void onTasksListChanged(quint64 gen, const QJsonArray& items);
    void onTaskStateChanged(const QJsonObject& state);
    void onTaskBuildSelectionRequested(quint64 gen, const QJsonArray& items);
    void onTaskMessage(const QString& text);
    TaskTab* findTaskTab(const QString& taskId);
    const TaskTab* findTaskTab(const QString& taskId) const;
    TaskTab& ensureTaskTab(const QString& taskId, const QString& label);
    void activateTaskTab(const QString& taskId, bool focusView);
    void activateShellTab(bool startIfNeeded, const QString& shellArgs = {});
    void closeTaskTab(const QString& taskId);
    void clearAllTaskTabs();
    void showTerminalDrawer();
    void updateTaskTabVisual(TaskTab& tab);
    void updateTerminalTabSelection();
    void syncTaskUiState();
    void startLspInstall(const QString& language);
    void specifyLspPath(const QString& language);
    void openLspLog();
    bool isInstallPromptDismissed(const QString& language) const;
    void dismissInstallPromptForever(const QString& language);
    void removePendingMissingPrompt(const QString& language);
    void showNextPendingMissingPrompt();
    QString serverNameForLanguage(const QString& language) const;
    QStringList sharedLspLanguages(const QString& language, const QJsonObject& payload = {});
    void removePendingMissingPrompts(const QStringList& languages);
    void applyCompletionItem(Document* doc, int baseVersion, const QJsonObject& item);
    void syncCompletionOnDocumentChange(Document* doc);
    void dismissLspPopups(bool cancelRequests);
    QPoint editorAnchorForBytePos(EditorView* view, int bytePos, int& lineHeight) const;
    void onDocumentOpened(Document* doc, int index);
    void onDocumentClosed(Document* doc);
    void onCurrentDocumentChanged(Document* doc);
    Document* documentById(quint64 id) const;
    void updateDocumentTab(Document* doc);
    void syncStatusBar(Document* doc);
    void syncNotificationBar(Document* doc);
    void switchDocument(int delta);
    void closeDocument(Document* doc);
    FindOptions findOptions() const;
    void updateFindHighlights();
    void applyTheme(const Theme& theme);
    void updateDrawerTitleIcon(const Theme& theme);

    AppContext m_ctx;
    std::unique_ptr<FileIcons> m_fileIcons;
    QWK::WidgetWindowAgent* m_windowAgent = nullptr;
    TitleBar* m_titleBar = nullptr;
    QSplitter* m_hSplitter = nullptr;
    Sidebar* m_sidebar = nullptr;
    QSplitter* m_vSplitter = nullptr;
    TabBar* m_tabBar = nullptr;
    Breadcrumb* m_breadcrumb = nullptr;
    NotificationBar* m_notificationBar = nullptr;
    QWidget* m_editorHost = nullptr;
    QStackedWidget* m_editorStack = nullptr;
    WelcomePage* m_welcomePage = nullptr;
    EditorView* m_emptyEditor = nullptr;
    EditorView* m_editor = nullptr;
    FindBar* m_findBar = nullptr;
    LspInstallToast* m_lspToast = nullptr;
    QWidget* m_drawer = nullptr;
    QPushButton* m_terminalTabBtn = nullptr;
    QPushButton* m_problemsTabBtn = nullptr;
    QToolButton* m_drawerClose = nullptr;
    QStackedWidget* m_drawerStack = nullptr;
    QWidget* m_terminalHost = nullptr;
    QWidget* m_terminalTabsBar = nullptr;
    QHBoxLayout* m_terminalTabsLayout = nullptr;
    QWidget* m_shellTabPill = nullptr;
    QPushButton* m_shellTabBtn = nullptr;
    QPushButton* m_taskStopBtn = nullptr;
    QStackedWidget* m_terminalStack = nullptr;
    TerminalView* m_terminal = nullptr; // 首次展开才创建，不在启动时产生子进程。
    QList<TaskTab> m_taskTabs;
    QString m_activeTaskId;
    QJsonArray m_cachedTasks;
    bool m_openTaskPaletteOnFallback = false;
    ProblemsPanel* m_problemsPanel = nullptr;
    StatusBar* m_statusBar = nullptr;
    CommandPalette* m_palette = nullptr;
    SettingsOverlay* m_settingsOverlay = nullptr;
    CompletionPopup* m_completionPopup = nullptr;
    HoverPopup* m_hoverPopup = nullptr;
    FileEvents* m_fileEvents = nullptr;

    QSet<quint64> m_externalChangedDocs;
    QSet<QString> m_promptedMissingLanguages;
    QSet<QString> m_pendingDismissedLanguages;
    QHash<quint64, QString> m_pendingDismissOps;
    QSet<QString> m_installingLanguages;
    QSet<QString> m_userInitiatedInstalls;
    QSet<QString> m_toastHiddenByUser;
    QList<PendingMissingPrompt> m_pendingMissingPrompts;
    QHash<QString, QJsonObject> m_lastInstallProgress;
    QHash<QString, QStringList> m_sharedLspLanguages;
    QString m_lastLspStatusLanguage;
    PaletteMode m_paletteMode = PaletteMode::None;
    QJsonArray m_lastSearchExclude;
    QJsonArray m_lastFilesExclude;
    QPointer<Document> m_notifiedDoc;
    PendingFileJump m_pendingJump;
    quint64 m_pendingCompletionReq = 0;
    quint64 m_pendingHoverReq = 0;
    QPointer<Document> m_lastHoverDoc;
    int m_lastHoverBytePos = -1;
    int m_lastCompletionFilterVersion = -1;
    bool m_imeComposing = false;
    bool m_layoutReady = false;
    QString m_layoutRoot;
    int m_sidebarWidth = 252;
    int m_drawerHeight = 194;
};

} // namespace kestrel
