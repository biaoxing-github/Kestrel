#include "editor/CompletionPopup.h"

#include <QAbstractListModel>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QListView>
#include <QPainter>
#include <QScrollBar>
#include <QStyledItemDelegate>
#include <QTextBrowser>
#include <QTextDocument>
#include <algorithm>
#include <utility>

#include "core/CoreBridge.h"
#include "core/Settings.h"
#include "editor/Document.h"

namespace kestrel {

namespace {

constexpr int kMinRowHeight = 24;
constexpr int kMaxVisibleRows = 10;
constexpr int kMinListWidth = 310;
constexpr int kMaxListWidth = 420;
constexpr int kMinDocWidth = 260;
constexpr int kMaxDocWidth = 340;
constexpr int kListPadV = 4;

QString escapeCssFontFamily(QString family)
{
    return family.replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('"'), QStringLiteral("\\\""));
}

struct CompletionEntry {
    QJsonObject raw;
    QString label;
    QString detail;
    QString docMd;
    QString filterText;
    QString sortText;
    int originalIndex = 0;
    int score = 0;
    QList<int> matchPositions;
};

enum CompletionRoles {
    LabelRole = Qt::UserRole + 1,
    DetailRole,
    DocMdRole,
    PositionsRole,
};

} // namespace

class CompletionModel : public QAbstractListModel {
public:
    explicit CompletionModel(QObject* parent = nullptr)
        : QAbstractListModel(parent)
    {
    }

    void setItems(const QJsonArray& items, const QString& initialPrefix)
    {
        m_all.clear();
        m_all.reserve(items.size());
        for (int i = 0; i < items.size(); ++i) {
            const QJsonObject obj = items.at(i).toObject();
            const QString label = obj.value(QStringLiteral("label")).toString();
            if (label.isEmpty())
                continue;
            const QString filter = obj.value(QStringLiteral("filter")).toString();
            const QString sort = obj.value(QStringLiteral("sort")).toString();
            m_all.append({obj,
                          label,
                          obj.value(QStringLiteral("detail")).toString(),
                          obj.value(QStringLiteral("doc_md")).toString(),
                          filter.isEmpty() ? label : filter,
                          sort.isEmpty() ? label : sort,
                          i,
                          0,
                          {}});
        }
        applyFilter(initialPrefix);
    }

    void applyFilter(const QString& prefix)
    {
        beginResetModel();
        m_visible.clear();
        const QString query = prefix.trimmed();
        for (CompletionEntry entry : m_all) {
            if (query.isEmpty()) {
                entry.score = 0;
                entry.matchPositions.clear();
                m_visible.append(std::move(entry));
                continue;
            }
            QList<int> filterPos;
            const int filterScore = CoreBridge::fuzzyScore(query, entry.filterText, &filterPos);
            QList<int> labelPos;
            const int labelScore =
                (entry.filterText == entry.label) ? filterScore : CoreBridge::fuzzyScore(query, entry.label, &labelPos);
            const int bestScore = std::max(filterScore, labelScore);
            if (bestScore <= 0)
                continue;
            entry.score = bestScore;
            // 高亮位置始终对应展示文本 label 的字符下标，避免 filterText 与 label 不一致时越界
            entry.matchPositions = (entry.filterText == entry.label) ? std::move(filterPos) : std::move(labelPos);
            m_visible.append(std::move(entry));
        }
        std::stable_sort(m_visible.begin(), m_visible.end(),
                         [&query](const CompletionEntry& a, const CompletionEntry& b) {
                             if (!query.isEmpty() && a.score != b.score)
                                 return a.score > b.score;
                             if (a.sortText != b.sortText)
                                 return a.sortText < b.sortText;
                             return a.originalIndex < b.originalIndex;
                         });
        endResetModel();
    }

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : int(m_visible.size()); }

    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_visible.size())
            return {};
        const CompletionEntry& e = m_visible[index.row()];
        switch (role) {
        case LabelRole:
        case Qt::DisplayRole:
            return e.label;
        case DetailRole:
            return e.detail;
        case DocMdRole:
            return e.docMd;
        case PositionsRole:
            return QVariant::fromValue(e.matchPositions);
        default:
            return {};
        }
    }

    const CompletionEntry* entryAt(int row) const
    {
        if (row < 0 || row >= m_visible.size())
            return nullptr;
        return &m_visible[row];
    }

private:
    QList<CompletionEntry> m_all;
    QList<CompletionEntry> m_visible;
};

