#include "shell/WelcomePage.h"

#include <QEvent>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayoutItem>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QShowEvent>
#include <QToolButton>
#include <QVBoxLayout>

#include "core/Commands.h"
#include "core/Workspace.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

struct WelcomeCommandSpec {
    const char* id;
    const char* label;
    const char* icon;
};

constexpr WelcomeCommandSpec kSpecs[] = {
    {"palette.show", "命令面板", "search"},
    {"workspace.openRecent", "打开最近项目", "folder-open"},
    {"file.open", "打开文件", "file"},
    {"tasks.show", "运行任务", "terminal"},
    {"view.showSearch", "项目搜索", "search"},
    {"view.toggleTerminal", "显示 / 隐藏终端", "panel-bottom"},
    {"view.toggleSidebar", "收起 / 展开侧栏", "panel-left"},
    {"theme.cycle", "轮换主题", "sun"},
    {"settings.open", "打开设置", "file-json"},
};

// 路径过长时按当前宽度中间省略，完整路径由整行 tooltip 提供；使用标准 QLabel 以继承全部主题样式。
class ElidedPathLabel : public QLabel {
public:
    explicit ElidedPathLabel(QString fullText, QWidget* parent = nullptr)
        : QLabel(parent)
        , m_fullText(std::move(fullText))
    {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        setMinimumWidth(0);
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        updateElided();
    }

    void changeEvent(QEvent* event) override
    {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange)
            updateElided();
    }

private:
    void updateElided()
    {
        const int avail = contentsRect().width();
        setText(avail > 0 ? fontMetrics().elidedText(m_fullText, Qt::ElideMiddle, avail) : m_fullText);
    }

    QString m_fullText;
};

} // namespace

QString WelcomePage::folderDisplayName(const QString& path)
{
    const QString name = QFileInfo(path).fileName();
    return name.isEmpty() ? path : name;
}

