#include "panels/TerminalView.h"

#include <QClipboard>
#include <QDir>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QInputMethod>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QStandardPaths>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <qt_windows.h>

#include "core/CoreBridge.h"
#include "core/Settings.h"

namespace kestrel {
namespace {
// 对应 alacritty_terminal 0.26.0 cell::Flags，不能与其他版本混用。
constexpr quint16 Bold = 2, Italic = 4, Wide = 32, Spacer = 64, Hidden = 256, Strike = 512, LeadingSpacer = 1024,
                  Underlines = 8 | 2048 | 4096 | 8192 | 16384;
constexpr qreal Padding = 8;
constexpr int ClipboardWaitMs = 1000;
} // namespace

TerminalView::TerminalView(CoreBridge& bridge, const Theme& theme, QWidget* parent)
    : QWidget(parent)
    , m_bridge(bridge)
    , m_theme(theme)
{
    setObjectName("TerminalView");
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    m_copyRetry.setSingleShot(true);
    m_copyRetry.setInterval(25);
    connect(&m_copyRetry, &QTimer::timeout, this, &TerminalView::writeClipboard);
    m_autoScroll.setInterval(40);
    connect(&m_autoScroll, &QTimer::timeout, this, [this] {
        const int direction = m_pointer.y() < Padding ? 1 : -1;
        m_bridge.core().term_scroll_history(m_id, direction);
        m_frameDirty = true;
        selectAt(m_pointer, false);
    });
    setAttribute(Qt::WA_InputMethodEnabled);
    applySettings(*bridge.m_settings);
    connect(bridge.m_settings, &Settings::changed, this, [this] { applySettings(*m_bridge.m_settings); });
    applyTheme(theme);
    connect(&bridge, &CoreBridge::termDirty, this, [this](quint64 id) {
        if (id == m_id) {
            m_frameDirty = true;
            if (m_hasSelection || m_selecting)
                notifySelection(!m_bridge.core().term_selection_text(m_id).empty());
            updateLink(m_pointer, underMouse() && QGuiApplication::keyboardModifiers().testFlag(Qt::ControlModifier));
            update();
        }
    });
    connect(&bridge, &CoreBridge::termExit, this, [this](quint64 id, const QJsonValue& code) {
        if (id != m_id)
            return;
        m_exited = true;
        m_frameDirty = true;
        emit message(QStringLiteral("终端已退出（%1）；收起后再展开可重启")
                         .arg(code.isNull() ? QStringLiteral("无退出码") : QString::number(code.toInt())));
        update();
    });
}

TerminalView::~TerminalView()
{
    if (m_id)
        m_bridge.core().term_close(m_id);
}

QSize TerminalView::gridSize() const
{
    return {std::clamp(int((width() - 2 * Padding) / m_cellWidth), 2, 32767),
            std::clamp(int((height() - 2 * Padding) / m_cellHeight), 1, 32767)};
}

bool TerminalView::start(const QString& cwd, const QString& shellArgs)
{
    if (m_id && !m_exited)
        return true;
    if (m_id) {
        m_bridge.core().term_close(m_id);
        m_id = 0;
    }
    QString shell = QStandardPaths::findExecutable("pwsh.exe");
    if (shell.isEmpty())
        shell = QStandardPaths::findExecutable("powershell.exe");
    try {
        const QSize size = gridSize();
        m_id = m_bridge.core().term_open(shell.toStdString(), shellArgs.toStdString(), cwd.toStdString(),
                                         "{}",
                                         uint16_t(size.width()), uint16_t(size.height()));
        m_exited = false;
        m_wheelRemainder = 0;
        notifySelection(false);
        m_frameDirty = true;
        return true;
    } catch (const rust::Error& e) {
        emit message(QStringLiteral("新建终端失败：%1").arg(QString::fromUtf8(e.what())));
        return false;
    }
}

void TerminalView::attachTerminal(quint64 id, const QString& cwd)
{
    if (m_id && m_id != id)
        m_bridge.core().term_close(m_id);
    m_id = id;
    m_exited = false;
    m_wheelRemainder = 0;
    m_preedit.clear();
    m_autoScroll.stop();
    setWorkspaceRoot(cwd);
    notifySelection(false);
    m_frame.reset();
    m_frameDirty = true;
    const auto size = gridSize();
    m_bridge.core().term_resize(m_id, uint16_t(size.width()), uint16_t(size.height()));
    update();
}

void TerminalView::applySettings(const Settings& settings)
{
    QFont next;
    next.setFamily(settings.value("editor.fontFamily").toString());
    next.setPixelSize(settings.value("editor.fontSize").toInt());
    if (font() == next && m_cellWidth > 0)
        return;
    setFont(next);
    const QFontMetricsF metrics(next);
    m_cellWidth = metrics.horizontalAdvance('M');
    m_cellHeight = std::ceil(metrics.height()) + 3;
    setMinimumHeight(int(m_cellHeight + 2 * Padding));
    m_hover = {};
    m_hoverRects.clear();
    m_frameDirty = true;
    if (m_id && !m_exited) {
        const auto size = gridSize();
        m_bridge.core().term_resize(m_id, uint16_t(size.width()), uint16_t(size.height()));
    }
    QGuiApplication::inputMethod()->update(Qt::ImQueryInput);
    update();
}

void TerminalView::applyTheme(const Theme& theme)
{
    m_theme = theme;
    std::array<uint32_t, 16> ansi;
    std::transform(theme.ansi.begin(), theme.ansi.end(), ansi.begin(), [](const QColor& c) { return c.rgba(); });
    m_bridge.core().term_set_palette(ansi, theme.color("term-fg").rgba(), theme.color("term-bg").rgba());
    m_frameDirty = true;
    update();
}

void TerminalView::resizeEvent(QResizeEvent*)
{
    if (m_id && !m_exited) {
        const QSize size = gridSize();
        m_bridge.core().term_resize(m_id, uint16_t(size.width()), uint16_t(size.height()));
        m_frameDirty = true;
    }
}

const TermFrame& TerminalView::frame()
{
    if (m_frameDirty) {
        auto next = m_bridge.core().term_frame(m_id);
        if (m_frame)
            *m_frame = std::move(next);
        else
            m_frame = std::make_unique<TermFrame>(std::move(next));
        m_frameDirty = false;
    }
    return *m_frame;
}

void TerminalView::paintEvent(QPaintEvent* event)
{
    QPainter p(this);
    p.fillRect(rect(), m_theme.color("term-bg"));
    if (!m_id)
        return;
    const auto& frame = this->frame();
    const auto selection = terminalSelectionColors(m_theme, hasFocus());
    // 悬停只重画受影响行，Qt 的剪裁区域负责格内边界；普通输出仍更新完整视口。
    const int firstRow =
        std::clamp(int(std::floor((event->rect().top() - Padding) / m_cellHeight)), 0, int(frame.rows));
    const int lastRow =
        std::clamp(int(std::floor((event->rect().bottom() - Padding) / m_cellHeight)) + 1, 0, int(frame.rows));
    // 先画整行背景，再画文字，宽字符不会被后一个占位格覆盖。
    for (int row = firstRow; row < lastRow; ++row) {
        for (int col = 0; col < frame.cols;) {
            const auto& first = frame.cells[size_t(row) * frame.cols + col];
            const auto color = first.selected ? selection.background.rgba() : first.bg;
            int end = col + 1;
            while (end < frame.cols && (frame.cells[size_t(row) * frame.cols + end].selected
                                            ? selection.background.rgba()
                                            : frame.cells[size_t(row) * frame.cols + end].bg) == color)
                ++end;
            p.fillRect(QRectF(Padding + col * m_cellWidth, Padding + row * m_cellHeight, (end - col) * m_cellWidth,
                              m_cellHeight),
                       QColor::fromRgba(color));
            col = end;
        }
    }
    // 同一行内颜色、字形样式相同的连续 ASCII 格合成一次 drawText：等宽字体下 ASCII 字宽等于格宽，不会错列。
    // 非 ASCII（中文、制表符号等）回退字体字宽不一定等于格宽，仍逐格定位。
    const qreal baseline = QFontMetricsF(font()).ascent() + 1;
    auto cell = [&](int row, int col) -> const TermCell& { return frame.cells[size_t(row) * frame.cols + col]; };
    for (int row = firstRow; row < lastRow; ++row) {
        for (int col = 0; col < frame.cols;) {
            const TermCell& c = cell(row, col);
            if (c.flags & (Spacer | LeadingSpacer | Hidden) || c.ch == ' ') {
                ++col;
                continue;
            }
            const int start = col;
            QString run;
            const char32_t first = c.ch;
            run += QString::fromUcs4(&first, 1);
            ++col;
            if (c.ch < 0x80 && !(c.flags & Wide)) {
                while (col < frame.cols) {
                    const TermCell& n = cell(row, col);
                    if (n.ch >= 0x80 || n.fg != c.fg || n.flags != c.flags || n.selected != c.selected)
                        break;
                    run += QChar(char16_t(n.ch));
                    ++col;
                }
            }
            QFont f = font();
            f.setBold(c.flags & Bold);
            f.setItalic(c.flags & Italic);
            f.setUnderline(c.flags & Underlines);
            f.setStrikeOut(c.flags & Strike);
            p.setFont(f);
            p.setPen(c.selected ? selection.foreground : QColor::fromRgba(c.fg));
            p.drawText(QPointF(Padding + start * m_cellWidth, Padding + row * m_cellHeight + baseline), run);
        }
    }
    const QRectF cursorRect(Padding + frame.cursor_col * m_cellWidth, Padding + frame.cursor_row * m_cellHeight,
                            m_cellWidth, m_cellHeight);
    if (cursorRect != m_cursorRect) {
        m_cursorRect = cursorRect;
        if (hasFocus()) // 输入法候选框跟随终端光标
            QGuiApplication::inputMethod()->update(Qt::ImCursorRectangle);
    }
    if (frame.cursor_visible && !m_exited && frame.display_offset == 0) {
        p.setPen(m_theme.color("term-fg"));
        p.drawRect(m_cursorRect.adjusted(0, 0, -1, -1));
    }
    paintTerminalLink(p, m_hoverRects, m_theme);
    if (!m_preedit.isEmpty()) {
        p.fillRect(
            QRectF(m_cursorRect.topLeft(), QSizeF(QFontMetricsF(font()).horizontalAdvance(m_preedit), m_cellHeight)),
            m_theme.color("term-bg"));
        p.setFont(font());
        p.setPen(m_theme.color("term-fg"));
        p.drawText(m_cursorRect.topLeft() + QPointF(0, baseline), m_preedit);
    }
}

bool TerminalView::event(QEvent* event)
{
    // Tab/Shift+Tab 是 shell 输入，不交给 QWidget 焦点遍历；其他窗口快捷键保持原入口。
    if (event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab) {
            keyPressEvent(key);
            return true;
        }
    }
    return QWidget::event(event);
}

