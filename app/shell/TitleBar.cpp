#include "shell/TitleBar.h"

#include <QAction>
#include <QDir>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QStyle>
#include <QToolButton>

#include "shell/PopoverShadow.h"
#include "shell/ThemeMenu.h"
#include "theme/Icons.h"
#include "theme/ThemeManager.h"

namespace kestrel {

namespace {

QToolButton* makeIconButton(QWidget* parent, const char* objectName, int width, int height, int iconSize)
{
    auto* b = new QToolButton(parent);
    b->setObjectName(objectName);
    b->setAutoRaise(true);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    b->setFixedSize(width, height);
    b->setIconSize({iconSize, iconSize});
    return b;
}

// QPushButton::sizeHint 会忽略内部子布局，导致内置 QLabel/图标被压扁；按子布局精确回传宽度。
class LayoutButton : public QPushButton {
public:
    explicit LayoutButton(QWidget* parent)
        : QPushButton(parent)
    {
    }

    QSize sizeHint() const override
    {
        QSize s = layout() ? layout()->sizeHint() : QPushButton::sizeHint();
        if (maximumWidth() < QWIDGETSIZE_MAX)
            s.setWidth(std::min(s.width(), maximumWidth()));
        return {s.width(), std::max(s.height(), minimumHeight())};
    }

