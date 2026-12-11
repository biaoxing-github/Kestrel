#include "editor/EditorView.h"

#include <ILexer.h>
#include <Lexilla.h>
#include <QFontDatabase>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QSet>
#include <Scintilla.h>
#include <algorithm>
#include <cmath>

#include "core/Settings.h"
#include "editor/Languages.h"

namespace kestrel {

namespace {

// 保留已有 editor.fontFamily 设置：只有明确选中旧内置字体时才注册其字形资源。
void loadOptionalEditorFont(const QByteArray& family)
{
    static QList<QByteArray> loaded;
    if (loaded.contains(family))
        return;
    QStringList names;
    if (family == "JetBrains Mono")
        names = {"JetBrainsMono-Regular", "JetBrainsMono-Medium", "JetBrainsMono-Italic"};
    else if (family == "IBM Plex Sans")
        names = {"IBMPlexSans-Regular", "IBMPlexSans-Medium", "IBMPlexSans-SemiBold"};
    else
        return;
    for (const auto& name : names) {
        if (QFontDatabase::addApplicationFont(QStringLiteral(":/fonts/%1.ttf").arg(name)) < 0)
            qWarning() << "字体加载失败" << name;
    }
    loaded.append(family);
}

// Scintilla 颜色是 0xBBGGRR；元素颜色另带 alpha（0xAABBGGRR）。
sptr_t bgr(const QColor& c)
{
    return c.red() | (c.green() << 8) | (c.blue() << 16);
}
sptr_t abgr(const QColor& c)
{
    return sptr_t((unsigned(c.alpha()) << 24) | unsigned(bgr(c)));
}

} // namespace

EditorView::EditorView(const Theme& theme, QWidget* parent)
    : ScintillaEditBase(parent)
    , m_theme(theme)
{
    // 由 Qt 先填满脏区背景，使滚动可复用已有像素，也擦净抗锯齿填充留下的边缘。
    viewport()->setAutoFillBackground(true);
    sci(SCI_SETCODEPAGE, SC_CP_UTF8);
    sci(SCI_SETIMEINTERACTION, SC_IME_INLINE);

    sci(SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
    // 行号与折叠栏之间的 6px 显示 Git 磁盘变更，标记号不与折叠共用。
    sci(SCI_SETMARGINTYPEN, 1, SC_MARGIN_SYMBOL);
    sci(SCI_SETMARGINMASKN, 1, (1 << 20) | (1 << 21) | (1 << 22));
    sci(SCI_MARKERDEFINE, 20, SC_MARK_LEFTRECT);
    sci(SCI_MARKERDEFINE, 21, SC_MARK_LEFTRECT);
    sci(SCI_MARKERDEFINE, 22, SC_MARK_SHORTARROW);
    sci(SCI_SETCARETLINEVISIBLEALWAYS, 1);

    sci(SCI_SETMULTIPLESELECTION, 1);
    sci(SCI_SETADDITIONALSELECTIONTYPING, 1);
    sci(SCI_SETMOUSESELECTIONRECTANGULARSWITCH, 1);
    // 横向滚动宽度随最长行增长，否则空文档也会显示一条很宽的横向滚动条
    sci(SCI_SETSCROLLWIDTH, 1);
    sci(SCI_SETSCROLLWIDTHTRACKING, 1);
    sci(SCI_SETTABWIDTH, 4);
    sci(SCI_SETINDENTATIONGUIDES, SC_IV_LOOKBOTH);

    // 极简矢量折叠箭头（无方框、无竖线），与工作台 Lucide 折叠风格保持一致
    sci(SCI_SETMARGINTYPEN, 2, SC_MARGIN_SYMBOL);
    sci(SCI_SETMARGINMASKN, 2, SC_MASK_FOLDERS);
    sci(SCI_SETMARGINSENSITIVEN, 2, 1);
    sci(SCI_MARKERDEFINE, SC_MARKNUM_FOLDER, SC_MARK_ARROW);
    sci(SCI_MARKERDEFINE, SC_MARKNUM_FOLDEREND, SC_MARK_ARROW);
    sci(SCI_MARKERDEFINE, SC_MARKNUM_FOLDEROPEN, SC_MARK_ARROWDOWN);
    sci(SCI_MARKERDEFINE, SC_MARKNUM_FOLDEROPENMID, SC_MARK_ARROWDOWN);
    for (int marker : {SC_MARKNUM_FOLDERSUB, SC_MARKNUM_FOLDERTAIL, SC_MARKNUM_FOLDERMIDTAIL})
        sci(SCI_MARKERDEFINE, marker, SC_MARK_EMPTY);
    sci(SCI_SETAUTOMATICFOLD, SC_AUTOMATICFOLD_SHOW | SC_AUTOMATICFOLD_CHANGE);
    sci(SCI_INDICSETSTYLE, 0, INDIC_ROUNDBOX);
    sci(SCI_INDICSETALPHA, 0, 60);
    connect(this, &ScintillaEditBase::marginClicked, this, [this](auto position, auto, int margin) {
        if (margin == 2)
            sci(SCI_TOGGLEFOLD, sci(SCI_LINEFROMPOSITION, position));
    });
    connect(this, &ScintillaEditBase::charAdded, this, &EditorView::indentNewLine);
    sci(SCI_SETMOUSEDWELLTIME, 500);
    connect(this, &ScintillaEditBase::charAdded, this, [this](int ch) {
        const auto cursor = sci(SCI_GETCURRENTPOS);
        const auto start = sci(SCI_WORDSTARTPOSITION, cursor, true);
        if (m_lspTriggers.contains(QString(QChar(ch))) ||
            ((QChar(ch).isLetter() || ch == '_') && sci(SCI_COUNTCODEUNITS, start, cursor) == 1))
            emit lspCompletionRequested(int(cursor));
    });
    connect(this, &ScintillaEditBase::dwellStart, this, [this](int x, int y) {
        const auto position = sci(SCI_POSITIONFROMPOINTCLOSE, x, y);
        if (position >= 0) emit lspHoverRequested(int(position));
    });
    connect(this, &ScintillaEditBase::dwellEnd, this, [this] { emit lspHoverCancelRequested(); });
    connect(this, &ScintillaEditBase::focusChanged, this, [this](bool focused) { if (!focused) emit lspCancelRequested(); });
    connect(this, &ScintillaEditBase::keyPressed, this, [this](QKeyEvent* event) { if (event->key() == Qt::Key_Escape) emit lspCancelRequested(); });
    connect(this, &ScintillaEditBase::buttonPressed, this, [this](QMouseEvent* event) {
        Q_UNUSED(event);
        emit lspCancelRequested();
    });
    connect(this, &ScintillaEditBase::updateUi, this, [this] {
        auto position = sci(SCI_GETCURRENTPOS);
        auto bracket = [this](sptr_t p) { return QByteArray("()[]{}").contains(char(sci(SCI_GETCHARAT, p))); };
        if (position > 0 && bracket(position - 1))
            --position;
        else if (!bracket(position))
            position = -1;
        const auto pair = position < 0 ? -1 : sci(SCI_BRACEMATCH, position);
        if (pair >= 0)
            sci(SCI_BRACEHIGHLIGHT, position, pair);
        else
            sci(SCI_BRACEBADLIGHT, position);
    });

    applyColors();
}

void EditorView::applyTheme(const Theme& theme)
{
    m_theme = theme;
    applyColors();
}

bool EditorView::event(QEvent* event)
{
    const auto type = event->type();
    const bool handled = ScintillaEditBase::event(event);
    if (type == QEvent::Show || type == QEvent::DevicePixelRatioChange)
        updatePaintScale();
    return handled;
}

void EditorView::updatePaintScale()
{
    const auto dpr = viewport()->devicePixelRatioF();
    // 整数与半整数 DPR 保留 Qt 的廉价原生滚动。其余分数倍率仅对编辑区启用设备像素绘制。
    const qreal scale = qAbs(2 * dpr - qRound(2 * dpr)) < 0.00001 ? 1.0 : dpr;
    if (m_editorScale == scale)
        return;
    m_editorScale = scale;
    sci(SCI_SETSCALETECHNIQUE, scale == 1.0 ? SCALE_TECHNIQUE_DEFAULT : SCALE_TECHNIQUE_PIXEL_ALIGNED);
    applyColors();
}

QPoint EditorView::popupAnchor(int bytePosition)
{
    return {qRound(sci(SCI_POINTXFROMPOSITION, 0, bytePosition) / m_editorScale),
            qRound(sci(SCI_POINTYFROMPOSITION, 0, bytePosition) / m_editorScale)};
}

int EditorView::logicalLineHeight(int line)
{
    return qRound(sci(SCI_TEXTHEIGHT, line) / m_editorScale);
}

void EditorView::mousePressEvent(QMouseEvent* event)
{
    if (m_lspEligible && event->button() == Qt::LeftButton && event->modifiers().testFlag(Qt::ControlModifier)) {
        const auto position = sci(SCI_POSITIONFROMPOINTCLOSE, qRound(event->position().x() * m_editorScale),
                                  qRound(event->position().y() * m_editorScale));
        if (position >= 0) {
            emit lspDefinitionRequested(int(position));
            event->accept();
            return;
        }
    }
    ScintillaEditBase::mousePressEvent(event);
}

void EditorView::setGitHunks(const QJsonArray& hunks)
{
    for (int marker : {20, 21, 22})
        sci(SCI_MARKERDELETEALL, marker);
    for (const auto& value : hunks) {
        const auto h = value.toObject();
        const auto kind = h.value("kind").toString();
        const int start = h.value("start").toInt(), count = kind == "del" ? 1 : h.value("count").toInt();
        for (int i = 0; i < count; ++i)
            sci(SCI_MARKERADD, std::min<sptr_t>(start + i, sci(SCI_GETLINECOUNT) - 1),
                kind == "add"   ? 20
                : kind == "mod" ? 21
                                : 22);
    }
}

QJsonObject EditorView::lspPosition(int bytePosition)
{
    const auto line = sci(SCI_LINEFROMPOSITION, uptr_t(bytePosition));
    const auto start = sci(SCI_POSITIONFROMLINE, uptr_t(line));
    return {{"line", int(line)}, {"character", int(sci(SCI_COUNTCODEUNITS, uptr_t(start), bytePosition))}};
}
sptr_t EditorView::lspBytePosition(const QJsonObject& position)
{
    if (!position.value("line").isDouble() || !position.value("character").isDouble()) return -1;
    const int line = position.value("line").toInt(-1), character = position.value("character").toInt(-1);
    if (line < 0 || character < 0 || line >= sci(SCI_GETLINECOUNT) ||
        position.value("line").toDouble() != line || position.value("character").toDouble() != character) return -1;
    const auto start = sci(SCI_POSITIONFROMLINE, uptr_t(line)), end = sci(SCI_GETLINEENDPOSITION, uptr_t(line));
    if (character > sci(SCI_COUNTCODEUNITS, uptr_t(start), end)) return -1;
    const auto result = sci(SCI_POSITIONRELATIVECODEUNITS, uptr_t(start), character);
    return result >= start && result <= end && sci(SCI_COUNTCODEUNITS, uptr_t(start), result) == character ? result : -1;
}
void EditorView::setDiagnostics(const QJsonArray& diagnostics)
{
    for (int indicator : {INDICATOR_CONTAINER, INDICATOR_CONTAINER + 1}) {
        sci(SCI_SETINDICATORCURRENT, uptr_t(indicator)); sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
    }
    sci(SCI_EOLANNOTATIONCLEARALL);
    // 专用样式在词法器样式之外，不占Git marker；每行仅第一条诊断显示注释。
    QSet<int> annotated;
    for (const auto& value : diagnostics) {
        const auto diagnostic = value.toObject(); const auto range = diagnostic.value("range").toObject();
        const auto start = lspBytePosition(range.value("start").toObject()), end = lspBytePosition(range.value("end").toObject());
        if (start < 0 || end < start) continue;
        const int severity = diagnostic.value("severity").toInt(1);
        if (severity == 1 || severity == 2) {
            sci(SCI_SETINDICATORCURRENT, INDICATOR_CONTAINER + severity - 1); sci(SCI_INDICATORFILLRANGE, uptr_t(start), end - start);
        }
        const int line = int(sci(SCI_LINEFROMPOSITION, uptr_t(start)));
        if (!annotated.contains(line)) {
            annotated.insert(line);
            const auto text = diagnostic.value("message").toString().section('\n', 0, 0).toUtf8();
            sci(SCI_EOLANNOTATIONSETTEXT, uptr_t(line), sptr_t(text.constData()));
            sci(SCI_EOLANNOTATIONSETSTYLE, uptr_t(line), severity == 1 ? 250 : 251);
        }
    }
}

void EditorView::applySettings(const Settings& settings)
{
    m_fontFamily = settings.value("editor.fontFamily").toString().toUtf8();
    loadOptionalEditorFont(m_fontFamily);
    m_fontSize = settings.value("editor.fontSize").toInt() * 75;
    sci(SCI_SETTABWIDTH, settings.value("editor.tabSize").toInt());
    sci(SCI_SETINDENT, settings.value("editor.tabSize").toInt());
    sci(SCI_SETUSETABS, !settings.value("editor.insertSpaces").toBool());
    sci(SCI_SETWRAPMODE, settings.value("editor.wordWrap").toBool() ? SC_WRAP_WORD : SC_WRAP_NONE);
    applyColors();
}

void EditorView::indentNewLine(int ch)
{
    if (ch != '\n' && !(ch == '\r' && sci(SCI_GETEOLMODE) == SC_EOL_CR))
        return;
    const auto line = sci(SCI_LINEFROMPOSITION, sci(SCI_GETCURRENTPOS));
    if (line == 0)
        return;
    const auto start = sci(SCI_POSITIONFROMLINE, line - 1);
    const auto end = sci(SCI_GETLINEENDPOSITION, line - 1);
    const auto* buffer = reinterpret_cast<const char*>(sci(SCI_GETRANGEPOINTER, start, end - start));
    const QByteArray previous(buffer, end - start);
    const auto trimmed = previous.trimmed();
    int indent = int(sci(SCI_GETLINEINDENTATION, line - 1));
    if (m_lang && ((QByteArray(m_lang->id) == "python" && trimmed.endsWith(':')) ||
                   ((QByteArray(m_lang->id) == "java" || QByteArray(m_lang->id) == "go") && trimmed.endsWith('{'))))
        indent += int(sci(SCI_GETTABWIDTH));
    sci(SCI_SETLINEINDENTATION, line, indent);
    sci(SCI_GOTOPOS, sci(SCI_GETLINEINDENTPOSITION, line));
}

void EditorView::toggleComment()
{
    if (!m_lang || !m_lang->lineComment || sci(SCI_GETREADONLY))
        return;
    const QByteArray prefix(m_lang->lineComment);
    const auto start = sci(SCI_GETSELECTIONSTART), end = sci(SCI_GETSELECTIONEND);
    const auto first = sci(SCI_LINEFROMPOSITION, start);
    auto last = sci(SCI_LINEFROMPOSITION, end);
    if (end > start && end == sci(SCI_POSITIONFROMLINE, last))
        --last;
    bool uncomment = true;
    for (auto line = first; line <= last; ++line) {
        const auto pos = sci(SCI_GETLINEINDENTPOSITION, line);
        const auto* buffer = reinterpret_cast<const char*>(sci(SCI_GETCHARACTERPOINTER));
        uncomment &= QByteArray(buffer + pos, sci(SCI_GETLINEENDPOSITION, line) - pos).startsWith(prefix);
    }
    sci(SCI_BEGINUNDOACTION);
    for (auto line = last; line >= first; --line) {
        const auto pos = sci(SCI_GETLINEINDENTPOSITION, line);
        if (uncomment) {
            const auto length = prefix.size() + (sci(SCI_GETCHARAT, pos + prefix.size()) == ' ' ? 1 : 0);
            sci(SCI_DELETERANGE, pos, length);
        } else {
            const auto insert = prefix + ' ';
            sci(SCI_INSERTTEXT, pos, sptr_t(insert.constData()));
        }
    }
    sci(SCI_ENDUNDOACTION);
}

void EditorView::setLanguage(const Language* lang)
{
    m_lang = lang;
    sci(SCI_SETILEXER, 0, lang ? sptr_t(CreateLexer(lang->lexer)) : 0);
    if (lang) {
        sci(SCI_SETPROPERTY, sptr_t("fold"), sptr_t("1"));
        for (size_t i = 0; i < lang->keywords.size(); ++i) {
            if (lang->keywords[i])
                sci(SCI_SETKEYWORDS, i, sptr_t(lang->keywords[i]));
        }
        for (const auto& [key, value] : lang->props)
            sci(SCI_SETPROPERTY, sptr_t(key), sptr_t(value));
    }
    applyColors();
}

// 主题变化或语言变化后整体重设样式：STYLE_CLEARALL 会把所有样式重置为默认样式，语言样式要在其后设置。
void EditorView::applyColors()
{
    const Theme& t = m_theme;
    auto background = viewport()->palette();
    background.setColor(viewport()->backgroundRole(), QColor::fromRgb(t.color("bg-canvas").rgb()));
    viewport()->setPalette(background);
    // Marker 颜色 setter 会废弃 Scintilla 的布局缓存；不要在每次 Git hunk 刷新时重复设置。
    sci(SCI_MARKERSETBACK, 20, bgr(t.color("status-added")));
    sci(SCI_MARKERSETBACK, 21, bgr(t.color("status-modified")));
    sci(SCI_MARKERSETFORE, 22, bgr(t.color("status-error")));
    sci(SCI_MARKERSETBACK, 22, bgr(t.color("status-error")));
    sci(SCI_STYLESETFONT, STYLE_DEFAULT, sptr_t(m_fontFamily.constData()));
    sci(SCI_STYLESETSIZEFRACTIONAL, STYLE_DEFAULT, m_fontSize);
    sci(SCI_STYLESETBACK, STYLE_DEFAULT, bgr(t.color("bg-canvas")));
    sci(SCI_STYLESETFORE, STYLE_DEFAULT, bgr(t.color("fg-primary")));
    sci(SCI_STYLECLEARALL);
    // 诊断使用容器保留的indicator，不与词法器的0..7号冲突；主题样式只在这里更新。
    for (int indicator : {INDICATOR_CONTAINER, INDICATOR_CONTAINER + 1}) {
        sci(SCI_INDICSETSTYLE, indicator, INDIC_SQUIGGLEPIXMAP);
        sci(SCI_INDICSETFORE, indicator, bgr(t.color(indicator == INDICATOR_CONTAINER ? "status-error" : "status-modified")));
    }
    sci(SCI_EOLANNOTATIONSETVISIBLE, EOLANNOTATION_STADIUM);
    sci(SCI_STYLESETFORE, 250, bgr(t.color("status-error")));
    sci(SCI_STYLESETFORE, 251, bgr(t.color("status-modified")));

    // 按字号 20/13 比例计算目标行高并取整，再均分到上下行距，避免相邻行字形浓淡不一
    sci(SCI_SETEXTRAASCENT, 0);
    sci(SCI_SETEXTRADESCENT, 0);
    const int baseLineHeight = int(sci(SCI_TEXTHEIGHT, 0));
    const double fontPx = std::max(8.0, m_fontSize / 75.0);
    const int logicalTarget = int(std::lround(fontPx * (20.0 / 13.0)));
    const int targetLineHeight = qRound(logicalTarget * m_editorScale);
    const int extra = std::max(0, targetLineHeight - baseLineHeight);
    const int extraAscent = extra / 2;
    sci(SCI_SETEXTRAASCENT, extraAscent);
    sci(SCI_SETEXTRADESCENT, extra - extraAscent);

    // STYLECLEARALL 会把行号背景重置为系统按钮色，必须显式设置
    sci(SCI_STYLESETFORE, STYLE_LINENUMBER, bgr(t.color("fg-muted")));
    sci(SCI_STYLESETBACK, STYLE_LINENUMBER, bgr(t.color("bg-canvas")));
    sci(SCI_STYLESETFORE, STYLE_INDENTGUIDE, bgr(t.color("border-subtle")));
    sci(SCI_STYLESETBACK, STYLE_BRACELIGHT, bgr(t.color("bg-active")));
    sci(SCI_STYLESETFORE, STYLE_BRACEBAD, bgr(t.color("status-error")));
    sci(SCI_SETMARGINBACKN, 1, bgr(t.color("bg-canvas")));
    sci(SCI_SETFOLDMARGINCOLOUR, 1, bgr(t.color("bg-canvas")));
    sci(SCI_SETFOLDMARGINHICOLOUR, 1, bgr(t.color("bg-canvas")));
    // 折叠态箭头使用 fg-secondary 提示已收起代码块，展开态使用半透明 fg-muted 保持版面克制
    QColor foldOpen = t.color("fg-muted");
    foldOpen.setAlpha(165);
    const sptr_t foldClosed = abgr(t.color("fg-secondary"));
    const sptr_t foldExpanded = abgr(foldOpen);
    for (int marker : {SC_MARKNUM_FOLDER, SC_MARKNUM_FOLDEREND}) {
        sci(SCI_MARKERSETFORETRANSLUCENT, marker, foldClosed);
        sci(SCI_MARKERSETBACKTRANSLUCENT, marker, foldClosed);
    }
    for (int marker : {SC_MARKNUM_FOLDEROPEN, SC_MARKNUM_FOLDEROPENMID}) {
        sci(SCI_MARKERSETFORETRANSLUCENT, marker, foldExpanded);
        sci(SCI_MARKERSETBACKTRANSLUCENT, marker, foldExpanded);
    }
    sci(SCI_SETMARGINWIDTHN, 0, sci(SCI_TEXTWIDTH, STYLE_LINENUMBER, sptr_t("_99999")));
    sci(SCI_SETMARGINWIDTHN, 1, qRound(6 * m_editorScale));
    sci(SCI_SETMARGINWIDTHN, 2, qRound(10 * m_editorScale));
    sci(SCI_SETMARGINLEFT, 0, qRound(8 * m_editorScale));
    sci(SCI_SETCARETWIDTH, qRound(m_editorScale));
    sci(SCI_INDICSETFORE, 0, bgr(t.color("fg-primary")));
    // STYLECLEARALL也会重置行尾诊断样式，切换主题/字体后恢复语义色。
    sci(SCI_INDICSETFORE, 1, bgr(t.color("status-error")));
    sci(SCI_INDICSETFORE, 2, bgr(t.color("status-modified")));
    sci(SCI_STYLESETFORE, 250, bgr(t.color("status-error")));
    sci(SCI_STYLESETFORE, 251, bgr(t.color("status-modified")));

    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_CARET, abgr(t.color("fg-primary")));
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_CARET_ADDITIONAL, abgr(t.color("fg-secondary")));
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_SELECTION_BACK, abgr(t.color("bg-selection")));
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_SELECTION_ADDITIONAL_BACK, abgr(t.color("bg-selection")));
    // 焦点离开编辑区时自动切换到更淡的失焦选区色，明确提示按键不会进入编辑区
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_SELECTION_INACTIVE_BACK, abgr(t.color("bg-selection-inactive")));
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_SELECTION_INACTIVE_ADDITIONAL_BACK, abgr(t.color("bg-selection-inactive")));
    sci(SCI_SETELEMENTCOLOUR, SC_ELEMENT_CARET_LINE_BACK, abgr(t.color("bg-line-hl")));

    if (m_lang) {
        for (const auto& [style, role] : m_lang->styles)
            sci(SCI_STYLESETFORE, style, bgr(t.color(roleToken(role))));
    }
    sci(SCI_COLOURISE, 0, -1);
}

} // namespace kestrel
