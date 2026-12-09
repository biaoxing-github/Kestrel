#include "panels/SearchPanel.h"

#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPoint>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>

#include "theme/FileIcons.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

enum SearchRole {
    RoleKind = Qt::UserRole + 1, // 0 = 文件分组行，1 = 命中行
    RolePath,
    RoleHitCount,
    RoleLine,
    RoleByteCol,
    RoleByteLen,
    RoleRanges, // QVariantList<QPoint(utf16Start, utf16End)>
};

QToolButton* makeToggle(QWidget* parent, const QString& tip)
{
    auto* b = new QToolButton(parent);
    b->setObjectName("ToggleIconButton");
    b->setCheckable(true);
    b->setAutoRaise(true);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    b->setFixedSize(22, 22);
    b->setIconSize({13, 13});
    b->setToolTip(tip);
    return b;
}

} // namespace

// 文件分组行绘制文件名与右侧命中数胶囊；命中行绘制行号并按 ranges 高亮匹配文本。
class SearchResultDelegate : public QStyledItemDelegate {
public:
    SearchResultDelegate(const Theme& theme, const QTreeView* tree, QObject* parent)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
        , m_tree(tree)
    {
        m_mono.setFamily("NSimSun");
        m_mono.setPixelSize(11);
        m_badgeMono = m_mono;
        m_badgeMono.setPixelSize(10);
    }

    void applyTheme(const Theme& theme) { m_theme = theme; }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const bool isFile = index.data(RoleKind).toInt() == 0;
        return {option.rect.width(), isFile ? 26 : 24};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QRect rowRect = option.rect.adjusted(6, 1, -6, -1);
        if (option.state & QStyle::State_Selected) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("bg-active-file"));
            p->drawRoundedRect(rowRect, 4, 4);
        } else if (option.state & QStyle::State_MouseOver) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("ghost-hover"));
            p->drawRoundedRect(rowRect, 4, 4);
        }

        const bool isFile = index.data(RoleKind).toInt() == 0;
        if (isFile)
            paintFileRow(p, option, index, rowRect);
        else
            paintHitRow(p, option, index, rowRect);
        p->restore();
    }