    QSize minimumSizeHint() const override
    {
        QSize s = layout() ? layout()->minimumSize() : QPushButton::minimumSizeHint();
        if (maximumWidth() < QWIDGETSIZE_MAX)
            s.setWidth(std::min(s.width(), maximumWidth()));
        return {s.width(), std::max(s.height(), minimumHeight())};
    }
};

} // namespace

TitleBar::TitleBar(QWidget* window, ThemeManager& themes, QList<QAction*> themeActions)
    : QWidget(window)
    , m_window(window)
{
    setObjectName("TitleBar");
    setAttribute(Qt::WA_StyledBackground);
    setFixedHeight(38);

    // 左侧：22×22 品牌箭头徽标 + 可点击工作区按钮（Phase 2 再加 Git 分支标签）
    auto* leftWrap = new QWidget(this);
    leftWrap->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* leftLayout = new QHBoxLayout(leftWrap);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(6);

    m_brand = new QLabel(leftWrap);
    m_brand->setObjectName("BrandMark");
    m_brand->setAlignment(Qt::AlignCenter);
    m_brand->setFixedSize(22, 22);
    m_brand->setToolTip(QStringLiteral("Kestrel"));

    m_workspaceButton = new LayoutButton(leftWrap);
    m_workspaceButton->setObjectName("WorkspaceButton");
    m_workspaceButton->setFlat(true);
    m_workspaceButton->setFocusPolicy(Qt::NoFocus);
    m_workspaceButton->setCursor(Qt::PointingHandCursor);
    m_workspaceButton->setFixedHeight(26);
    m_workspaceButton->setMaximumWidth(240);
    m_workspaceButton->setToolTip(QStringLiteral("打开文件夹切换工作区"));

    auto* wsLayout = new QHBoxLayout(m_workspaceButton);
    wsLayout->setContentsMargins(8, 0, 8, 0);
    wsLayout->setSpacing(6);
    m_workspaceLabel = new QLabel(QStringLiteral("Kestrel"), m_workspaceButton);
    m_workspaceLabel->setObjectName("WorkspaceName");
    m_workspaceLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_workspaceChevron = new QLabel(m_workspaceButton);
    m_workspaceChevron->setAttribute(Qt::WA_TransparentForMouseEvents);
    wsLayout->addWidget(m_workspaceLabel);
    wsLayout->addWidget(m_workspaceChevron);
    connect(m_workspaceButton, &QPushButton::clicked, this, &TitleBar::openFolderRequested);

    leftLayout->addWidget(m_brand);
    leftLayout->addWidget(m_workspaceButton);
    leftLayout->addStretch();

    // 中央：shadcn Command 触发条（固定水平居中，260–420px，随窗口宽度平滑伸缩）
    m_commandTrigger = new QPushButton(this);
    m_commandTrigger->setObjectName("CommandTrigger");
    m_commandTrigger->setFocusPolicy(Qt::NoFocus);
    m_commandTrigger->setCursor(Qt::PointingHandCursor);
    m_commandTrigger->setFixedHeight(26);
    m_commandTrigger->setMinimumWidth(260);
    m_commandTrigger->setMaximumWidth(420);
    m_commandTrigger->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto* cmdLayout = new QHBoxLayout(m_commandTrigger);
    cmdLayout->setContentsMargins(10, 0, 8, 0);
    cmdLayout->setSpacing(7);

    m_commandIcon = new QLabel(m_commandTrigger);
    m_commandIcon->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* cmdText = new QLabel(QStringLiteral("搜索文件、命令…"), m_commandTrigger);
    cmdText->setObjectName("CommandTriggerText");
    cmdText->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* cmdKbd = new QLabel(QStringLiteral("Ctrl K"), m_commandTrigger);
    cmdKbd->setObjectName("KbdChip");
    cmdKbd->setAlignment(Qt::AlignCenter);
    cmdKbd->setFixedHeight(18);
    cmdKbd->setAttribute(Qt::WA_TransparentForMouseEvents);

    cmdLayout->addWidget(m_commandIcon);
    cmdLayout->addWidget(cmdText, 1);
    cmdLayout->addWidget(cmdKbd);
    connect(m_commandTrigger, &QPushButton::clicked, this, &TitleBar::commandPaletteRequested);

    // 右侧（顺序对齐原型）：侧栏、终端、主题选择胶囊、明暗切换 | 系统窗口按钮
    auto* rightWrap = new QWidget(this);
    rightWrap->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* rightLayout = new QHBoxLayout(rightWrap);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(3);
    rightLayout->addStretch();

    m_sidebarButton = makeIconButton(rightWrap, "TitleIconButton", 26, 26, 14);
    m_sidebarButton->setCheckable(true);
    m_sidebarButton->setChecked(true);
    m_sidebarButton->setToolTip(QStringLiteral("收起 / 展开侧边栏（Ctrl+B）"));
    connect(m_sidebarButton, &QToolButton::clicked, this, &TitleBar::sidebarToggleRequested);

    m_terminalButton = makeIconButton(rightWrap, "TitleIconButton", 26, 26, 14);
    m_terminalButton->setCheckable(true);
    m_terminalButton->setChecked(false);
    m_terminalButton->setToolTip(QStringLiteral("显示 / 隐藏终端（Ctrl+T）"));
    connect(m_terminalButton, &QToolButton::clicked, this, &TitleBar::terminalToggleRequested);

    m_themeButton = new LayoutButton(rightWrap);
    m_themeButton->setObjectName("ThemeTrigger");
    m_themeButton->setProperty("open", false);
    m_themeButton->setFocusPolicy(Qt::NoFocus);
    m_themeButton->setCursor(Qt::PointingHandCursor);
    m_themeButton->setFixedHeight(24);
    m_themeButton->setToolTip(QStringLiteral("切换编辑器主题（Alt+T 轮换）"));

    auto* themeLayout = new QHBoxLayout(m_themeButton);
    themeLayout->setContentsMargins(9, 0, 8, 0);
    themeLayout->setSpacing(6);
    m_themeDot = new QLabel(m_themeButton);
    m_themeDot->setFixedSize(12, 12);
    m_themeDot->setAlignment(Qt::AlignCenter);
    m_themeDot->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_themeName = new QLabel(m_themeButton);
    m_themeName->setObjectName("ThemeTriggerLabel");
    m_themeName->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_themeChevron = new QLabel(m_themeButton);
    m_themeChevron->setAttribute(Qt::WA_TransparentForMouseEvents);
    themeLayout->addWidget(m_themeDot);
    themeLayout->addWidget(m_themeName);
    themeLayout->addWidget(m_themeChevron);

    m_themeMenu = new ThemeMenu(themes, themeActions, this);
    connect(m_themeButton, &QPushButton::clicked, this, &TitleBar::popupThemeMenu);
    connect(m_themeMenu, &QMenu::aboutToHide, this, [this] {
        m_themeButton->setProperty("open", false);
        m_themeButton->style()->unpolish(m_themeButton);
        m_themeButton->style()->polish(m_themeButton);
    });

    m_modeButton = makeIconButton(rightWrap, "TitleIconButton", 26, 26, 14);
    if (themeActions.size() > 1 && themeActions[1])
        connect(m_modeButton, &QToolButton::clicked, themeActions[1], &QAction::trigger);

    auto* winSep = new QFrame(rightWrap);
    winSep->setObjectName("WinSeparator");
    winSep->setFixedSize(1, 14);

    m_min = makeIconButton(rightWrap, "WinButton", 28, 26, 11);
    m_max = makeIconButton(rightWrap, "WinButton", 28, 26, 10);
    m_close = makeIconButton(rightWrap, "WinClose", 28, 26, 13);

    rightLayout->addWidget(m_sidebarButton);
    rightLayout->addWidget(m_terminalButton);
    rightLayout->addWidget(m_themeButton);
    rightLayout->addWidget(m_modeButton);
    rightLayout->addSpacing(3);
    rightLayout->addWidget(winSep);
    rightLayout->addSpacing(3);
    rightLayout->addWidget(m_min);
    rightLayout->addWidget(m_max);
    rightLayout->addWidget(m_close);

    // 三列等比 stretch=1，中央命令入口在 [260, 420] 内自由拉伸并保持绝对居中
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(12, 0, 8, 0);
    layout->setSpacing(12);
    layout->addWidget(leftWrap, 1);
    layout->addWidget(m_commandTrigger, 1);
    layout->addWidget(rightWrap, 1);

    connect(m_min, &QToolButton::clicked, m_window, &QWidget::showMinimized);
    connect(m_max, &QToolButton::clicked, this,
            [this] { m_window->isMaximized() ? m_window->showNormal() : m_window->showMaximized(); });
    connect(m_close, &QToolButton::clicked, m_window, &QWidget::close);

    m_window->installEventFilter(this);
    applyTheme(themes.current());
}

QList<QWidget*> TitleBar::interactiveWidgets() const
{
    return {m_workspaceButton, m_commandTrigger, m_sidebarButton, m_terminalButton, m_themeButton, m_modeButton};
}

QWidget* TitleBar::commandTrigger() const
{
    return m_commandTrigger;
}

void TitleBar::setWorkspaceName(const QString& name, const QString& fullPath)
{
    m_workspaceLabel->setText(name.isEmpty() ? QStringLiteral("Kestrel") : name);
    m_workspaceButton->setToolTip(fullPath.isEmpty() ? QStringLiteral("打开文件夹切换工作区")
                                                     : QDir::toNativeSeparators(fullPath));
    m_workspaceButton->updateGeometry();
}

void TitleBar::setSidebarChecked(bool visible)
{
    m_sidebarButton->setChecked(visible);
}

void TitleBar::setTerminalChecked(bool visible)
{
    m_terminalButton->setChecked(visible);
}

void TitleBar::applyTheme(const Theme& theme)
{
    m_icon = theme.color("icon-secondary");
    m_iconHover = theme.color("fg-primary");
    m_muted = theme.color("fg-muted");

    m_brand->setPixmap(icons::pixmap("arrow-up-right", theme.color("accent-fg"), 11));
    m_workspaceChevron->setPixmap(icons::pixmap("chevron-down", m_muted, 11));
    m_commandIcon->setPixmap(icons::pixmap("search", m_muted, 11));

    m_themeDot->setPixmap(icons::swatch(theme, 12).pixmap(QSize(12, 12), devicePixelRatio()));
    m_themeName->setText(theme.name);
    m_themeChevron->setPixmap(icons::pixmap("chevron-down", m_muted, 11));
    m_themeButton->updateGeometry();

    m_sidebarButton->setIcon(icons::make("panel-left", m_icon, m_iconHover, 14));
    m_terminalButton->setIcon(icons::make("panel-bottom", m_icon, m_iconHover, 14));
    m_modeButton->setIcon(icons::make(theme.dark ? "sun" : "moon", m_icon, m_iconHover, 14));
    m_modeButton->setToolTip(theme.dark ? QStringLiteral("切换到亮色主题") : QStringLiteral("切换到深色主题"));
    m_min->setIcon(icons::make("minus", m_icon, m_iconHover, 11));
    m_close->setIcon(icons::make("x", m_icon, Qt::white, 13));
    updateMaxIcon();
}

bool TitleBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_window && event->type() == QEvent::WindowStateChange)
        updateMaxIcon();
    return QWidget::eventFilter(watched, event);
}

void TitleBar::updateMaxIcon()
{
    m_max->setIcon(icons::make(m_window->isMaximized() ? "copy" : "square", m_icon, m_iconHover, 10));
}

void TitleBar::popupThemeMenu()
{
    m_themeButton->setProperty("open", true);
    m_themeButton->style()->unpolish(m_themeButton);
    m_themeButton->style()->polish(m_themeButton);

    // 右缘对齐主题按钮正下方 4px，抵消外层预渲染阴影边距（kShadowLeft / kShadowTop）
    constexpr int kThemeCardWidth = 306;
    const int x = m_themeButton->width() - kThemeCardWidth - kShadowLeft;
    const int y = m_themeButton->height() + 4 - kShadowTop;
    m_themeMenu->popup(m_themeButton->mapToGlobal(QPoint(x, y)));
}

} // namespace kestrel