class CompletionDelegate : public QStyledItemDelegate {
public:
    explicit CompletionDelegate(const Theme& theme, QObject* parent = nullptr)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
    {
    }

    void setTheme(const Theme& theme) { m_theme = theme; }

    void setFontConfig(const QString& family, int pixelSize)
    {
        m_fontFamily = family;
        m_fontSize = pixelSize;
        m_labelFont = QFont(m_fontFamily);
        m_labelFont.setPixelSize(m_fontSize);
        m_boldFont = m_labelFont;
        m_boldFont.setBold(true);
        m_rowHeight = std::max(kMinRowHeight, QFontMetrics(m_labelFont).height() + 10);
        m_listWidth = std::clamp(m_fontSize * 22, kMinListWidth, kMaxListWidth);
    }

    int rowHeight() const { return m_rowHeight; }
    int listWidth() const { return m_listWidth; }

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        return {m_listWidth, m_rowHeight};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QRect row = opt.rect.adjusted(4, 1, -4, -1);
        const bool selected = opt.state & QStyle::State_Selected;
        const bool hovered = opt.state & QStyle::State_MouseOver;
        if (selected) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("bg-selection"));
            p->drawRoundedRect(row, 4, 4);
        } else if (hovered) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("ghost-hover"));
            p->drawRoundedRect(row, 4, 4);
        }

        const QString label = index.data(LabelRole).toString();
        const QString detail = index.data(DetailRole).toString();
        const QList<int> positions = index.data(PositionsRole).value<QList<int>>();

        const QFontMetrics labelFm(m_labelFont);
        const QFontMetrics boldFm(m_boldFont);

        const int leftX = row.left() + 8;
        const int rightEdge = row.right() - 8;

        // 优先保留完整 label，剩余空间右对齐展示 detail（单行截断）
        const int maxDetailW = detail.isEmpty() ? 0 : std::min(labelFm.horizontalAdvance(detail), row.width() / 2);
        const int labelRight = maxDetailW > 0 ? (rightEdge - maxDetailW - 10) : rightEdge;
        const int availLabelW = std::max(40, labelRight - leftX);
        const QString elidedLabel = labelFm.elidedText(label, Qt::ElideRight, availLabelW);
        const bool wasElided = (elidedLabel != label);

        const QColor normalFg = m_theme.color(selected ? "fg-primary" : "fg-secondary");
        const QColor matchFg = m_theme.color("syn-fn");

        int x = leftX;
        const int baseline = row.top() + (row.height() + labelFm.ascent() - labelFm.descent()) / 2;
        int posIdx = 0;
        for (int i = 0; i < elidedLabel.size(); ++i) {
            while (posIdx < positions.size() && positions[posIdx] < i)
                ++posIdx;
            const bool hit = !wasElided && posIdx < positions.size() && positions[posIdx] == i;
            p->setFont(hit ? m_boldFont : m_labelFont);
            p->setPen(hit ? matchFg : normalFg);
            const QString ch = elidedLabel.mid(i, 1);
            p->drawText(x, baseline, ch);
            x += (hit ? boldFm : labelFm).horizontalAdvance(ch);
        }

        if (!detail.isEmpty() && rightEdge - x > 24) {
            const int availDetailW = rightEdge - x - 8;
            const QString elidedDetail = labelFm.elidedText(detail, Qt::ElideRight, availDetailW);
            p->setFont(m_labelFont);
            p->setPen(m_theme.color("fg-muted"));
            const QRect detailRect(x + 8, row.top(), availDetailW, row.height());
            p->drawText(detailRect, Qt::AlignVCenter | Qt::AlignRight, elidedDetail);
        }

        p->restore();
    }

private:
    Theme m_theme;
    QString m_fontFamily;
    int m_fontSize = 0;
    QFont m_labelFont;
    QFont m_boldFont;
    int m_rowHeight = kMinRowHeight;
    int m_listWidth = kMinListWidth;
};