void TerminalView::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Control) {
        updateLink(m_pointer, underMouse());
        event->accept();
        return;
    }
    if (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_C && hasSelection()) {
        copySelection();
        event->accept();
        return;
    }
    if (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_V) {
        pasteClipboard();
        event->accept();
        return;
    }
    if (m_id && !m_exited) {
        const auto mods = event->modifiers();
        const uint8_t bits = (mods.testFlag(Qt::ShiftModifier) ? 1 : 0) | (mods.testFlag(Qt::AltModifier) ? 2 : 0) |
                             (mods.testFlag(Qt::ControlModifier) ? 4 : 0);
        m_bridge.core().term_key(m_id, uint32_t(event->key()), bits, event->text().toStdString());
        // 修饰键/未映射键可能没有编码结果，不能假定这次调用清空了选区。
        notifySelection(m_hasSelection && !m_bridge.core().term_selection_text(m_id).empty());
    }
    event->accept();
}

void TerminalView::inputMethodEvent(QInputMethodEvent* event)
{
    if (m_id && !m_exited && !event->commitString().isEmpty()) {
        const QByteArray bytes = event->commitString().toUtf8();
        m_bridge.core().term_input(m_id, {reinterpret_cast<const uint8_t*>(bytes.constData()), size_t(bytes.size())});
        notifySelection(false);
    }
    m_preedit = event->preeditString();
    update();
    event->accept();
}

