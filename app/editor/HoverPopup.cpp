#include "editor/HoverPopup.h"

#include <QAbstractTextDocumentLayout>
#include <QEnterEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QScrollBar>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

#include "core/Settings.h"
#include "editor/Document.h"

namespace kestrel {

namespace {

constexpr int kHoverMinWidth = 180;
constexpr int kHoverMaxWidth = 460;
constexpr int kHoverMaxHeight = 260;
constexpr int kHoverPaddingH = 22;
constexpr int kHoverPaddingV = 16;
constexpr int kHideGraceMs = 220;
constexpr int kLeaveHideMs = 140;
constexpr int kMouseCloserTolerancePx = 4;

// 计算点到矩形的最近欧氏距离（矩形内部为 0），用于判断鼠标是否正在向悬停卡片移动
double distanceToRect(const QPoint& pt, const QRect& rect)
{
    const int dx =
        pt.x() < rect.left() ? (rect.left() - pt.x()) : (pt.x() > rect.right() ? (pt.x() - rect.right()) : 0);
    const int dy =
        pt.y() < rect.top() ? (rect.top() - pt.y()) : (pt.y() > rect.bottom() ? (pt.y() - rect.bottom()) : 0);
    return std::hypot(double(dx), double(dy));
}

} // namespace

HoverPopup::HoverPopup(const Theme& theme, QWidget* parent)
    : LspPopoverFrame(theme, parent)
{
    setObjectName("HoverPopup");

    auto* layout = new QVBoxLayout(m_card);
    // 预留 1px 边距，不遮挡 #LspPopoverCard 的 1px 边框
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);

    m_browser = new QTextBrowser(m_card);
    m_browser->setObjectName("HoverDoc");
    m_browser->setFrameShape(QFrame::NoFrame);
    m_browser->setFocusPolicy(Qt::NoFocus);
    m_browser->setOpenLinks(false);
    m_browser->setOpenExternalLinks(false);
    m_browser->setReadOnly(true);
    m_browser->setTextInteractionFlags(Qt::NoTextInteraction);
    m_browser->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_browser->document()->setDocumentMargin(10);
    layout->addWidget(m_browser);

    m_hideTimer = new QTimer(this);
    m_hideTimer->setSingleShot(true);
    connect(m_hideTimer, &QTimer::timeout, this, [this] {
        if (!m_mouseInside)
            hidePopup(false);
    });
}

void HoverPopup::showHover(quint64 reqId, Document* doc, const QString& markdown, const QPoint& globalAnchor,
                           int lineHeight)
{
    const QString trimmed = markdown.trimmed();
    if (trimmed.isEmpty() || !doc) {
        hidePopup(false);
        return;
    }

    m_hideTimer->stop();
    m_mouseInside = false;
    m_reqId = reqId;
    m_doc = doc;
    m_markdown = trimmed;
    m_lastAnchor = globalAnchor;
    m_lastLineHeight = lineHeight;

    updateContentAndPlace(globalAnchor, lineHeight);
    show();
    raise();
}

void HoverPopup::hidePopup(bool emitCancel)
{
    m_hideTimer->stop();
    m_mouseInside = false;
    const quint64 req = m_reqId;
    m_reqId = 0;
    m_doc.clear();
    if (isVisible())
        hide();
    if (emitCancel && req != 0)
        emit cancelled(req);
}

void HoverPopup::scheduleHide(const QPoint& globalMousePos)
{
    if (!isVisible() || m_mouseInside)
        return;
    if (cardRectGlobal().contains(globalMousePos)) {
        m_hideTimer->stop();
        return;
    }
    m_lastMousePos = globalMousePos;
    if (!m_hideTimer->isActive())
        m_hideTimer->start(kHideGraceMs);
}

void HoverPopup::handleEditorMouseMove(const QPoint& globalMousePos)
{
    if (!isVisible() || m_mouseInside)
        return;
    const QRect cardRect = cardRectGlobal();
    if (cardRect.contains(globalMousePos)) {
        m_hideTimer->stop();
        return;
    }
    if (!m_hideTimer->isActive())
        return;

    // 借鉴 VS Code contentHoverController.isMouseGettingCloser：指针靠近卡片（含 4px 容差）时续期宽限计时器
    const double prevDist = distanceToRect(m_lastMousePos, cardRect);
    const double currDist = distanceToRect(globalMousePos, cardRect);
    m_lastMousePos = globalMousePos;
    if (currDist <= prevDist + kMouseCloserTolerancePx)
        m_hideTimer->start(kHideGraceMs);
}