CompletionPopup::CompletionPopup(const Theme& theme, QWidget* parent)
    : LspPopoverFrame(theme, parent)
{
    setObjectName("CompletionPopup");

    auto* layout = new QHBoxLayout(m_card);
    // 预留 1px 边距，保证内部列表与文档区不盖住 #LspPopoverCard 的 1px 边框
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);

    m_model = new CompletionModel(this);
    m_delegate = new CompletionDelegate(theme, this);

    m_list = new QListView(m_card);
    m_list->setObjectName("CompletionList");
    m_list->setModel(m_model);
    m_list->setItemDelegate(m_delegate);
    m_list->setFocusPolicy(Qt::NoFocus);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setUniformItemSizes(true);
    m_list->setMouseTracking(true);
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setFixedWidth(m_delegate->listWidth());

    m_divider = new QWidget(m_card);
    m_divider->setObjectName("LspPopoverDivider");
    m_divider->setAttribute(Qt::WA_StyledBackground);
    m_divider->setFixedWidth(1);
    m_divider->hide();

    m_docView = new QTextBrowser(m_card);
    m_docView->setObjectName("CompletionDoc");
    m_docView->setFrameShape(QFrame::NoFrame);
    m_docView->setFocusPolicy(Qt::NoFocus);
    m_docView->setOpenLinks(false);
    m_docView->setOpenExternalLinks(false);
    m_docView->setReadOnly(true);
    m_docView->setTextInteractionFlags(Qt::NoTextInteraction);
    m_docView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_docView->document()->setDocumentMargin(10);
    m_docView->setFixedWidth(kMinDocWidth);
    m_docView->hide();

    layout->addWidget(m_list);
    layout->addWidget(m_divider);
    layout->addWidget(m_docView);

    connect(m_list->selectionModel(), &QItemSelectionModel::currentRowChanged, this, [this] {
        syncDocPane();
        if (isVisible())
            updateGeometryForContent();
    });
    // 单击候选项直接确认插入（对齐 VS Code suggestWidget 行为），绝不转移编辑器焦点
    connect(m_list, &QListView::clicked, this, [this](const QModelIndex& idx) {
        if (idx.isValid()) {
            m_list->setCurrentIndex(idx);
            acceptCurrent();
        }
    });
}

void CompletionPopup::showCompletion(quint64 reqId, Document* doc, int baseVersion, int anchorLine, int anchorStartByte,
                                     const QJsonObject& result, const QPoint& globalAnchor, int lineHeight,
                                     const QString& initialPrefix)
{
    if (!doc) {
        hidePopup(false);
        return;
    }

    m_reqId = reqId;
    m_doc = doc;
    m_baseVersion = baseVersion;
    m_anchorLine = anchorLine;
    m_anchorStartByte = anchorStartByte;
    m_incomplete = result.value(QStringLiteral("incomplete")).toBool(false);
    m_lastAnchor = globalAnchor;
    m_lastLineHeight = lineHeight;

    m_model->setItems(result.value(QStringLiteral("items")).toArray(), initialPrefix);
    if (m_model->rowCount() == 0) {
        hidePopup(false);
        return;
    }

    m_list->setCurrentIndex(m_model->index(0, 0));
    m_list->scrollToTop();
    syncDocPane();
    updateGeometryForContent();
    show();
    raise();
}

void CompletionPopup::updateFilter(const QString& prefix)
{
    if (!isVisible())
        return;
    m_model->applyFilter(prefix);
    if (m_model->rowCount() == 0) {
        hidePopup(false);
        return;
    }
    m_list->setCurrentIndex(m_model->index(0, 0));
    m_list->scrollToTop();
    syncDocPane();
    updateGeometryForContent();
}

void CompletionPopup::updateAnchor(const QPoint& globalAnchor, int lineHeight)
{
    m_lastAnchor = globalAnchor;
    m_lastLineHeight = lineHeight;
    if (isVisible())
        updateGeometryForContent();
}

void CompletionPopup::hidePopup(bool emitCancel)
{
    const quint64 req = m_reqId;
    m_reqId = 0;
    m_doc.clear();
    m_baseVersion = -1;
    m_anchorLine = -1;
    m_anchorStartByte = 0;
    m_incomplete = false;
    if (isVisible())
        hide();
    if (emitCancel && req != 0)
        emit cancelled(req);
}

void CompletionPopup::selectNext()
{
    moveSelection(1, true);
}

void CompletionPopup::selectPrevious()
{
    moveSelection(-1, true);
}

void CompletionPopup::selectNextPage()
{
    const int page = std::max(1, m_list->viewport()->height() / m_delegate->rowHeight() - 1);
    moveSelection(page, false);
}

void CompletionPopup::selectPreviousPage()
{
    const int page = std::max(1, m_list->viewport()->height() / m_delegate->rowHeight() - 1);
    moveSelection(-page, false);
}

void CompletionPopup::acceptCurrent()
{
    if (!isVisible() || !m_doc)
        return;
    const int row = m_list->currentIndex().row();
    const CompletionEntry* entry = m_model->entryAt(row);
    if (!entry)
        return;
    Document* doc = m_doc;
    const int version = m_baseVersion;
    const QJsonObject item = entry->raw;
    hidePopup(false);
    emit accepted(doc, version, item);
}

