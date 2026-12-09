#include "shell/LspPopoverFrame.h"

#include <QGuiApplication>
#include <QPainter>
#include <QScreen>
#include <QShowEvent>
#include <QVBoxLayout>
#include <algorithm>

#include "shell/PopoverShadow.h"

namespace kestrel {

namespace {

constexpr int kAnchorGap = 4;
constexpr int kScreenMargin = 8;
constexpr int kMinCardHeight = 48;

} // namespace

LspPopoverFrame::LspPopoverFrame(const Theme& theme, QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint)
    , m_theme(theme)
{
    setObjectName("LspPopoverFrame");
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TranslucentBackground);
    setFocusPolicy(Qt::NoFocus);

    m_card = new QWidget(this);
    m_card->setObjectName("LspPopoverCard");
    m_card->setAttribute(Qt::WA_StyledBackground);
    m_card->setFocusPolicy(Qt::NoFocus);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(kShadowLeft, kShadowTop, kShadowRight, kShadowBottom);
    outer->setSpacing(0);
    outer->addWidget(m_card);
}

QRect LspPopoverFrame::cardRectGlobal() const
{
    if (!m_card)
        return {};
    return QRect(m_card->mapToGlobal(QPoint(0, 0)), m_card->size());
}

void LspPopoverFrame::placeAt(const QPoint& globalAnchorTopLeft, int lineHeight, const QSize& desiredCardSize,
                              bool preferAbove)
{
    // 选取锚点所在屏幕的可用几何区域（避开任务栏），兼容多屏与不同 DPI 缩放
    QScreen* screen = QGuiApplication::screenAt(globalAnchorTopLeft);
    if (!screen && parentWidget())
        screen = parentWidget()->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();

    const QRect bounds = screen ? screen->availableGeometry() : QRect(0, 0, 1280, 800);
    const int safeLineH = std::max(14, lineHeight);
    const int maxW = std::max(160, bounds.width() - kScreenMargin * 2);
    const int cardW = std::clamp(desiredCardSize.width(), 120, maxW);

    const int belowTop = globalAnchorTopLeft.y() + safeLineH + kAnchorGap;
    const int spaceBelow = bounds.bottom() - belowTop - kScreenMargin;
    const int spaceAbove = globalAnchorTopLeft.y() - kAnchorGap - bounds.top() - kScreenMargin;

    bool placeAbove = preferAbove;
    if (preferAbove) {
        if (desiredCardSize.height() > spaceAbove && spaceBelow > spaceAbove)
            placeAbove = false;
    } else {
        if (desiredCardSize.height() > spaceBelow && spaceAbove > spaceBelow)
            placeAbove = true;
    }

    const int availH = std::max(kMinCardHeight, placeAbove ? spaceAbove : spaceBelow);
    const int cardH = std::clamp(desiredCardSize.height(), kMinCardHeight, availH);

    // 横向夹紧在屏幕安全边距内，避免右侧截断
    const int minX = bounds.left() + kScreenMargin;
    const int maxX = std::max(minX, bounds.right() - cardW - kScreenMargin);
    const int cardX = std::clamp(globalAnchorTopLeft.x(), minX, maxX);

    int cardY = placeAbove ? (globalAnchorTopLeft.y() - kAnchorGap - cardH) : belowTop;
    const int minY = bounds.top() + kScreenMargin;
    const int maxY = std::max(minY, bounds.bottom() - cardH - kScreenMargin);
    cardY = std::clamp(cardY, minY, maxY);

    m_card->setFixedSize(cardW, cardH);
    resize(cardW + kShadowLeft + kShadowRight, cardH + kShadowTop + kShadowBottom);
    move(cardX - kShadowLeft, cardY - kShadowTop);
}

void LspPopoverFrame::applyTheme(const Theme& theme)
{
    m_theme = theme;
    update();
}

void LspPopoverFrame::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    drawPopoverShadow(p, m_card->geometry(), 8, m_theme.dark);
}

void LspPopoverFrame::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // 清除 QWindows11Style 可能自动附加的系统阴影效果，避免与 9-slice 软阴影叠加出现重影
    if (graphicsEffect())
        setGraphicsEffect(nullptr);
}

} // namespace kestrel