QString HoverPopup::plainText() const
{
    return m_browser->toPlainText();
}

void HoverPopup::applyTheme(const Theme& theme)
{
    LspPopoverFrame::applyTheme(theme);
    applyDocumentStyle();
    if (isVisible() && !m_markdown.isEmpty())
        updateContentAndPlace(m_lastAnchor, m_lastLineHeight);
}

void HoverPopup::applySettings(const Settings& settings)
{
    m_fontFamily = settings.value(QStringLiteral("editor.fontFamily")).toString();
    m_fontSize = settings.value(QStringLiteral("editor.fontSize")).toInt();
    applyDocumentStyle();
    if (isVisible() && !m_markdown.isEmpty())
        updateContentAndPlace(m_lastAnchor, m_lastLineHeight);
}

void HoverPopup::enterEvent(QEnterEvent* event)
{
    m_mouseInside = true;
    m_hideTimer->stop();
    LspPopoverFrame::enterEvent(event);
}

void HoverPopup::leaveEvent(QEvent* event)
{
    m_mouseInside = false;
    if (isVisible())
        m_hideTimer->start(kLeaveHideMs);
    LspPopoverFrame::leaveEvent(event);
}

void HoverPopup::applyDocumentStyle()
{
    QFont docFont(m_fontFamily);
    docFont.setPixelSize(m_fontSize);
    m_browser->document()->setDefaultFont(docFont);

    const QString fg = m_theme.color("fg-primary").name();
    const QString fgMuted = m_theme.color("fg-secondary").name();
    const QString codeBg = m_theme.color("bg-subtle").name();
    const QString linkFg = m_theme.color("syn-fn").name();
    QString family = m_fontFamily;
    family.replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('"'), QStringLiteral("\\\""));
    const QString css = QStringLiteral("body { color: %1; font-family: \"%5\"; font-size: %6px; line-height: 1.45; }"
                                       "p { margin: 0 0 6px 0; }"
                                       "code { font-family: \"%5\"; font-size: %6px; background-color: %2; }"
                                       "pre { font-family: \"%5\"; font-size: %6px; background-color: %2; "
                                       "margin: 0 0 6px 0; padding: 6px 8px; }"
                                       "blockquote { color: %3; margin: 4px 0 4px 8px; }"
                                       "a { color: %4; text-decoration: none; }")
                            .arg(fg, codeBg, fgMuted, linkFg, family)
                            .arg(m_fontSize);
    m_browser->document()->setDefaultStyleSheet(css);
}

void HoverPopup::updateContentAndPlace(const QPoint& globalAnchor, int lineHeight)
{
    QTextDocument* doc = m_browser->document();
    doc->setTextWidth(-1);
    doc->setMarkdown(m_markdown);

    const int maxW = std::clamp(m_fontSize * 34, kHoverMaxWidth, 640);
    const int maxH = std::clamp(m_fontSize * 20, kHoverMaxHeight, 420);
    const int minH = std::max(48, QFontMetrics(doc->defaultFont()).height() + 24);

    const int idealW = int(std::ceil(doc->idealWidth())) + kHoverPaddingH;
    const int cardW = std::clamp(idealW, kHoverMinWidth, maxW);
    doc->setTextWidth(cardW - 4);
    const int docH = int(std::ceil(doc->size().height()));
    const bool needsScroll = docH + 4 > maxH;
    const int cardH = std::clamp(docH + kHoverPaddingV - 10, minH, maxH);
    m_browser->setVerticalScrollBarPolicy(needsScroll ? Qt::ScrollBarAsNeeded : Qt::ScrollBarAlwaysOff);
    m_browser->verticalScrollBar()->setValue(0);

    // 悬停默认显示在符号上方，顶部空间不足时由 LspPopoverFrame 自动翻转到下方
    placeAt(globalAnchor, lineHeight, {cardW, cardH}, true);
}

} // namespace kestrel