private:
    void paintFileRow(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index,
                      const QRect& rowRect) const
    {
        const QRect r = rowRect.adjusted(6, 0, -6, 0);
        int x = r.left();

        const bool expanded = m_tree->isExpanded(index);
        p->drawPixmap(x, r.top() + (r.height() - 11) / 2,
                      icons::pixmap(expanded ? "chevron-down" : "chevron-right", m_theme.color("fg-muted"), 11));
        x += 15;

        const QIcon icon = index.data(Qt::DecorationRole).value<QIcon>();
        if (!icon.isNull()) {
            icon.paint(p, QRect(x, r.top() + (r.height() - 14) / 2, 14, 14));
            x += 19;
        }

        // 对应原型 .seg-badge：15px 高胶囊计数
        const QString countText = QString::number(index.data(RoleHitCount).toInt());
        p->setFont(m_badgeMono);
        const QFontMetrics countFm(m_badgeMono);
        const int badgeW = std::max(16, countFm.horizontalAdvance(countText) + 8);
        const QRect badgeRect(r.right() - badgeW, r.top() + (r.height() - 15) / 2, badgeW, 15);

        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.color("bg-subtle"));
        p->drawRoundedRect(badgeRect, 7.5, 7.5);
        p->setPen(m_theme.color("fg-secondary"));
        p->drawText(badgeRect, Qt::AlignCenter, countText);

        QFont nameFont = option.font;
        nameFont.setPixelSize(12);
        nameFont.setWeight(QFont::Medium);
        p->setFont(nameFont);
        p->setPen(m_theme.color("fg-primary"));
        const QRect nameRect(x, r.top(), std::max(0, badgeRect.left() - x - 6), r.height());
        const QString text =
            p->fontMetrics().elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideMiddle, nameRect.width());
        p->drawText(nameRect, Qt::AlignVCenter | Qt::AlignLeft, text);
    }

    void paintHitRow(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index,
                     const QRect& rowRect) const
    {
        const QRect r = rowRect.adjusted(14, 0, -6, 0);
        p->setFont(m_badgeMono);
        const QString lnStr = QString::number(index.data(RoleLine).toInt());
        const int lnW = 28;
        p->setPen(m_theme.color("fg-muted"));
        p->drawText(QRect(r.left(), r.top(), lnW, r.height()), Qt::AlignVCenter | Qt::AlignRight, lnStr);

        p->setFont(m_mono);
        const QFontMetrics fm(m_mono);
        const int textX = r.left() + lnW + 8;
        const int maxW = r.right() - textX;
        if (maxW <= 0)
            return;

        const QString rawLine = index.data(Qt::DisplayRole).toString();
        // 去掉行首空白，让不同缩进层级的命中片段左对齐并把偏移同步到高亮区间
        int lead = 0;
        while (lead < rawLine.size() && (rawLine[lead] == QLatin1Char(' ') || rawLine[lead] == QLatin1Char('\t')))
            ++lead;
        const QString lineText = rawLine.mid(lead);
        const QVariantList ranges = index.data(RoleRanges).toList();
        const QColor normalFg = (option.state & (QStyle::State_Selected | QStyle::State_MouseOver))
                                    ? m_theme.color("fg-primary")
                                    : m_theme.color("fg-secondary");
        const QColor matchFg = m_theme.color("status-modified");
        const QColor matchBg = m_theme.color("status-modified-bg");

        p->setClipRect(QRect(textX, r.top(), maxW, r.height()));
        int curX = textX;
        int pos = 0;

        auto drawSegment = [&](const QString& seg, bool highlight) {
            if (seg.isEmpty() || curX >= r.right())
                return;
            const int avail = r.right() - curX;
            QString shown = seg;
            int w = fm.horizontalAdvance(shown);
            if (w > avail) {
                shown = fm.elidedText(shown, Qt::ElideRight, avail);
                w = fm.horizontalAdvance(shown);
            }
            if (highlight) {
                p->setPen(Qt::NoPen);
                p->setBrush(matchBg);
                p->drawRoundedRect(QRectF(curX - 1, r.top() + 3, w + 2, r.height() - 6), 2, 2);
                p->setPen(matchFg);
            } else {
                p->setPen(normalFg);
            }
            p->drawText(QRect(curX, r.top(), w + 2, r.height()), Qt::AlignVCenter | Qt::AlignLeft, shown);
            curX = (shown.size() < seg.size()) ? r.right() : (curX + w);
        };

        for (const QVariant& v : ranges) {
            const QPoint span = v.toPoint();
            const int start = std::clamp(span.x() - lead, pos, int(lineText.size()));
            const int end = std::clamp(span.y() - lead, start, int(lineText.size()));
            drawSegment(lineText.mid(pos, start - pos), false);
            drawSegment(lineText.mid(start, end - start), true);
            pos = end;
        }
        drawSegment(lineText.mid(pos), false);
    }

    Theme m_theme;
    const QTreeView* m_tree;
    QFont m_mono;
    QFont m_badgeMono;
};