QVariant TerminalView::inputMethodQuery(Qt::InputMethodQuery query) const
{
    if (query == Qt::ImCursorRectangle)
        return m_cursorRect;
    return QWidget::inputMethodQuery(query);
}

void TerminalView::setWorkspaceRoot(const QString& root)
{
    m_workspace = root;
    updateLink({}, false);
}
bool TerminalView::hasSelection() const
{
    return m_hasSelection;
}
void TerminalView::notifySelection(bool selected)
{
    m_frameDirty = true;
    if (m_hasSelection != selected) {
        m_hasSelection = selected;
        emit selectionChanged(selected);
    }
    update();
}
void TerminalView::copySelection()
{
    if (!m_id)
        return;
    const auto text = m_bridge.core().term_selection_text(m_id);
    if (!text.empty()) {
        m_copyRetry.stop();
        m_pendingCopy = QString::fromUtf8(text.data(), qsizetype(text.size()));
        m_copyElapsed.start();
        writeClipboard();
    }
}
void TerminalView::writeClipboard()
{
    DWORD error = ERROR_SUCCESS;
    // Qt 会同步等待约 300 ms，且失败会释放旧 MIME 数据；先等持锁进程释放，再交给 Qt 写入。
    if (OpenClipboard(reinterpret_cast<HWND>(window()->winId()))) {
        CloseClipboard();
        auto* clipboard = QGuiApplication::clipboard();
        clipboard->setText(m_pendingCopy);
        if (clipboard->ownsClipboard()) {
            m_pendingCopy.clear();
            return;
        }
    } else
        error = GetLastError();
    if (m_copyElapsed.hasExpired(ClipboardWaitMs)) {
        m_pendingCopy.clear();
        const auto detail = error ? QStringLiteral("（Win32 %1）").arg(error) : QString();
        emit message(QStringLiteral("复制失败：无法访问系统剪贴板%1，选区已保留，请稍后重试").arg(detail));
    } else
        m_copyRetry.start();
}
void TerminalView::pasteClipboard()
{
    if (!m_id || m_exited)
        return;
    if (!m_pendingCopy.isEmpty()) {
        emit message(QStringLiteral("正在等待系统剪贴板，请复制完成后再粘贴"));
        return;
    }
    m_bridge.core().term_paste(m_id, QGuiApplication::clipboard()->text().toStdString());
    notifySelection(m_hasSelection && !m_bridge.core().term_selection_text(m_id).empty());
}
void TerminalView::selectAt(const QPointF& point, bool begin)
{
    const auto& frame = this->frame();
    if (!frame.rows || !frame.cols)
        return;
    const int row = std::clamp(int((point.y() - Padding) / m_cellHeight), 0, int(frame.rows) - 1);
    const int boundary = std::clamp(int(std::floor((point.x() - Padding) / m_cellWidth + 0.5)), 0, int(frame.cols));
    m_bridge.core().term_select(m_id, begin ? 0 : 1, row, uint16_t(boundary));
    notifySelection(!m_bridge.core().term_selection_text(m_id).empty());
}
void TerminalView::updateLink(const QPointF& point, bool control)
{
    const auto previousRects = m_hoverRects;
    m_hover = {};
    m_hoverRects.clear();
    // 只有链接装饰真的变化才提交重绘；鼠标在同一链接内移动不重新取帧或画文字。
    auto changed = [&] {
        if (m_hoverRects == previousRects)
            return;
        if (m_hoverRects.isEmpty())
            unsetCursor();
        else
            setCursor(Qt::PointingHandCursor);
        QRegion region;
        for (const auto& rect : previousRects)
            region += rect.adjusted(-1, -1, 1, 1).toAlignedRect();
        for (const auto& rect : m_hoverRects)
            region += rect.adjusted(-1, -1, 1, 1).toAlignedRect();
        update(region);
    };
    if (!control || !m_id) {
        changed();
        return;
    }
    const auto& frame = this->frame();
    const int row = int(std::floor((point.y() - Padding) / m_cellHeight));
    const int column = int(std::floor((point.x() - Padding) / m_cellWidth));
    if (row < 0 || row >= frame.rows || column < 0 || column >= frame.cols) {
        changed();
        return;
    }
    QString text;
    QList<int> positions;
    for (int col = 0; col < frame.cols; ++col) {
        const auto& cell = frame.cells[size_t(row) * frame.cols + col];
        // 全宽字的后半格仍属于同一字符，隐藏格保留空白避免拼接出假路径。
        if (cell.flags & Spacer) {
            positions.append(positions.last());
            continue;
        }
        positions.append(text.size());
        char32_t c = (cell.flags & (LeadingSpacer | Hidden)) ? ' ' : cell.ch;
        text += QString::fromUcs4(&c, 1);
    }
    m_hover = terminalLinkAt(text, positions[column], m_workspace);
    if (!m_hover.path.isEmpty()) {
        for (int col = 0; col < frame.cols; ++col)
            if (positions[col] >= m_hover.start && positions[col] < m_hover.start + m_hover.length)
                m_hoverRects.append(
                    QRectF(Padding + col * m_cellWidth, Padding + row * m_cellHeight, m_cellWidth, m_cellHeight));
    }
    changed();
}
void TerminalView::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::RightButton) {
        pasteClipboard();
        event->accept();
        return;
    }
    if (event->button() != Qt::LeftButton || !m_id)
        return;
    setFocus();
    // 点击激活读取最新帧；PTY 输出可能已更新，而 termDirty 仍排在 UI 队列中。
    m_frameDirty = true;
    updateLink(event->position(), event->modifiers().testFlag(Qt::ControlModifier));
    if (!m_hover.path.isEmpty()) {
        // 接收方可能同步切走焦点并清空 m_hover，发射参数必须在整个通知期间保持不变。
        const TerminalLink link = m_hover;
        emit fileLinkActivated(link.path, link.line, link.column, link.fileNameOnly, link.columnUnit);
        return;
    }
    m_selecting = true;
    m_pointer = event->position();
    selectAt(m_pointer, true);
}
void TerminalView::mouseMoveEvent(QMouseEvent* event)
{
    m_pointer = event->position();
    if (m_selecting) {
        selectAt(m_pointer, false);
        if (m_pointer.y() < Padding || m_pointer.y() > height() - Padding)
            m_autoScroll.start();
        else
            m_autoScroll.stop();
    } else
        updateLink(m_pointer, event->modifiers().testFlag(Qt::ControlModifier));
}
void TerminalView::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && m_selecting) {
        selectAt(event->position(), false);
        m_selecting = false;
        m_autoScroll.stop();
    }
}
void TerminalView::wheelEvent(QWheelEvent* event)
{
    if (m_id) {
        m_wheelRemainder += event->angleDelta().y();
        const int lines = m_wheelRemainder / 40;
        m_wheelRemainder %= 40;
        if (lines) {
            m_bridge.core().term_scroll(m_id, lines);
            m_frameDirty = true;
            update();
        }
    }
    updateLink({}, false);
    event->accept();
}
void TerminalView::leaveEvent(QEvent*)
{
    if (!m_selecting)
        updateLink({}, false);
}
void TerminalView::keyReleaseEvent(QKeyEvent* event)
{
    updateLink(m_pointer, event->modifiers().testFlag(Qt::ControlModifier));
    QWidget::keyReleaseEvent(event);
}
void TerminalView::focusOutEvent(QFocusEvent* event)
{
    m_selecting = false;
    m_autoScroll.stop();
    updateLink({}, false);
    update();
    QWidget::focusOutEvent(event);
}
} // namespace kestrel