int CompletionPopup::visibleCount() const
{
    return m_model->rowCount();
}

QString CompletionPopup::selectedLabel() const
{
    const CompletionEntry* entry = m_model->entryAt(m_list->currentIndex().row());
    return entry ? entry->label : QString();
}

void CompletionPopup::applyTheme(const Theme& theme)
{
    LspPopoverFrame::applyTheme(theme);
    m_delegate->setTheme(theme);
    applyDocStyle();
    m_list->viewport()->update();
    if (isVisible()) {
        syncDocPane();
        updateGeometryForContent();
    }
}

void CompletionPopup::applySettings(const Settings& settings)
{
    m_fontFamily = settings.value(QStringLiteral("editor.fontFamily")).toString();
    m_fontSize = settings.value(QStringLiteral("editor.fontSize")).toInt();
    m_delegate->setFontConfig(m_fontFamily, m_fontSize);
    m_list->setFixedWidth(m_delegate->listWidth());
    m_docView->setFixedWidth(std::clamp(m_fontSize * 19, kMinDocWidth, kMaxDocWidth));
    applyDocStyle();
    m_list->doItemsLayout();
    m_list->viewport()->update();
    if (isVisible()) {
        syncDocPane();
        updateGeometryForContent();
    }
}

void CompletionPopup::moveSelection(int delta, bool wrap)
{
    const int count = m_model->rowCount();
    if (count <= 0)
        return;
    int cur = m_list->currentIndex().row();
    if (cur < 0)
        cur = 0;
    int next = cur + delta;
    if (wrap)
        next = ((next % count) + count) % count;
    else
        next = std::clamp(next, 0, count - 1);
    const QModelIndex idx = m_model->index(next, 0);
    m_list->setCurrentIndex(idx);
    m_list->scrollTo(idx, QAbstractItemView::EnsureVisible);
}

void CompletionPopup::syncDocPane()
{
    const CompletionEntry* entry = m_model->entryAt(m_list->currentIndex().row());
    const QString docMd = entry ? entry->docMd.trimmed() : QString();
    const bool hasDoc = !docMd.isEmpty();
    m_divider->setVisible(hasDoc);
    m_docView->setVisible(hasDoc);
    if (hasDoc) {
        m_docView->document()->setMarkdown(docMd);
        m_docView->verticalScrollBar()->setValue(0);
    }
}

void CompletionPopup::updateGeometryForContent()
{
    const int rowH = m_delegate->rowHeight();
    const int rows = std::clamp(m_model->rowCount(), 1, kMaxVisibleRows);
    const int listH = rows * rowH + kListPadV * 2 + 2;
    const bool showDoc = m_docView->isVisible();
    const int cardW = m_list->width() + (showDoc ? (1 + m_docView->width()) : 0) + 2;
    const int minDocH = std::max(120, rowH * 4);
    const int cardH = showDoc ? std::max(listH, minDocH) : listH;
    placeAt(m_lastAnchor, m_lastLineHeight, {cardW, cardH}, false);
}

void CompletionPopup::applyDocStyle()
{
    QFont docFont(m_fontFamily);
    docFont.setPixelSize(m_fontSize);
    m_docView->document()->setDefaultFont(docFont);

    const QString fg = m_theme.color("fg-primary").name();
    const QString fgMuted = m_theme.color("fg-secondary").name();
    const QString codeBg = m_theme.color("bg-subtle").name();
    const QString linkFg = m_theme.color("syn-fn").name();
    const QString family = escapeCssFontFamily(m_fontFamily);
    const QString css = QStringLiteral("body { color: %1; font-family: \"%5\"; font-size: %6px; line-height: 1.45; }"
                                       "p { margin: 0 0 6px 0; }"
                                       "code { font-family: \"%5\"; font-size: %6px; background-color: %2; }"
                                       "pre { font-family: \"%5\"; font-size: %6px; background-color: %2; "
                                       "margin: 0 0 6px 0; padding: 6px 8px; }"
                                       "blockquote { color: %3; margin: 4px 0 4px 8px; }"
                                       "a { color: %4; text-decoration: none; }")
                            .arg(fg, codeBg, fgMuted, linkFg, family)
                            .arg(m_fontSize);
    m_docView->document()->setDefaultStyleSheet(css);
}

} // namespace kestrel