SearchPanel::SearchPanel(const Theme& theme, const FileIcons& fileIcons, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_fileIcons(fileIcons)
{
    setObjectName("SearchPanel");

    auto* controls = new QWidget(this);
    controls->setObjectName("SearchControls");
    auto* ctrlLayout = new QVBoxLayout(controls);
    ctrlLayout->setContentsMargins(10, 4, 10, 8);
    ctrlLayout->setSpacing(6);

    auto* headingRow = new QHBoxLayout;
    headingRow->setContentsMargins(0, 0, 0, 0);
    headingRow->setSpacing(2);
    auto* heading = new QLabel(QStringLiteral("项目全文搜索"), controls);
    heading->setObjectName("SectionHeadingCompact");
    m_caseBtn = makeToggle(controls, QStringLiteral("区分大小写"));
    m_wordBtn = makeToggle(controls, QStringLiteral("全词匹配"));
    m_regexBtn = makeToggle(controls, QStringLiteral("正则表达式"));
    headingRow->addWidget(heading);
    headingRow->addStretch();
    headingRow->addWidget(m_caseBtn);
    headingRow->addWidget(m_wordBtn);
    headingRow->addWidget(m_regexBtn);
    ctrlLayout->addLayout(headingRow);

    m_query = new QLineEdit(controls);
    m_query->setObjectName("SearchInput");
    m_query->setPlaceholderText(QStringLiteral("搜索项目文本…"));
    m_query->setFixedHeight(26);
    ctrlLayout->addWidget(m_query);

    m_include = new QLineEdit(controls);
    m_include->setObjectName("FilterInput");
    m_include->setPlaceholderText(QStringLiteral("包含文件，如 *.py, *.go"));
    m_include->setFixedHeight(24);
    ctrlLayout->addWidget(m_include);

    m_exclude = new QLineEdit(controls);
    m_exclude->setObjectName("FilterInput");
    m_exclude->setPlaceholderText(QStringLiteral("排除文件，如 build/**"));
    m_exclude->setFixedHeight(24);
    ctrlLayout->addWidget(m_exclude);

    m_summary = new QLabel(QStringLiteral("输入关键字在项目中搜索"), controls);
    m_summary->setObjectName("SearchSummary");
    ctrlLayout->addWidget(m_summary);

    m_model = new QStandardItemModel(this);

    m_tree = new QTreeView(this);
    m_tree->setObjectName("SearchTree");
    m_tree->setModel(m_model);
    m_delegate = new SearchResultDelegate(theme, m_tree, this);
    m_tree->setItemDelegate(m_delegate);
    m_tree->setHeaderHidden(true);
    m_tree->setRootIsDecorated(false);
    m_tree->setIndentation(0);
    m_tree->setAnimated(false);
    m_tree->setMouseTracking(true);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(controls);
    layout->addWidget(m_tree, 1);

    // U5：输入停止 150ms 后发起搜索；回车立刻触发
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(150);
    connect(m_debounce, &QTimer::timeout, this, &SearchPanel::emitSearchNow);

    connect(m_query, &QLineEdit::textChanged, this, &SearchPanel::scheduleSearch);
    connect(m_include, &QLineEdit::textChanged, this, &SearchPanel::scheduleSearch);
    connect(m_exclude, &QLineEdit::textChanged, this, &SearchPanel::scheduleSearch);
    connect(m_caseBtn, &QToolButton::toggled, this, &SearchPanel::scheduleSearch);
    connect(m_wordBtn, &QToolButton::toggled, this, &SearchPanel::scheduleSearch);
    connect(m_regexBtn, &QToolButton::toggled, this, &SearchPanel::scheduleSearch);
    connect(m_query, &QLineEdit::returnPressed, this, &SearchPanel::emitSearchNow);
    connect(m_include, &QLineEdit::returnPressed, this, &SearchPanel::emitSearchNow);
    connect(m_exclude, &QLineEdit::returnPressed, this, &SearchPanel::emitSearchNow);

    connect(m_tree, &QTreeView::clicked, this, [this](const QModelIndex& idx) {
        if (idx.data(RoleKind).toInt() == 0) {
            m_tree->setExpanded(idx, !m_tree->isExpanded(idx));
            return;
        }
        emit hitActivated(idx.data(RolePath).toString(), idx.data(RoleLine).toInt(), idx.data(RoleByteCol).toInt(),
                          idx.data(RoleByteLen).toInt());
    });

    applyTheme(theme);
}

void SearchPanel::focusInput()
{
    m_query->setFocus();
    m_query->selectAll();
}

void SearchPanel::setActiveGeneration(quint64 gen)
{
    m_activeGen = gen;
    m_model->clear();
    m_fileRows.clear();
    m_summary->setText(QStringLiteral("搜索中…"));
}

void SearchPanel::appendHits(quint64 gen, const QJsonArray& files)
{
    if (gen != m_activeGen)
        return;

    for (const QJsonValue& fileVal : files) {
        const QJsonObject fileObj = fileVal.toObject();
        const QString relPath = fileObj.value(QStringLiteral("path")).toString();
        const QJsonArray hits = fileObj.value(QStringLiteral("hits")).toArray();
        if (relPath.isEmpty() || hits.isEmpty())
            continue;

        QStandardItem* fileItem = nullptr;
        auto it = m_fileRows.constFind(relPath);
        if (it == m_fileRows.constEnd()) {
            fileItem = new QStandardItem(m_fileIcons.iconForPath(relPath), relPath);
            fileItem->setData(0, RoleKind);
            fileItem->setData(relPath, RolePath);
            fileItem->setData(0, RoleHitCount);
            m_fileRows.insert(relPath, m_model->rowCount());
            m_model->appendRow(fileItem);
        } else {
            fileItem = m_model->item(*it);
        }

        for (const QJsonValue& hitVal : hits) {
            const QJsonObject h = hitVal.toObject();
            const QString text = h.value(QStringLiteral("text")).toString();
            const int line = h.value(QStringLiteral("line")).toInt();
            const int col = h.value(QStringLiteral("col")).toInt();

            QVariantList rangeList;
            int byteLen = 0;
            const QJsonArray ranges = h.value(QStringLiteral("ranges")).toArray();
            for (const QJsonValue& rv : ranges) {
                const QJsonArray pair = rv.toArray();
                if (pair.size() == 2) {
                    const int s = pair[0].toInt();
                    const int e = pair[1].toInt();
                    rangeList.append(QPoint(s, e));
                    if (byteLen == 0 && e > s)
                        byteLen = text.mid(s, e - s).toUtf8().size();
                }
            }

            auto* hitItem = new QStandardItem(text);
            hitItem->setData(1, RoleKind);
            hitItem->setData(relPath, RolePath);
            hitItem->setData(line, RoleLine);
            hitItem->setData(col, RoleByteCol);
            hitItem->setData(byteLen, RoleByteLen);
            hitItem->setData(rangeList, RoleRanges);
            fileItem->appendRow(hitItem);
        }

        fileItem->setData(fileItem->rowCount(), RoleHitCount);
        m_tree->expand(fileItem->index());
    }
}

void SearchPanel::finishSearch(quint64 gen, const QJsonObject& stats)
{
    if (gen != m_activeGen)
        return;
    const int files = stats.value(QStringLiteral("files")).toInt();
    const int hits = stats.value(QStringLiteral("hits")).toInt();
    const int ms = stats.value(QStringLiteral("ms")).toInt();
    const bool truncated = stats.value(QStringLiteral("truncated")).toBool();
    QString text = QStringLiteral("%1 文件 · %2 命中 · %3 ms").arg(files).arg(hits).arg(ms);
    if (truncated)
        text += QStringLiteral("（已截断）");
    m_summary->setText(text);
}

void SearchPanel::clearResults(const QString& hint)
{
    m_activeGen = 0;
    m_model->clear();
    m_fileRows.clear();
    m_summary->setText(hint.isEmpty() ? QStringLiteral("输入关键字在项目中搜索") : hint);
}

void SearchPanel::applyTheme(const Theme& theme)
{
    m_theme = theme;
    const QColor fg = theme.color("icon-secondary");
    const QColor hover = theme.color("fg-primary");
    m_caseBtn->setIcon(icons::make("case-sensitive", fg, hover, 13));
    m_wordBtn->setIcon(icons::make("whole-word", fg, hover, 13));
    m_regexBtn->setIcon(icons::make("regex", fg, hover, 13));
    m_delegate->applyTheme(theme);
    for (int i = 0; i < m_model->rowCount(); ++i) {
        QStandardItem* item = m_model->item(i);
        item->setIcon(m_fileIcons.iconForPath(item->data(RolePath).toString()));
    }
    m_tree->viewport()->update();
}

void SearchPanel::scheduleSearch()
{
    m_debounce->start();
}

void SearchPanel::emitSearchNow()
{
    m_debounce->stop();
    const QString q = m_query->text();
    if (q.isEmpty()) {
        clearResults();
        return;
    }
    QJsonObject opts;
    opts.insert(QStringLiteral("caseSensitive"), m_caseBtn->isChecked());
    opts.insert(QStringLiteral("wholeWord"), m_wordBtn->isChecked());
    opts.insert(QStringLiteral("regex"), m_regexBtn->isChecked());
    opts.insert(QStringLiteral("include"), m_include->text().trimmed());
    opts.insert(QStringLiteral("exclude"), m_exclude->text().trimmed());
    emit searchRequested(q, opts);
}

} // namespace kestrel
