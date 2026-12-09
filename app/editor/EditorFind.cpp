#include "editor/EditorView.h"

namespace kestrel {
namespace {
int flags(const FindOptions& o)
{
    return (o.caseSensitive ? SCFIND_MATCHCASE : 0) | (o.wholeWord ? SCFIND_WHOLEWORD : 0) |
           (o.regex ? SCFIND_REGEXP | SCFIND_CXX11REGEX : 0);
}
} // namespace

QList<QPair<sptr_t, sptr_t>> EditorView::matches(const QByteArray& text, const FindOptions& o)
{
    QList<QPair<sptr_t, sptr_t>> result;
    if (text.isEmpty())
        return result;
    sci(SCI_SETSEARCHFLAGS, flags(o));
    sci(SCI_SETSTATUS, SC_STATUS_OK);
    const auto length = sci(SCI_GETLENGTH);
    for (sptr_t from = 0; from <= length;) {
        sci(SCI_SETTARGETSTART, from);
        sci(SCI_SETTARGETEND, length);
        const auto start = sci(SCI_SEARCHINTARGET, text.size(), sptr_t(text.constData()));
        if (start < 0)
            break;
        const auto end = sci(SCI_GETTARGETEND);
        // Scintilla 的 C++ 正则路径不应用 WHOLEWORD；用相同词边界规则过滤结果。
        if (!o.wholeWord || sci(SCI_ISRANGEWORD, start, end))
            result.append({start, end});
        if (end == length)
            break;
        // 零宽正则按一个完整 UTF-8 字符前进，不能停在原地或截断多字节字符。
        from = end > start ? end : sci(SCI_POSITIONAFTER, end);
    }
    if (sci(SCI_GETSTATUS) == SC_STATUS_WARN_REGEX)
        emit message(QStringLiteral("查找正则表达式无效"));
    return result;
}

void EditorView::clearHighlights()
{
    sci(SCI_SETINDICATORCURRENT, 0);
    sci(SCI_INDICATORCLEARRANGE, 0, sci(SCI_GETLENGTH));
}

int EditorView::highlightAll(const QString& text, const FindOptions& o)
{
    clearHighlights();
    const auto found = matches(text.toUtf8(), o);
    for (const auto& [start, end] : found)
        sci(SCI_INDICATORFILLRANGE, start, end - start);
    return int(found.size());
}

int EditorView::findNext(const QString& text, const FindOptions& o, bool backward)
{
    const auto found = matches(text.toUtf8(), o);
    if (found.isEmpty())
        return 0;
    const auto cursor = sci(backward ? SCI_GETSELECTIONSTART : SCI_GETSELECTIONEND);
    int selected = backward ? int(found.size()) - 1 : 0;
    if (backward) {
        for (int i = int(found.size()) - 1; i >= 0; --i) {
            if (found[i].first < cursor) {
                selected = i;
                break;
            }
        }
    } else {
        for (int i = 0; i < found.size(); ++i) {
            if (found[i].first >= cursor && !(found[i].first == cursor && found[i].second == cursor)) {
                selected = i;
                break;
            }
        }
    }
    sci(SCI_SETSEL, found[selected].first, found[selected].second);
    sci(SCI_SCROLLCARET);
    return selected + 1;
}

bool EditorView::replaceCurrent(const QString& text, const QString& replacement, const FindOptions& o)
{
    if (text.isEmpty() || sci(SCI_GETREADONLY))
        return false;
    const auto start = sci(SCI_GETSELECTIONSTART), end = sci(SCI_GETSELECTIONEND);
    const auto query = text.toUtf8(), value = replacement.toUtf8();
    sci(SCI_SETSEARCHFLAGS, flags(o));
    sci(SCI_SETTARGETSTART, start);
    sci(SCI_SETTARGETEND, sci(SCI_GETLENGTH));
    if (sci(SCI_SEARCHINTARGET, query.size(), sptr_t(query.constData())) != start || sci(SCI_GETTARGETEND) != end ||
        (o.wholeWord && !sci(SCI_ISRANGEWORD, start, end)))
        return false;
    const auto size = sci(o.regex ? SCI_REPLACETARGETRE : SCI_REPLACETARGET, value.size(), sptr_t(value.constData()));
    sci(SCI_SETSEL, start, start + size);
    return true;
}

int EditorView::replaceAll(const QString& text, const QString& replacement, const FindOptions& o)
{
    if (text.isEmpty() || sci(SCI_GETREADONLY))
        return 0;
    const auto query = text.toUtf8(), value = replacement.toUtf8();
    const auto found = matches(query, o);
    sci(SCI_BEGINUNDOACTION);
    // 先固定原始匹配，再顺序替换；保留后文以支持零宽 lookahead，并重搜捕获组。
    sptr_t offset = 0;
    int replaced = 0;
    for (const auto& [start, end] : found) {
        sci(SCI_SETTARGETSTART, start + offset);
        sci(SCI_SETTARGETEND, sci(SCI_GETLENGTH));
        if (sci(SCI_SEARCHINTARGET, query.size(), sptr_t(query.constData())) != start + offset)
            continue;
        const auto written =
            sci(o.regex ? SCI_REPLACETARGETRE : SCI_REPLACETARGET, value.size(), sptr_t(value.constData()));
        offset += written - (end - start);
        ++replaced;
    }
    sci(SCI_ENDUNDOACTION);
    clearHighlights();
    return replaced;
}
} // namespace kestrel