WelcomePage::WelcomePage(const Theme& theme, Commands& commands, Workspace& workspace, QWidget* parent)
    : QWidget(parent)
    , m_commands(commands)
    , m_workspace(workspace)
    , m_theme(theme)
{
    setObjectName("WelcomePage");
    setAttribute(Qt::WA_StyledBackground);
    setFocusPolicy(Qt::ClickFocus);

    auto* scroll = new QScrollArea(this);
    scroll->setObjectName("WelcomeScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* scrollContent = new QWidget(scroll);
    scrollContent->setObjectName("WelcomeScrollContent");
    auto* centerWrap = new QWidget(scrollContent);
    auto* heroLayout = new QHBoxLayout(centerWrap);
    heroLayout->setContentsMargins(24, 24, 24, 24);
    heroLayout->setSpacing(36);
    heroLayout->setAlignment(Qt::AlignCenter);

    // 左侧：品牌 Logo、名称、版本与“打开文件夹”主按钮
    auto* leftCol = new QWidget(centerWrap);
    auto* leftLayout = new QVBoxLayout(leftCol);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(8);
    leftLayout->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);

    m_logo = new QLabel(leftCol);
    m_logo->setObjectName("WelcomeLogo");
    m_logo->setFixedSize(56, 56);
    m_logo->setAlignment(Qt::AlignCenter);

    auto* titleRow = new QHBoxLayout;
    titleRow->setContentsMargins(0, 4, 0, 0);
    titleRow->setSpacing(8);
    auto* title = new QLabel(QStringLiteral("Kestrel"), leftCol);
    title->setObjectName("WelcomeTitle");
    auto* ver = new QLabel(QStringLiteral("v%1").arg(KESTREL_VERSION), leftCol);
    ver->setObjectName("WelcomeVersion");
    ver->setFixedHeight(20);
    ver->setAlignment(Qt::AlignCenter);
    titleRow->addWidget(title);
    titleRow->addWidget(ver, 0, Qt::AlignVCenter);
    titleRow->addStretch();

    auto* subtitle = new QLabel(QStringLiteral("轻量级原生代码编辑器"), leftCol);
    subtitle->setObjectName("WelcomeSubtitle");

    m_openFolderBtn = new QPushButton(QStringLiteral(" 打开文件夹"), leftCol);
    m_openFolderBtn->setObjectName("PrimaryButton");
    m_openFolderBtn->setCursor(Qt::PointingHandCursor);
    m_openFolderBtn->setFocusPolicy(Qt::NoFocus);
    m_openFolderBtn->setFixedHeight(32);
    m_openFolderBtn->setMinimumWidth(144);
    m_openFolderBtn->setIconSize({14, 14});
    connect(m_openFolderBtn, &QPushButton::clicked, this,
            [this] { m_commands.run(QStringLiteral("file.openFolder")); });

    leftLayout->addWidget(m_logo);
    leftLayout->addLayout(titleRow);
    leftLayout->addWidget(subtitle);
    leftLayout->addSpacing(8);
    leftLayout->addWidget(m_openFolderBtn, 0, Qt::AlignLeft);

    auto* divider = new QFrame(centerWrap);
    divider->setObjectName("WelcomeDivider");
    divider->setFixedWidth(1);
    divider->setMinimumHeight(224);
    divider->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);

    // 右侧：最近项目（非空时显示在常用命令上方）+ 常用命令与快捷键清单
    auto* rightCol = new QWidget(centerWrap);
    rightCol->setFixedWidth(360);
    auto* rightLayout = new QVBoxLayout(rightCol);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(2);
    rightLayout->setAlignment(Qt::AlignVCenter);

    m_recentSection = new QWidget(rightCol);
    m_recentSection->setObjectName("WelcomeRecentSection");
    auto* recentSecLayout = new QVBoxLayout(m_recentSection);
    recentSecLayout->setContentsMargins(0, 0, 0, 12);
    recentSecLayout->setSpacing(2);

    auto* recentTitle = new QLabel(QStringLiteral("最近项目"), m_recentSection);
    recentTitle->setObjectName("WelcomeSectionLabel");
    recentSecLayout->addWidget(recentTitle);
    recentSecLayout->addSpacing(4);

    m_recentLayout = new QVBoxLayout;
    m_recentLayout->setContentsMargins(0, 0, 0, 0);
    m_recentLayout->setSpacing(2);
    recentSecLayout->addLayout(m_recentLayout);
    m_recentSection->hide();
    rightLayout->addWidget(m_recentSection);

    auto* secTitle = new QLabel(QStringLiteral("常用命令"), rightCol);
    secTitle->setObjectName("WelcomeSectionLabel");
    rightLayout->addWidget(secTitle);
    rightLayout->addSpacing(4);

    for (const WelcomeCommandSpec& spec : kSpecs) {
        const QString cmdId = QString::fromLatin1(spec.id);
        auto* rowBtn = new QPushButton(rightCol);
        rowBtn->setObjectName("WelcomeCmdRow");
        rowBtn->setCursor(Qt::PointingHandCursor);
        rowBtn->setFocusPolicy(Qt::NoFocus);
        rowBtn->setFixedHeight(30);

        auto* rowLayout = new QHBoxLayout(rowBtn);
        rowLayout->setContentsMargins(8, 0, 8, 0);
        rowLayout->setSpacing(8);

        auto* iconLbl = new QLabel(rowBtn);
        iconLbl->setFixedSize(14, 14);
        iconLbl->setAlignment(Qt::AlignCenter);
        iconLbl->setAttribute(Qt::WA_TransparentForMouseEvents);

        auto* textLbl = new QLabel(QString::fromUtf8(spec.label), rowBtn);
        textLbl->setObjectName("WelcomeCmdLabel");
        textLbl->setAttribute(Qt::WA_TransparentForMouseEvents);

        auto* kbd = new QLabel(rowBtn);
        kbd->setObjectName("KbdChip");
        kbd->setAlignment(Qt::AlignCenter);
        kbd->setFixedHeight(18);
        kbd->setAttribute(Qt::WA_TransparentForMouseEvents);

        rowLayout->addWidget(iconLbl);
        rowLayout->addWidget(textLbl, 1);
        rowLayout->addWidget(kbd);

        connect(rowBtn, &QPushButton::clicked, this, [this, cmdId] { m_commands.run(cmdId); });
        rightLayout->addWidget(rowBtn);
        m_rows.append({cmdId, spec.icon, iconLbl, kbd});
    }

    heroLayout->addWidget(leftCol);
    heroLayout->addWidget(divider);
    heroLayout->addWidget(rightCol);

    auto* contentLayout = new QVBoxLayout(scrollContent);
    contentLayout->setContentsMargins(0, 0, 0, 0);
    contentLayout->addStretch(1);
    contentLayout->addWidget(centerWrap, 0, Qt::AlignHCenter);
    contentLayout->addStretch(1);
    scroll->setWidget(scrollContent);

    auto* outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->addWidget(scroll);

    applyTheme(theme);
    refreshShortcuts();
    refreshRecent();
}

void WelcomePage::applyTheme(const Theme& theme)
{
    m_theme = theme;
    m_logo->setPixmap(icons::pixmap("arrow-up-right", theme.color("accent-fg"), 28));
    const QColor btnFg = theme.color("accent-fg");
    m_openFolderBtn->setIcon(icons::make("folder", btnFg, btnFg, 14));
    const QColor iconFg = theme.color("icon-secondary");
    for (const CommandRow& row : m_rows)
        row.iconLabel->setPixmap(icons::pixmap(row.iconName, iconFg, 13));
    const QPixmap folderPm = icons::pixmap("folder", iconFg, 13);
    for (QLabel* iconLbl : m_recentIcons)
        iconLbl->setPixmap(folderPm);
    const QIcon newWinIcon = icons::make("arrow-up-right", iconFg, theme.color("fg-primary"), 13);
    for (QToolButton* btn : m_recentNewWinButtons)
        btn->setIcon(newWinIcon);
}

