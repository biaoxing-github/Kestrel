#include "shell/ThemeMenu.h"

#include <QAction>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QShowEvent>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QWidgetAction>

#include "shell/PopoverShadow.h"
#include "theme/Icons.h"
#include "theme/ThemeManager.h"

namespace kestrel {

namespace {

// 承载 306px 主题浮层卡片并在透明外边距中绘制预渲染 9-slice 软阴影。
class PopoverShadowHost : public QWidget {
public:
    PopoverShadowHost(QWidget* card, bool dark)
        : m_card(card)
        , m_dark(dark)
    {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(kShadowLeft, kShadowTop, kShadowRight, kShadowBottom);
        layout->setSpacing(0);
        layout->addWidget(card);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        drawPopoverShadow(p, m_card->geometry(), 8, m_dark);
    }

private:
    QWidget* m_card;
    bool m_dark;
};

} // namespace

ThemeMenu::ThemeMenu(ThemeManager& themes, QList<QAction*> extraActions, QWidget* parent)
    : QMenu(parent)
    , m_themes(themes)
    , m_extra(std::move(extraActions))
{
    setObjectName("ThemeMenu");
    // 无系统阴影 + 透明背景，圆角与 1px border-strong 描边由样式表绘制
    setWindowFlags(windowFlags() | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground);
    connect(this, &QMenu::aboutToShow, this, &ThemeMenu::rebuild);
}

void ThemeMenu::showEvent(QShowEvent* event)
{
    QMenu::showEvent(event);
    // Qt 6.8 的 QWindows11Style 会在 polish 时给 QMenu 挂载 QGraphicsDropShadowEffect（忽略 NoDropShadowWindowHint），
    // 与 PopoverShadowHost 的 9-slice 软阴影叠加产生右/下暗带，展示前清除以保持单一 9-slice 阴影。
    if (graphicsEffect())
        setGraphicsEffect(nullptr);
}

void ThemeMenu::rebuild()
{
    clear();
    m_contentAction = new QWidgetAction(this);

    const Theme& current = m_themes.current();
    auto* root = new QWidget;
    root->setObjectName("ThemePopover");
    root->setAttribute(Qt::WA_StyledBackground);
    root->setFixedWidth(306);

    auto* rootLayout = new QVBoxLayout(root);
    // 预留 1px 边距，保证底部操作栏不覆盖 #ThemePopover 的 1px border-strong 外框
    rootLayout->setContentsMargins(1, 1, 1, 1);
    rootLayout->setSpacing(0);

    // 滚动主题分组区
    auto* scroll = new QScrollArea(root);
    scroll->setObjectName("ThemePopScroll");
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* body = new QWidget(scroll);
    body->setObjectName("ThemePopBody");
    auto* bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->setSpacing(0);

    const QPixmap checkPm = icons::pixmap("check", current.color("fg-primary"), 13);
    bool hasSection = false;

    auto addSection = [&](const QString& title, const QString& subtitle, auto pred) {
        QList<Theme> groupThemes;
        for (const Theme& t : m_themes.themes()) {
            if (pred(t))
                groupThemes.append(t);
        }
        if (groupThemes.isEmpty())
            return;

        if (hasSection) {
            auto* sep = new QFrame(body);
            sep->setObjectName("ThemeSectionDivider");
            sep->setFixedHeight(1);
            bodyLayout->addWidget(sep);
        }
        hasSection = true;

        auto* section = new QWidget(body);
        auto* secLayout = new QVBoxLayout(section);
        secLayout->setContentsMargins(6, 5, 6, 5);
        secLayout->setSpacing(1);

        auto* hdr = new QWidget(section);
        auto* hdrLayout = new QHBoxLayout(hdr);
        hdrLayout->setContentsMargins(8, 3, 8, 4);
        hdrLayout->setSpacing(4);
        auto* titleLbl = new QLabel(title, hdr);
        titleLbl->setObjectName("ThemeGroupTitle");
        auto* countLbl = new QLabel(QString::number(groupThemes.size()), hdr);
        countLbl->setObjectName("ThemeGroupCount");
        hdrLayout->addWidget(titleLbl);
        hdrLayout->addStretch();
        hdrLayout->addWidget(countLbl);
        secLayout->addWidget(hdr);

        for (const Theme& t : groupThemes) {
            const bool active = t.id == current.id;
            auto* row = new QPushButton(section);
            row->setObjectName("ThemeOption");
            row->setProperty("active", active);
            row->setCursor(Qt::PointingHandCursor);
            row->setFocusPolicy(Qt::NoFocus);
            row->setFixedHeight(40);

            auto* rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(8, 4, 8, 4);
            rowLayout->setSpacing(9);

            auto* swatch = new QLabel(row);
            swatch->setPixmap(icons::swatchStack(t));
            swatch->setAttribute(Qt::WA_TransparentForMouseEvents);

            auto* textCol = new QVBoxLayout;
            textCol->setContentsMargins(0, 0, 0, 0);
            textCol->setSpacing(1);
            auto* nameLbl = new QLabel(t.name, row);
            nameLbl->setObjectName("ThemeOptName");
            nameLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
            auto* descLbl = new QLabel(subtitle, row);
            descLbl->setObjectName("ThemeOptDesc");
            descLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
            textCol->addWidget(nameLbl);
            textCol->addWidget(descLbl);

            auto* checkLbl = new QLabel(row);
            checkLbl->setFixedSize(14, 14);
            checkLbl->setAlignment(Qt::AlignCenter);
            checkLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
            if (active)
                checkLbl->setPixmap(checkPm);

            rowLayout->addWidget(swatch);
            rowLayout->addLayout(textCol, 1);
            rowLayout->addWidget(checkLbl);

            const QString id = t.id;
            connect(row, &QPushButton::clicked, this, [this, id] {
                close();
                m_themes.setCurrent(id);
            });
            secLayout->addWidget(row);
        }
        bodyLayout->addWidget(section);
    };

    addSection(QStringLiteral("已导入 · VS CODE JSON"), QStringLiteral("用户导入主题"),
               [](const Theme& t) { return t.imported; });
    addSection(QStringLiteral("亮色主题 · LIGHT"), QStringLiteral("VS Code 兼容 · 亮色"),
               [](const Theme& t) { return !t.imported && !t.dark; });
    addSection(QStringLiteral("深色主题 · DARK"), QStringLiteral("VS Code 兼容 · 深色"),
               [](const Theme& t) { return !t.imported && t.dark; });

    scroll->setWidget(body);
    body->adjustSize();
    scroll->setFixedHeight(std::min(430, body->sizeHint().height()));
    rootLayout->addWidget(scroll);

    // 底部操作栏（导入 VS Code 主题 + Alt T 轮换徽章）
    auto* footer = new QWidget(root);
    footer->setObjectName("ThemePopFooter");
    footer->setAttribute(Qt::WA_StyledBackground);
    auto* footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(10, 6, 10, 6);
    footerLayout->setSpacing(6);

    auto* importBtn = new QPushButton(QStringLiteral(" 导入 VS Code .json 主题"), footer);
    importBtn->setObjectName("ThemeImportBtn");
    importBtn->setIcon(icons::make("upload", current.color("fg-primary"), current.color("fg-primary"), 11));
    importBtn->setIconSize({11, 11});
    importBtn->setCursor(Qt::PointingHandCursor);
    importBtn->setFocusPolicy(Qt::NoFocus);
    importBtn->setFixedHeight(24);
    connect(importBtn, &QPushButton::clicked, this, [this] {
        close();
        importTheme();
    });

    auto* cycleBtn = new QPushButton(QStringLiteral("Alt T"), footer);
    cycleBtn->setObjectName("ThemeCycleChip");
    cycleBtn->setCursor(Qt::PointingHandCursor);
    cycleBtn->setFocusPolicy(Qt::NoFocus);
    cycleBtn->setFixedHeight(18);
    cycleBtn->setToolTip(QStringLiteral("顺序轮换主题（Alt+T）"));
    if (!m_extra.isEmpty() && m_extra[0]) {
        QString shortcut = m_extra[0]->shortcut().toString(QKeySequence::NativeText);
        shortcut.replace(QLatin1Char('+'), QLatin1Char(' '));
        if (!shortcut.isEmpty())
            cycleBtn->setText(shortcut);
        connect(cycleBtn, &QPushButton::clicked, this, [this, action = m_extra[0]] {
            close();
            action->trigger();
        });
    }

    footerLayout->addWidget(importBtn);
    footerLayout->addStretch();
    footerLayout->addWidget(cycleBtn);
    rootLayout->addWidget(footer);

    auto* host = new PopoverShadowHost(root, current.dark);
    m_contentAction->setDefaultWidget(host);
    addAction(m_contentAction);
}

void ThemeMenu::importTheme()
{
    const QString start = QStandardPaths::writableLocation(QStandardPaths::HomeLocation) + "/.vscode/extensions";
    const QString path = QFileDialog::getOpenFileName(parentWidget(), QStringLiteral("导入 VS Code 主题"), start,
                                                      QStringLiteral("VS Code 主题 (*.json *.jsonc)"));
    if (path.isEmpty())
        return;
    const QString error = m_themes.importFile(path);
    emit message(error.isEmpty() ? QStringLiteral("已导入主题：%1").arg(m_themes.current().name)
                                 : QStringLiteral("导入主题失败：%1").arg(error));
}

} // namespace kestrel