void WelcomePage::refreshShortcuts()
{
    const auto& cmds = m_commands.all();
    for (const CommandRow& row : m_rows) {
        QString keyText;
        for (const Command& c : cmds) {
            if (c.id == row.id) {
                keyText = c.key.toString(QKeySequence::NativeText);
                keyText.replace(QLatin1Char('+'), QLatin1Char(' '));
                break;
            }
        }
        row.shortcutChip->setText(keyText);
        row.shortcutChip->setVisible(!keyText.isEmpty());
    }
}

void WelcomePage::refreshRecent()
{
    while (QLayoutItem* item = m_recentLayout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    m_recentIcons.clear();
    m_recentNewWinButtons.clear();

    const QString currentRoot = m_workspace.root();
    const QStringList allRecent = m_workspace.recent();
    QStringList visiblePaths;
    visiblePaths.reserve(allRecent.size());
    for (const QString& path : allRecent) {
        if (!currentRoot.isEmpty() && path.compare(currentRoot, Qt::CaseInsensitive) == 0)
            continue;
        visiblePaths.append(path);
    }

    if (visiblePaths.isEmpty()) {
        m_recentSection->hide();
        return;
    }

    const QColor iconFg = m_theme.color("icon-secondary");
    const QPixmap folderPm = icons::pixmap("folder", iconFg, 13);
    const QIcon newWinIcon = icons::make("arrow-up-right", iconFg, m_theme.color("fg-primary"), 13);
    for (const QString& path : visiblePaths) {
        auto* rowWrap = new QWidget(m_recentSection);
        auto* wrapLayout = new QHBoxLayout(rowWrap);
        wrapLayout->setContentsMargins(0, 0, 0, 0);
        wrapLayout->setSpacing(4);

        auto* rowBtn = new QPushButton(rowWrap);
        rowBtn->setObjectName("WelcomeRecentRow");
        rowBtn->setProperty("recentPath", path);
        rowBtn->setCursor(Qt::PointingHandCursor);
        rowBtn->setFocusPolicy(Qt::TabFocus);
        rowBtn->setFixedHeight(28);
        rowBtn->setToolTip(path);

        auto* rowLayout = new QHBoxLayout(rowBtn);
        rowLayout->setContentsMargins(8, 0, 8, 0);
        rowLayout->setSpacing(8);

        auto* iconLbl = new QLabel(rowBtn);
        iconLbl->setFixedSize(14, 14);
        iconLbl->setAlignment(Qt::AlignCenter);
        iconLbl->setPixmap(folderPm);
        iconLbl->setAttribute(Qt::WA_TransparentForMouseEvents);

        auto* nameLbl = new QLabel(folderDisplayName(path), rowBtn);
        nameLbl->setObjectName("WelcomeRecentName");
        nameLbl->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
        nameLbl->setAttribute(Qt::WA_TransparentForMouseEvents);

        auto* pathLbl = new ElidedPathLabel(path, rowBtn);
        pathLbl->setObjectName("WelcomeRecentPath");
        pathLbl->setAttribute(Qt::WA_TransparentForMouseEvents);

        rowLayout->addWidget(iconLbl);
        rowLayout->addWidget(nameLbl);
        rowLayout->addWidget(pathLbl, 1);

        auto* newWinBtn = new QToolButton(rowWrap);
        newWinBtn->setObjectName("WelcomeRecentNewWindowBtn");
        newWinBtn->setProperty("recentPath", path);
        newWinBtn->setAutoRaise(true);
        newWinBtn->setCursor(Qt::PointingHandCursor);
        newWinBtn->setFocusPolicy(Qt::TabFocus);
        newWinBtn->setFixedSize(26, 28);
        newWinBtn->setIconSize({13, 13});
        newWinBtn->setIcon(newWinIcon);
        newWinBtn->setToolTip(QStringLiteral("在新窗口中打开"));

        // 选中时原样传递 recent() 的路径，不从省略后的展示文案反解路径。
        connect(rowBtn, &QPushButton::clicked, this, [this, path] { emit recentProjectRequested(path); });
        connect(newWinBtn, &QToolButton::clicked, this, [this, path] { emit recentProjectNewWindowRequested(path); });

        wrapLayout->addWidget(rowBtn, 1);
        wrapLayout->addWidget(newWinBtn);
        m_recentLayout->addWidget(rowWrap);
        m_recentIcons.append(iconLbl);
        m_recentNewWinButtons.append(newWinBtn);
    }
    m_recentSection->show();
}

void WelcomePage::showEvent(QShowEvent* event)
{
    refreshShortcuts();
    refreshRecent();
    QWidget::showEvent(event);
}

} // namespace kestrel
