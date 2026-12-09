#include "shell/CommandPalette.h"

#include <QAbstractListModel>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <limits>
#include <utility>

#include "core/CoreBridge.h"
#include "shell/PopoverShadow.h"
#include "theme/FileIcons.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

constexpr int kRowHeight = 32;

enum PaletteRole {
    RoleGroup = Qt::UserRole + 1,
    RoleShortcut,
    RolePositions,   // QList<int> 命中字符 UTF-16 起始下标
    RoleLoaded,      // bool 所在页是否已装入缓存
    RoleId,          // QString 当前行稳定条目 id（缺页时为空）
    RoleDescription, // QString 行内次要描述（任务命令预览等）
    RoleDetail,      // QString 选中项底部只读详情预览
};

struct CachedRow {
    FuzzyRowData data;
    int explicitIndex = -1;
    mutable bool iconResolved = false;
    mutable QIcon icon;
};

struct CachedPage {
    quint32 start = 0;
    quint64 lruTick = 0;
    QList<CachedRow> rows;
};

} // namespace

// 分页虚拟列表模型：参考 nucleo Snapshot（MPL-2.0）、Helix picker.rs（MPL-2.0，仅参考结构）与
// VS Code quickInputList.ts / listView.ts（MIT，总量与可见呈现分离思路）：
// 完整排序结果留在 Rust，模型 rowCount 始终等于 total，仅按 128 行页懒加载并最多缓存 6 页。
class PaletteModel : public QAbstractListModel {
public:
    PaletteModel(const QList<PaletteItem>& explicitItems, const QHash<QString, int>& explicitIndexById,
                 const FileIcons& fileIcons, std::function<void(quint32)> requestPage, QObject* parent)
        : QAbstractListModel(parent)
        , m_explicitItems(explicitItems)
        , m_explicitIndexById(explicitIndexById)
        , m_fileIcons(fileIcons)
        , m_requestPage(std::move(requestPage))
    {
    }

    quint64 snapshot() const { return m_snapshot; }
    int cachedPageCount() const { return int(m_pages.size()); }
    bool hasPage(quint32 pageIndex) const { return m_pages.contains(pageIndex); }

    void clear()
    {
        m_snapshot = 0;
        m_pages.clear();
        if (m_total == 0)
            return;
        beginResetModel();
        m_total = 0;
        endResetModel();
    }

    // 切换快照版本并同步总行数；清空旧快照页缓存，避免把旧快照行当作新快照渲染或执行。
    void setSnapshotMeta(quint64 snapshot, int total)
    {
        m_snapshot = snapshot;
        m_pages.clear();
        if (m_total == 0 && total > 0) {
            beginResetModel();
            m_total = total;
            endResetModel();
        } else if (total > m_total) {
            beginInsertRows({}, m_total, total - 1);
            m_total = total;
            endInsertRows();
        } else if (total < m_total) {
            beginRemoveRows({}, total, m_total - 1);
            m_total = total;
            endRemoveRows();
        }
    }

    // 写入当前快照的单页（最多 128 行），按 LRU 维持至多 6 页上限并仅刷新该页范围。
    void applyPage(quint64 snapshot, quint32 start, const QList<FuzzyRowData>& rows, quint32 protectedFirstPage,
                   quint32 protectedLastPage)
    {
        if (snapshot == 0 || snapshot != m_snapshot || start % CommandPalette::kPageSize != 0)
            return;
        const quint32 pageIndex = start / CommandPalette::kPageSize;
        if (!m_pages.contains(pageIndex) && m_pages.size() >= CommandPalette::kMaxCachedPages)
            evictOnePage(protectedFirstPage, protectedLastPage);

        CachedPage page;
        page.start = start;
        page.lruTick = ++m_lruTick;
        page.rows.reserve(rows.size());
        for (const FuzzyRowData& row : rows) {
            const int expIdx = m_explicitIndexById.value(row.id, -1);
            page.rows.append(CachedRow{row, expIdx});
        }
        m_pages.insert(pageIndex, std::move(page));

        if (!rows.isEmpty() && int(start) < m_total) {
            const int first = int(start);
            const int last = std::min(m_total - 1, first + int(rows.size()) - 1);
            emit dataChanged(index(first, 0), index(last, 0));
        }
    }

    const CachedRow* rowAt(int row) const
    {
        if (row < 0 || row >= m_total)
            return nullptr;
        const quint32 pageIndex = quint32(row) / CommandPalette::kPageSize;
        const auto it = m_pages.find(pageIndex);
        if (it == m_pages.end())
            return nullptr;
        it.value().lruTick = ++m_lruTick;
        const int offset = row - int(it.value().start);
        if (offset < 0 || offset >= it.value().rows.size())
            return nullptr;
        return &it.value().rows[offset];
    }

    QString idAt(int row) const
    {
        const CachedRow* entry = rowAt(row);
        return entry ? entry->data.id : QString();
    }

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : m_total; }

    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_total)
            return {};
        const CachedRow* entry = rowAt(index.row());
        if (!entry) {
            // 缺页时返回统一占位态，并交由外部按 pageIndex 去重合并请求。
            if (m_requestPage && m_snapshot != 0 && (role == RoleLoaded || role == Qt::DisplayRole))
                m_requestPage(quint32(index.row()) / CommandPalette::kPageSize);
            if (role == RoleLoaded)
                return false;
            return {};
        }
        if (role == RoleLoaded)
            return true;
        if (role == RoleId)
            return entry->data.id;

        const PaletteItem* explicitItem = (entry->explicitIndex >= 0 && entry->explicitIndex < m_explicitItems.size() &&
                                           m_explicitItems[entry->explicitIndex].id == entry->data.id)
                                              ? &m_explicitItems[entry->explicitIndex]
                                              : nullptr;
        switch (role) {
        case Qt::DisplayRole:
            return entry->data.title;
        case Qt::DecorationRole:
            if (explicitItem)
                return explicitItem->icon;
            if (!entry->iconResolved) {
                entry->icon =
                    entry->data.kind == FuzzyKind::File ? m_fileIcons.iconForPath(entry->data.title) : QIcon();
                entry->iconResolved = true;
            }
            return entry->icon;
        case RoleGroup:
            return explicitItem ? explicitItem->group : QStringLiteral("文件");
        case RoleShortcut:
            return explicitItem ? explicitItem->shortcut : QString();
        case RolePositions:
            return QVariant::fromValue(entry->data.positions);
        case RoleDescription:
            return explicitItem ? explicitItem->description : QString();
        case RoleDetail:
            return explicitItem ? explicitItem->detail : QString();
        default:
            return {};
        }
    }

private:
    void evictOnePage(quint32 protectedFirstPage, quint32 protectedLastPage)
    {
        auto victim = m_pages.end();
        quint64 oldestTick = (std::numeric_limits<quint64>::max)();
        // 优先淘汰当前视区之外最久未访问的页。
        for (auto it = m_pages.begin(); it != m_pages.end(); ++it) {
            const quint32 page = it.key();
            if (page >= protectedFirstPage && page <= protectedLastPage)
                continue;
            if (it.value().lruTick < oldestTick) {
                oldestTick = it.value().lruTick;
                victim = it;
            }
        }
        if (victim == m_pages.end()) {
            for (auto it = m_pages.begin(); it != m_pages.end(); ++it) {
                if (it.value().lruTick < oldestTick) {
                    oldestTick = it.value().lruTick;
                    victim = it;
                }
            }
        }
        if (victim != m_pages.end())
            m_pages.erase(victim);
    }

    const QList<PaletteItem>& m_explicitItems;
    const QHash<QString, int>& m_explicitIndexById;
    const FileIcons& m_fileIcons;
    std::function<void(quint32)> m_requestPage;
    quint64 m_snapshot = 0;
    int m_total = 0;
    mutable quint64 m_lruTick = 0;
    mutable QHash<quint32, CachedPage> m_pages;
};

// 每行绘制：固定 32px 行高；缺页时绘制轻量统一占位条，已装入页绘制分组、图标、UTF-16
// 命中高亮、行内次要描述与快捷键胶囊。 行内描述与只读详情预览参考 microsoft/vscode taskQuickPick.ts（MIT，Copyright (c)
// Microsoft Corporation）。
class PaletteDelegate : public QStyledItemDelegate {
public:
    PaletteDelegate(const Theme& theme, QObject* parent)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
    {
        m_kbdFont.setFamily("NSimSun");
        m_kbdFont.setPixelSize(10);
        m_descFont.setFamily("NSimSun");
        m_descFont.setPixelSize(11);
    }

    void applyTheme(const Theme& theme)
    {
        m_theme = theme;
        m_fontsReady = false;
    }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), kRowHeight};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QRect rowRect = option.rect.adjusted(0, 1, 0, -1);
        const bool selected = option.state & QStyle::State_Selected;
        const bool hovered = option.state & QStyle::State_MouseOver;
        if (selected || hovered) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color(selected ? "bg-active-file" : "ghost-hover"));
            p->drawRoundedRect(rowRect, 6, 6);
        }

        const QRect r = rowRect.adjusted(9, 0, -9, 0);
        int x = r.left();

        // 缺页行：使用主题令牌绘制轻量统一空行占位，避免文本测量开销。
        if (!index.data(RoleLoaded).toBool()) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("bg-subtle"));
            const int barY = r.top() + (r.height() - 10) / 2;
            p->drawRoundedRect(QRect(x, barY, 30, 10), 3, 3);
            const int titleW = std::min(160, std::max(40, r.right() - (x + 48)));
            p->drawRoundedRect(QRect(x + 48, barY, titleW, 10), 3, 3);
            p->restore();
            return;
        }

        ensureFonts(option.font);

        // 分组前缀（宽 42px，与原型一致；选中态提亮至 fg-secondary 保证暗色主题对比度）
        p->setFont(m_groupFont);
        p->setPen(m_theme.color(selected ? "fg-secondary" : "fg-muted"));
        p->drawText(QRect(x, r.top(), 42, r.height()), Qt::AlignVCenter | Qt::AlignLeft,
                    index.data(RoleGroup).toString());
        x += 48;

        const QIcon icon = index.data(Qt::DecorationRole).value<QIcon>();
        if (!icon.isNull()) {
            icon.paint(p, QRect(x, r.top() + (r.height() - 14) / 2, 14, 14));
            x += 20;
        }

        // 右侧快捷键 kbd 胶囊
        int rightEdge = r.right();
        const QString shortcut = index.data(RoleShortcut).toString();
        if (!shortcut.isEmpty()) {
            p->setFont(m_kbdFont);
            const int kw = m_kbdMetrics.horizontalAdvance(shortcut) + 12;
            const QRect kbdRect(rightEdge - kw, r.top() + (r.height() - 18) / 2, kw, 18);
            p->setBrush(m_theme.color("bg-subtle"));
            p->setPen(QPen(m_theme.color("border-subtle"), 1));
            p->drawRoundedRect(kbdRect, 4, 4);
            p->setPen(m_theme.color("fg-secondary"));
            p->drawText(kbdRect, Qt::AlignCenter, shortcut);
            rightEdge = kbdRect.left() - 10;
        }

        // 标题与命中字符按连续样式分段绘制，按 UTF-16 单元下标对齐并完整保留代理对（Emoji 等非 BMP 字符）。
        const QString title = index.data(Qt::DisplayRole).toString();
        const QString description = index.data(RoleDescription).toString();
        const QList<int> positions = index.data(RolePositions).value<QList<int>>();

        const QColor normalFg = m_theme.color(selected ? "fg-primary" : "fg-secondary");
        const QColor hitFg = m_theme.color("status-info");

        p->setClipRect(QRect(x, r.top(), std::max(0, rightEdge - x), r.height()));
        int curX = x;
        if (positions.isEmpty()) {
            // 空查询或无高亮下标时单次绘制整串标题，跳过分段循环。
            p->setFont(m_normalFont);
            p->setPen(normalFg);
            const int avail = std::max(0, rightEdge - x);
            const int titleW = m_normalMetrics.horizontalAdvance(title);
            const int drawW = description.isEmpty() ? avail : std::min(avail, titleW);
            p->drawText(QRect(x, r.top(), drawW + 2, r.height()), Qt::AlignVCenter | Qt::AlignLeft, title);
            curX = x + drawW;
        } else {
            int posCursor = 0;
            int i = 0;
            auto codePointLen = [&title](int idx) {
                return (title[idx].isHighSurrogate() && idx + 1 < title.size() && title[idx + 1].isLowSurrogate()) ? 2
                                                                                                                   : 1;
            };
            while (i < title.size() && curX < rightEdge) {
                while (posCursor < positions.size() && positions[posCursor] < i)
                    ++posCursor;
                const bool isHit = posCursor < positions.size() && positions[posCursor] == i;
                const int runStart = i;
                while (i < title.size()) {
                    while (posCursor < positions.size() && positions[posCursor] < i)
                        ++posCursor;
                    const bool curHit = posCursor < positions.size() && positions[posCursor] == i;
                    if (curHit != isHit)
                        break;
                    const int step = codePointLen(i);
                    if (curHit)
                        ++posCursor;
                    i += step;
                }
                const QString run = title.mid(runStart, i - runStart);
                p->setFont(isHit ? m_boldFont : m_normalFont);
                p->setPen(isHit ? hitFg : normalFg);
                const int w = (isHit ? m_boldMetrics : m_normalMetrics).horizontalAdvance(run);
                p->drawText(QRect(curX, r.top(), w + 2, r.height()), Qt::AlignVCenter | Qt::AlignLeft, run);
                curX += w;
            }
        }

        // 行内次要描述（如任务完整命令预览）：紧随标题后以等宽弱化色绘制，超宽时右端省略，完整内容由底部详情区展示。
        if (!description.isEmpty() && curX + 10 < rightEdge) {
            const int descX = curX + 10;
            const int descW = rightEdge - descX;
            p->setFont(m_descFont);
            p->setPen(m_theme.color(selected ? "fg-secondary" : "fg-muted"));
            const QString elided = m_descMetrics.elidedText(description, Qt::ElideRight, descW);
            p->drawText(QRect(descX, r.top(), descW, r.height()), Qt::AlignVCenter | Qt::AlignLeft, elided);
        }

        p->restore();
    }

private:
    void ensureFonts(const QFont& base) const
    {
        if (m_fontsReady && m_baseFamily == base.family())
            return;
        m_baseFamily = base.family();
        m_groupFont = base;
        m_groupFont.setPixelSize(11);
        m_normalFont = base;
        m_normalFont.setPixelSize(12);
        m_boldFont = m_normalFont;
        m_boldFont.setWeight(QFont::DemiBold);
        m_normalMetrics = QFontMetrics(m_normalFont);
        m_boldMetrics = QFontMetrics(m_boldFont);
        m_kbdMetrics = QFontMetrics(m_kbdFont);
        m_descMetrics = QFontMetrics(m_descFont);
        m_fontsReady = true;
    }

    Theme m_theme;
    QFont m_kbdFont;
    QFont m_descFont;
    mutable bool m_fontsReady = false;
    mutable QString m_baseFamily;
    mutable QFont m_groupFont;
    mutable QFont m_normalFont;
    mutable QFont m_boldFont;
    mutable QFontMetrics m_normalMetrics{QFont()};
    mutable QFontMetrics m_boldMetrics{QFont()};
    mutable QFontMetrics m_kbdMetrics{QFont()};
    mutable QFontMetrics m_descMetrics{QFont()};
};

// 固定行高 O(1) 虚拟列表视图（继承 QListView 保持对象类型、uniformItemSizes 与样式契约）：
// 行高恒定为 kRowHeight，所有布局、滚动、命中测试与绘制均按算术 O(1) 计算，不遍历十万行。
class PaletteListView : public QListView {
public:
    explicit PaletteListView(QWidget* parent = nullptr)
        : QListView(parent)
    {
        setUniformItemSizes(true);
        setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    }

    void setModel(QAbstractItemModel* model) override
    {
        QListView::setModel(model);
        if (model) {
            connect(model, &QAbstractItemModel::rowsRemoved, this, [this] {
                updateGeometries();
                viewport()->update();
            });
        }
    }

    QRect visualRect(const QModelIndex& index) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= totalRows())
            return {};
        return QRect(0, index.row() * kRowHeight - verticalOffset(), viewport()->width(), kRowHeight);
    }

    QModelIndex indexAt(const QPoint& p) const override
    {
        if (!model() || p.y() < 0)
            return {};
        const int row = (p.y() + verticalOffset()) / kRowHeight;
        if (row < 0 || row >= totalRows())
            return {};
        return model()->index(row, 0, rootIndex());
    }

    void scrollTo(const QModelIndex& index, ScrollHint hint = EnsureVisible) override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= totalRows())
            return;
        const int vpH = viewport()->height();
        const int rowTop = index.row() * kRowHeight;
        const int rowBottom = rowTop + kRowHeight;
        const int cur = verticalScrollBar()->value();
        int target = cur;
        if (hint == PositionAtTop) {
            target = rowTop;
        } else if (hint == PositionAtBottom) {
            target = rowBottom - vpH;
        } else if (hint == PositionAtCenter) {
            target = rowTop - (vpH - kRowHeight) / 2;
        } else {
            if (rowTop < cur)
                target = rowTop;
            else if (rowBottom > cur + vpH)
                target = rowBottom - vpH;
        }
        const int maxScroll = std::max(0, totalRows() * kRowHeight - vpH);
        verticalScrollBar()->setValue(std::clamp(target, 0, maxScroll));
    }

    void doItemsLayout() override
    {
        updateGeometries();
        viewport()->update();
    }

    void reset() override
    {
        m_hoverRow = -1;
        QAbstractItemView::reset();
        updateGeometries();
        viewport()->update();
    }

protected:
    int verticalOffset() const override { return verticalScrollBar()->value(); }
    int horizontalOffset() const override { return 0; }

    void updateGeometries() override
    {
        const int totalH = totalRows() * kRowHeight;
        const int vpH = viewport()->height();
        const int maxScroll = std::max(0, totalH - vpH);
        verticalScrollBar()->setRange(0, maxScroll);
        verticalScrollBar()->setPageStep(std::max(kRowHeight, vpH));
        verticalScrollBar()->setSingleStep(kRowHeight);
        if (verticalScrollBar()->value() > maxScroll)
            verticalScrollBar()->setValue(maxScroll);
        horizontalScrollBar()->setRange(0, 0);
    }

    void scrollContentsBy(int, int) override { viewport()->update(); }

    void resizeEvent(QResizeEvent* e) override
    {
        QAbstractScrollArea::resizeEvent(e);
        updateGeometries();
    }

    void dataChanged(const QModelIndex& topLeft, const QModelIndex& bottomRight,
                     const QList<int>& roles = QList<int>()) override
    {
        Q_UNUSED(topLeft);
        Q_UNUSED(bottomRight);
        Q_UNUSED(roles);
        viewport()->update();
    }

    void rowsInserted(const QModelIndex&, int, int) override
    {
        updateGeometries();
        viewport()->update();
    }

    void rowsAboutToBeRemoved(const QModelIndex&, int, int) override {}

    void paintEvent(QPaintEvent* e) override
    {
        if (!model() || !itemDelegate())
            return;
        const int n = totalRows();
        if (n <= 0)
            return;
        QPainter painter(viewport());
        const int offset = verticalOffset();
        const QRect clip = e->rect();
        const int firstRow = std::max(0, (clip.top() + offset) / kRowHeight);
        const int lastRow = std::min(n - 1, (clip.bottom() + offset) / kRowHeight);
        const int curRow = currentIndex().isValid() ? currentIndex().row() : -1;
        const int w = viewport()->width();

        QStyleOptionViewItem opt;
        initViewItemOption(&opt);
        for (int row = firstRow; row <= lastRow; ++row) {
            opt.rect = QRect(0, row * kRowHeight - offset, w, kRowHeight);
            opt.state = QStyle::State_Enabled | QStyle::State_Active;
            if (row == curRow)
                opt.state |= QStyle::State_Selected;
            if (row == m_hoverRow)
                opt.state |= QStyle::State_MouseOver;
            itemDelegate()->paint(&painter, opt, model()->index(row, 0, rootIndex()));
        }
    }

    void selectionChanged(const QItemSelection&, const QItemSelection&) override { viewport()->update(); }

    void currentChanged(const QModelIndex& current, const QModelIndex& previous) override
    {
        if (previous.isValid())
            viewport()->update(visualRect(previous));
        if (current.isValid())
            viewport()->update(visualRect(current));
    }

    void mouseMoveEvent(QMouseEvent* e) override
    {
        const QModelIndex idx = indexAt(e->pos());
        const int nextHover = idx.isValid() ? idx.row() : -1;
        if (nextHover != m_hoverRow) {
            const int oldHover = m_hoverRow;
            m_hoverRow = nextHover;
            if (oldHover >= 0 && model())
                viewport()->update(visualRect(model()->index(oldHover, 0, rootIndex())));
            if (m_hoverRow >= 0 && model())
                viewport()->update(visualRect(model()->index(m_hoverRow, 0, rootIndex())));
        }
    }

    void leaveEvent(QEvent* e) override
    {
        if (m_hoverRow >= 0 && model()) {
            const int oldHover = m_hoverRow;
            m_hoverRow = -1;
            viewport()->update(visualRect(model()->index(oldHover, 0, rootIndex())));
        }
        QAbstractItemView::leaveEvent(e);
    }

    void wheelEvent(QWheelEvent* e) override { QAbstractScrollArea::wheelEvent(e); }

    QRegion visualRegionForSelection(const QItemSelection& selection) const override
    {
        QRegion region;
        const int n = totalRows();
        for (const QItemSelectionRange& range : selection) {
            const int top = std::max(0, range.top());
            const int bottom = std::min(n - 1, range.bottom());
            if (top <= bottom) {
                region +=
                    QRect(0, top * kRowHeight - verticalOffset(), viewport()->width(), (bottom - top + 1) * kRowHeight);
            }
        }
        return region;
    }

private:
    int totalRows() const { return model() ? model()->rowCount(rootIndex()) : 0; }
    int m_hoverRow = -1;
};

CommandPalette::CommandPalette(CoreBridge& core, const Theme& theme, QWidget* parent, QWidget* anchor)
    : QWidget(parent)
    , m_core(core)
    , m_theme(theme)
    , m_fileIcons(std::make_unique<FileIcons>(theme))
    , m_anchor(anchor)
{
    setObjectName("CommandOverlay");
    hide();

    m_dialog = new QWidget(this);
    m_dialog->setObjectName("CommandDialog");
    m_dialog->setAttribute(Qt::WA_StyledBackground);

    auto* inputWrap = new QWidget(m_dialog);
    inputWrap->setObjectName("PaletteInputWrap");
    auto* inputLayout = new QHBoxLayout(inputWrap);
    inputLayout->setContentsMargins(12, 8, 12, 8);
    inputLayout->setSpacing(8);

    m_searchIcon = new QLabel(inputWrap);
    m_input = new QLineEdit(inputWrap);
    m_input->setObjectName("PaletteInput");
    m_input->setPlaceholderText(QStringLiteral("输入文件名、命令或主题名…"));
    m_input->installEventFilter(this);

    auto* escChip = new QLabel(QStringLiteral("Esc"), inputWrap);
    escChip->setObjectName("KbdChip");
    escChip->setAlignment(Qt::AlignCenter);
    escChip->setFixedHeight(18);

    inputLayout->addWidget(m_searchIcon);
    inputLayout->addWidget(m_input, 1);
    inputLayout->addWidget(escChip);

    m_model = new PaletteModel(
        m_explicitItems, m_explicitIndexById, *m_fileIcons,
        [this](quint32 pageIndex) { ensurePageRequested(pageIndex); }, this);
    m_delegate = new PaletteDelegate(theme, this);

    m_list = new PaletteListView(m_dialog);
    m_list->setObjectName("PaletteList");
    m_list->setModel(m_model);
    m_list->setItemDelegate(m_delegate);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setMouseTracking(true);
    m_list->setFocusPolicy(Qt::NoFocus);
    m_list->setUniformItemSizes(true);
    m_list->setMaximumHeight(310);

    m_detailLabel = new QLabel(m_dialog);
    m_detailLabel->setObjectName("PaletteDetail");
    m_detailLabel->setAttribute(Qt::WA_StyledBackground);
    m_detailLabel->setWordWrap(true);
    m_detailLabel->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_detailLabel->hide();

    auto* footer = new QWidget(m_dialog);
    footer->setObjectName("PaletteFooter");
    footer->setAttribute(Qt::WA_StyledBackground);
    auto* footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(12, 7, 12, 7);
    m_hintLabel = new QLabel(QStringLiteral("↑↓ 选择 · Enter 执行 · Esc 关闭"), footer);
    m_hintLabel->setObjectName("PaletteHint");
    auto* meta = new QLabel(QStringLiteral("Kestrel Command"), footer);
    meta->setObjectName("PaletteHintMono");
    footerLayout->addWidget(m_hintLabel);
    footerLayout->addStretch();
    footerLayout->addWidget(meta);

    auto* dlgLayout = new QVBoxLayout(m_dialog);
    // 预留 1px 边距，避免底栏 #PaletteFooter 背景覆盖 #CommandDialog 的 1px border-strong 描边
    dlgLayout->setContentsMargins(1, 1, 1, 1);
    dlgLayout->setSpacing(0);
    dlgLayout->addWidget(inputWrap);
    dlgLayout->addWidget(m_list, 1);
    dlgLayout->addWidget(m_detailLabel);
    dlgLayout->addWidget(footer);

    connect(&m_core, &CoreBridge::fuzzySnapshot, this, &CommandPalette::onFuzzySnapshot);
    connect(&m_core, &CoreBridge::fuzzyRows, this, &CommandPalette::onFuzzyRows);
    connect(&m_core, &CoreBridge::fuzzyLocated, this, &CommandPalette::onFuzzyLocated);

    connect(m_list->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        const int dir = value > m_lastScrollValue ? 1 : (value < m_lastScrollValue ? -1 : 0);
        m_lastScrollValue = value;
        if (!isVisible() || m_snapshot == 0 || m_total == 0)
            return;
        if (!m_programmaticScroll) {
            m_userScrolledViewport = true;
            m_anchorLocateRequest = 0;
            const QModelIndex topIdx = m_list->indexAt(QPoint(4, 4));
            if (topIdx.isValid())
                m_viewportAnchorId = m_model->idAt(topIdx.row());
        }
        requestVisiblePages(dir);
    });

    if (m_list->selectionModel()) {
        connect(m_list->selectionModel(), &QItemSelectionModel::currentChanged, this,
                [this](const QModelIndex& current, const QModelIndex&) {
                    updateDetailPreview();
                    if (m_programmaticSelection || !isVisible())
                        return;
                    m_userChangedSelection = true;
                    m_selectionLocateRequest = 0;
                    m_pendingActivate = {};
                    m_selectedId = current.isValid() ? m_model->idAt(current.row()) : QString();
                });
    }

    connect(m_input, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (!isVisible())
            return;
        // 新 gen 等待首份元数据期间清掉旧结果与选择，避免 Enter/鼠标误触发旧查询动作。
        resetQueryState();
        m_queryGen = m_core.queryFuzzy(m_session, text, m_explicitEntriesJson);
    });
    connect(m_list, &QListView::clicked, this, [this](const QModelIndex& idx) {
        if (!idx.isValid())
            return;
        m_userChangedSelection = true;
        m_selectionLocateRequest = 0;
        activateRow(idx.row(), false);
    });

    if (parent)
        parent->installEventFilter(this);
    applyTheme(theme);
}

CommandPalette::~CommandPalette()
{
    if (m_session != 0)
        m_core.closeFuzzy(std::exchange(m_session, 0));
}

void CommandPalette::replaceExplicitItems(QList<PaletteItem> items)
{
    m_explicitItems = std::move(items);
    m_explicitIndexById.clear();
    m_explicitIndexById.reserve(m_explicitItems.size());
    m_explicitEntriesJson = QJsonArray();
    bool hasSecondary = false;
    for (int i = 0; i < m_explicitItems.size(); ++i) {
        const PaletteItem& item = m_explicitItems[i];
        hasSecondary |= static_cast<bool>(item.runSecondary);
        m_explicitIndexById.insert(item.id, i);
        QJsonObject obj{
            {QStringLiteral("id"), item.id},
            {QStringLiteral("kind"), item.kind},
            {QStringLiteral("title"), item.title},
        };
        if (item.kind == QStringLiteral("file") && !item.path.isEmpty())
            obj.insert(QStringLiteral("path"), item.path);
        m_explicitEntriesJson.append(obj);
    }
    m_hintLabel->setText(hasSecondary ? QStringLiteral("↑↓ 选择 · Enter 当前窗口 · Ctrl+Enter 新窗口 · Esc 关闭")
                                      : QStringLiteral("↑↓ 选择 · Enter 执行 · Esc 关闭"));
}

void CommandPalette::resetQueryState()
{
    m_snapshot = 0;
    m_total = 0;
    m_hasSnapshotForGen = false;
    m_userChangedSelection = false;
    m_userScrolledViewport = false;
    m_lastScrollValue = 0;
    m_selectionLocateRequest = 0;
    m_anchorLocateRequest = 0;
    m_selectedId.clear();
    m_viewportAnchorId.clear();
    m_pageRequests.clear();
    m_requestedPagesForSnapshot.clear();
    m_locateRequests.clear();
    m_pendingActivate = {};
    m_model->clear();
    m_programmaticSelection = true;
    m_list->setCurrentIndex({});
    m_programmaticSelection = false;
    m_detailLabel->clear();
    m_detailLabel->hide();
}

void CommandPalette::open(QList<PaletteItem> items, const QString& root)
{
    if (m_session != 0)
        m_core.closeFuzzy(std::exchange(m_session, 0));
    if (!isVisible() && parentWidget()) {
        QWidget* fw = parentWidget()->focusWidget();
        if (fw && !isAncestorOf(fw))
            m_previousFocus = fw;
    }
    {
        const QSignalBlocker blocker(m_input);
        m_input->clear();
    }
    replaceExplicitItems(std::move(items));
    resetQueryState();
    m_errorShownForSession = false;

    m_session = m_core.openFuzzy(root);
    m_queryGen = m_core.queryFuzzy(m_session, QString(), m_explicitEntriesJson);

    if (parentWidget())
        setGeometry(parentWidget()->rect());
    repositionDialog();
    show();
    raise();
    m_input->setFocus();
}

void CommandPalette::setItems(QList<PaletteItem> items)
{
    replaceExplicitItems(std::move(items));
    if (!isVisible())
        return;
    resetQueryState();
    m_queryGen = m_core.queryFuzzy(m_session, m_input->text(), m_explicitEntriesJson);
    repositionDialog();
}

void CommandPalette::reopenSession(const QString& root, QList<PaletteItem> items)
{
    if (!isVisible())
        return;
    m_core.closeFuzzy(std::exchange(m_session, 0));
    replaceExplicitItems(std::move(items));
    resetQueryState();
    m_errorShownForSession = false;
    m_session = m_core.openFuzzy(root);
    m_queryGen = m_core.queryFuzzy(m_session, m_input->text(), m_explicitEntriesJson);
    repositionDialog();
}

void CommandPalette::onFuzzySnapshot(const FuzzySnapshotData& snapshot)
{
    if (!isVisible() || snapshot.session != m_session || snapshot.gen != m_queryGen)
        return;
    if (m_hasSnapshotForGen && snapshot.snapshot <= m_snapshot)
        return;

    const bool firstSnapshot = !m_hasSnapshotForGen;
    bool selectionWasVisible = true;
    if (!firstSnapshot) {
        // 同 gen 后续快照先记录当前选中与视区锚点 id，再替换为新快照并异步定位。
        const int curRow = m_list->currentIndex().row();
        const QString cachedSelId = m_model->idAt(curRow);
        if (!cachedSelId.isEmpty())
            m_selectedId = cachedSelId;
        const QModelIndex topIdx = m_list->indexAt(QPoint(4, 4));
        const int firstVis = topIdx.isValid() ? topIdx.row() : 0;
        const int visRows =
            std::max(1, (m_list->viewport()->height() > 0 ? m_list->viewport()->height() : 320) / kRowHeight);
        selectionWasVisible = curRow < 0 || (curRow >= firstVis && curRow <= firstVis + visRows);
        if (topIdx.isValid()) {
            const QString topId = m_model->idAt(topIdx.row());
            if (!topId.isEmpty())
                m_viewportAnchorId = topId;
        }
    }

    m_snapshot = snapshot.snapshot;
    m_total = snapshot.total;
    m_hasSnapshotForGen = true;
    m_requestedPagesForSnapshot.clear();
    m_selectionLocateRequest = 0;
    m_anchorLocateRequest = 0;
    m_pendingActivate = {};

    m_model->setSnapshotMeta(m_snapshot, int(m_total));
    repositionDialog();

    if (m_total == 0) {
        m_programmaticSelection = true;
        m_list->setCurrentIndex({});
        m_programmaticSelection = false;
        m_selectedId.clear();
        m_viewportAnchorId.clear();
    } else if (firstSnapshot) {
        m_selectedId.clear();
        m_viewportAnchorId.clear();
        m_userChangedSelection = false;
        m_userScrolledViewport = false;
        setCurrentRowProgrammatically(0, true);
        requestVisiblePages(0);
    } else {
        m_userChangedSelection = false;
        m_userScrolledViewport = false;
        if (!m_selectedId.isEmpty()) {
            m_selectionLocateRequest = m_core.locateFuzzyItem(m_session, m_queryGen, m_snapshot, m_selectedId);
            m_locateRequests.insert(m_selectionLocateRequest,
                                    PendingLocate{m_snapshot, LocateKind::Selection, m_selectedId});
        } else {
            setCurrentRowProgrammatically(0, false);
        }
        if (!selectionWasVisible && !m_viewportAnchorId.isEmpty() && m_viewportAnchorId != m_selectedId) {
            m_anchorLocateRequest = m_core.locateFuzzyItem(m_session, m_queryGen, m_snapshot, m_viewportAnchorId);
            m_locateRequests.insert(m_anchorLocateRequest,
                                    PendingLocate{m_snapshot, LocateKind::ViewportAnchor, m_viewportAnchorId});
        }
        requestVisiblePages(0);
        m_list->viewport()->update();
    }

    // Rust 模糊会话会在每次查询的最终快照携带同一 scan.error，界面按会话去重只提示一次。
    if (!snapshot.error.isEmpty() && !m_errorShownForSession) {
        m_errorShownForSession = true;
        emit message(snapshot.error);
    }
}

void CommandPalette::onFuzzyRows(const FuzzyPageData& page)
{
    if (!isVisible() || page.session != m_session || page.gen != m_queryGen)
        return;
    const auto it = m_pageRequests.find(page.request);
    if (it == m_pageRequests.end())
        return;
    const PendingPage pending = it.value();
    m_pageRequests.erase(it);
    if (pending.snapshot == m_snapshot)
        m_requestedPagesForSnapshot.remove(pending.pageIndex);
    // 过期页或旧快照回复仅清理 pending，不写入模型，也不对旧快照重试。
    if (page.stale || page.snapshot != m_snapshot || page.total != m_total)
        return;

    const auto [visFirstPage, visLastPage] = visiblePageRange();
    m_model->applyPage(m_snapshot, page.start, page.rows, visFirstPage, visLastPage);

    if (m_selectionLocateRequest == 0) {
        const int curRow = m_list->currentIndex().row();
        if (curRow >= int(page.start) && curRow < int(page.start) + int(page.rows.size())) {
            m_selectedId = m_model->idAt(curRow);
            updateDetailPreview();
        }
    }
    if (m_anchorLocateRequest == 0) {
        const QModelIndex topIdx = m_list->indexAt(QPoint(4, 4));
        if (topIdx.isValid() && topIdx.row() >= int(page.start) &&
            topIdx.row() < int(page.start) + int(page.rows.size()))
            m_viewportAnchorId = m_model->idAt(topIdx.row());
    }

    tryCompletePendingActivation();
}

void CommandPalette::onFuzzyLocated(const FuzzyLocationData& location)
{
    if (!isVisible() || location.session != m_session || location.gen != m_queryGen)
        return;
    const auto it = m_locateRequests.find(location.request);
    if (it == m_locateRequests.end())
        return;
    const PendingLocate pending = it.value();
    m_locateRequests.erase(it);
    if (location.stale || location.snapshot != m_snapshot)
        return;

    if (pending.kind == LocateKind::Selection && location.request == m_selectionLocateRequest) {
        m_selectionLocateRequest = 0;
        // 用户在定位往返期间已改选择时，旧定位不得抢回选择。
        if (!m_userChangedSelection && m_total > 0) {
            const int prevRow = m_list->currentIndex().row();
            const int targetRow = (location.found && location.row < m_total) ? int(location.row) : 0;
            if (!location.found)
                m_selectedId.clear();
            const bool shouldScroll = targetRow != prevRow && !m_userScrolledViewport && m_anchorLocateRequest == 0;
            setCurrentRowProgrammatically(targetRow, shouldScroll);
            ensurePageRequested(quint32(targetRow) / kPageSize);
            requestVisiblePages(0);
        }
        tryCompletePendingActivation();
    } else if (pending.kind == LocateKind::ViewportAnchor && location.request == m_anchorLocateRequest) {
        m_anchorLocateRequest = 0;
        if (!m_userScrolledViewport && location.found && location.row < m_total) {
            scrollToRowProgrammatically(int(location.row), QAbstractItemView::PositionAtTop);
            requestVisiblePages(0);
        }
    }
}

std::pair<quint32, quint32> CommandPalette::visiblePageRange() const
{
    if (m_total == 0)
        return {0, 0};
    const QModelIndex top = m_list->indexAt(QPoint(4, 4));
    const int scrollVal = m_list->verticalScrollBar()->value();
    const int scrollRow =
        m_list->verticalScrollMode() == QAbstractItemView::ScrollPerPixel ? scrollVal / kRowHeight : scrollVal;
    const int firstRow = top.isValid() ? top.row() : std::clamp(scrollRow, 0, int(m_total) - 1);
    const int vpH = m_list->viewport()->height() > 0 ? m_list->viewport()->height() : 320;
    const int visRows = std::max(1, vpH / kRowHeight + 2);
    const int lastRow = std::min(int(m_total) - 1, firstRow + visRows);
    return {quint32(firstRow) / kPageSize, quint32(lastRow) / kPageSize};
}

void CommandPalette::ensurePageRequested(quint32 pageIndex)
{
    if (!isVisible() || m_session == 0 || m_queryGen == 0 || m_snapshot == 0)
        return;
    const quint32 start = pageIndex * kPageSize;
    if (start >= m_total)
        return;
    if (m_model->hasPage(pageIndex) || m_requestedPagesForSnapshot.contains(pageIndex))
        return;
    const quint64 req = m_core.requestFuzzyRows(m_session, m_queryGen, m_snapshot, start, kPageSize);
    m_pageRequests.insert(req, PendingPage{m_snapshot, pageIndex});
    m_requestedPagesForSnapshot.insert(pageIndex);
}

void CommandPalette::requestVisiblePages(int scrollDirection)
{
    if (!isVisible() || m_snapshot == 0 || m_total == 0)
        return;
    const auto [firstPage, lastPage] = visiblePageRange();
    for (quint32 p = firstPage; p <= lastPage; ++p)
        ensurePageRequested(p);
    // 沿滚动方向预取相邻一页，保持滚过 128 行页边界时顺滑。
    if (scrollDirection > 0 && (lastPage + 1) * kPageSize < m_total)
        ensurePageRequested(lastPage + 1);
    else if (scrollDirection < 0 && firstPage > 0)
        ensurePageRequested(firstPage - 1);
}

void CommandPalette::setCurrentRowProgrammatically(int row, bool scroll)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    const QModelIndex idx = m_model->index(row, 0);
    m_programmaticSelection = true;
    m_list->setCurrentIndex(idx);
    m_programmaticSelection = false;
    if (scroll)
        scrollToRowProgrammatically(row, QAbstractItemView::EnsureVisible);
}

void CommandPalette::scrollToRowProgrammatically(int row, QAbstractItemView::ScrollHint hint)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    m_programmaticScroll = true;
    m_list->scrollTo(m_model->index(row, 0), hint);
    m_programmaticScroll = false;
}

void CommandPalette::closePalette()
{
    if (!isVisible())
        return;
    m_core.closeFuzzy(std::exchange(m_session, 0));
    m_queryGen = 0;
    resetQueryState();
    m_errorShownForSession = false;
    m_explicitItems.clear();
    m_explicitIndexById.clear();
    m_explicitEntriesJson = QJsonArray();
    hide();
    if (m_previousFocus)
        m_previousFocus->setFocus();
    m_previousFocus.clear();
    emit closed();
}

void CommandPalette::setQuery(const QString& text)
{
    m_input->setText(text);
}

int CommandPalette::visibleCount() const
{
    return m_model->rowCount();
}

int CommandPalette::cachedPageCount() const
{
    return m_model->cachedPageCount();
}

QString CommandPalette::currentDetailText() const
{
    return m_detailLabel->isVisible() ? m_detailLabel->text() : QString();
}

void CommandPalette::triggerSelected(bool secondary)
{
    if (!isVisible() || m_session == 0 || m_queryGen == 0 || m_snapshot == 0 || m_total == 0)
        return;
    if (m_selectionLocateRequest != 0) {
        m_pendingActivate = PendingActivation{true, m_session, m_queryGen, m_snapshot, -1, true, secondary};
        return;
    }
    const QModelIndex cur = m_list->currentIndex();
    activateRow(cur.isValid() ? cur.row() : 0, true, secondary);
}

void CommandPalette::applyTheme(const Theme& theme)
{
    m_theme = theme;
    m_fileIcons->applyTheme(theme);
    m_searchIcon->setPixmap(icons::pixmap("search", theme.color("icon-secondary"), 14));
    m_delegate->applyTheme(theme);
    m_list->viewport()->update();
    update();
}

bool CommandPalette::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible()) {
        setGeometry(parentWidget()->rect());
        repositionDialog();
    } else if (watched == m_input && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Down) {
            moveSelection(1);
            return true;
        }
        if (ke->key() == Qt::Key_Up) {
            moveSelection(-1);
            return true;
        }
        if (ke->key() == Qt::Key_PageDown) {
            moveSelection(std::max(1, m_list->viewport()->height() / kRowHeight));
            return true;
        }
        if (ke->key() == Qt::Key_PageUp) {
            moveSelection(-std::max(1, m_list->viewport()->height() / kRowHeight));
            return true;
        }
        if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            triggerSelected((ke->modifiers() & Qt::ControlModifier) != 0);
            return true;
        }
        if (ke->key() == Qt::Key_Escape) {
            closePalette();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void CommandPalette::paintEvent(QPaintEvent*)
{
    // 不压暗整个窗口（参照 Huncrow / Lapce），仅在面板卡片下方贴预渲染 9-slice 软阴影
    QPainter p(this);
    drawPopoverShadow(p, m_dialog->geometry(), 10, m_theme.dark);
}

void CommandPalette::mousePressEvent(QMouseEvent* event)
{
    if (!m_dialog->geometry().contains(event->pos()))
        closePalette();
}

void CommandPalette::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        closePalette();
        return;
    }
    QWidget::keyPressEvent(event);
}

void CommandPalette::updateDetailPreview()
{
    const QModelIndex cur = m_list->currentIndex();
    const QString detail = cur.isValid() ? m_model->data(cur, RoleDetail).toString() : QString();
    if (detail.isEmpty()) {
        if (m_detailLabel->isVisible()) {
            m_detailLabel->clear();
            m_detailLabel->hide();
            repositionDialog();
        }
        return;
    }
    const bool changed = !m_detailLabel->isVisible() || m_detailLabel->text() != detail;
    if (changed) {
        m_detailLabel->setText(detail);
        m_detailLabel->show();
        repositionDialog();
    }
}

void CommandPalette::repositionDialog()
{
    // 在标题栏中央命令入口正下方居中展开，宽约 560px；按可见上限截断行高计算，避免大结果反复重排。
    const int w = std::min(560, std::max(320, width() - 32));
    const int listH = std::min(320, std::max(44, std::min(m_model->rowCount(), 12) * kRowHeight + 10));
    int detailH = 0;
    if (m_detailLabel->isVisible()) {
        const int rawH = m_detailLabel->heightForWidth(w - 2);
        detailH = std::clamp(rawH > 0 ? rawH + 4 : m_detailLabel->sizeHint().height(), 28, 128);
        m_detailLabel->setFixedHeight(detailH);
    }
    const int h = 40 + listH + detailH + 30;
    int x = (width() - w) / 2;
    int y = 36;
    if (m_anchor) {
        const QPoint topLeft = m_anchor->mapTo(parentWidget(), QPoint(0, 0));
        const int centerX = topLeft.x() + m_anchor->width() / 2;
        x = std::clamp(centerX - w / 2, 16, std::max(16, width() - w - 16));
        y = topLeft.y() + m_anchor->height() + 4;
    }
    const QRect target(x, y, w, std::min(h, height() - y - 24));
    if (m_dialog->geometry() != target) {
        m_dialog->setGeometry(target);
        update();
    }
}

void CommandPalette::moveSelection(int delta)
{
    const int n = m_model->rowCount();
    if (n <= 0)
        return;
    const int cur = m_list->currentIndex().isValid() ? m_list->currentIndex().row() : 0;
    const int next = std::abs(delta) == 1 ? (cur + delta + n) % n : std::clamp(cur + delta, 0, n - 1);
    m_userChangedSelection = true;
    m_selectionLocateRequest = 0;
    m_pendingActivate = {};
    setCurrentRowProgrammatically(next, true);
    m_selectedId = m_model->idAt(next);
    ensurePageRequested(quint32(next) / kPageSize);
    requestVisiblePages(delta > 0 ? 1 : -1);
}

void CommandPalette::activateRow(int row, bool fromSelection, bool secondary)
{
    // 动作必须核对三层身份与当前快照已装入行的真实 id；缺页时发页请求待核验，不执行旧动作。
    if (!isVisible() || m_session == 0 || m_queryGen == 0 || m_snapshot == 0 || m_model->snapshot() != m_snapshot)
        return;
    if (row < 0 || quint32(row) >= m_total)
        return;
    if (fromSelection && m_selectionLocateRequest != 0) {
        m_pendingActivate = PendingActivation{true, m_session, m_queryGen, m_snapshot, -1, true, secondary};
        return;
    }
    const CachedRow* entry = m_model->rowAt(row);
    if (!entry) {
        m_pendingActivate = PendingActivation{true, m_session, m_queryGen, m_snapshot, row, fromSelection, secondary};
        ensurePageRequested(quint32(row) / kPageSize);
        return;
    }
    if (entry->data.id.isEmpty())
        return;
    m_pendingActivate = {};

    if (entry->explicitIndex >= 0 && entry->explicitIndex < m_explicitItems.size() &&
        m_explicitItems[entry->explicitIndex].id == entry->data.id) {
        const PaletteItem& item = m_explicitItems[entry->explicitIndex];
        auto fn = (secondary && item.runSecondary) ? item.runSecondary : item.run;
        closePalette();
        if (fn)
            fn();
        return;
    }
    if (entry->data.kind == FuzzyKind::File && !entry->data.path.isEmpty()) {
        const QString absPath = entry->data.path;
        closePalette();
        emit fileActivated(absPath);
    }
}

void CommandPalette::tryCompletePendingActivation()
{
    if (!m_pendingActivate.active)
        return;
    if (!isVisible() || m_pendingActivate.session != m_session || m_pendingActivate.gen != m_queryGen ||
        m_pendingActivate.snapshot != m_snapshot) {
        m_pendingActivate = {};
        return;
    }
    if (m_pendingActivate.fromSelection && m_selectionLocateRequest != 0)
        return;
    const int curRow = m_list->currentIndex().isValid() ? m_list->currentIndex().row() : 0;
    const int targetRow = m_pendingActivate.fromSelection ? curRow : m_pendingActivate.row;
    if (m_pendingActivate.fromSelection && m_pendingActivate.row >= 0 && curRow != m_pendingActivate.row) {
        m_pendingActivate = {};
        return;
    }
    if (targetRow < 0 || quint32(targetRow) >= m_total) {
        m_pendingActivate = {};
        return;
    }
    if (!m_model->rowAt(targetRow)) {
        m_pendingActivate.row = targetRow;
        ensurePageRequested(quint32(targetRow) / kPageSize);
        return;
    }
    const bool fromSelection = m_pendingActivate.fromSelection;
    const bool secondary = m_pendingActivate.secondary;
    m_pendingActivate = {};
    activateRow(targetRow, fromSelection, secondary);
}

} // namespace kestrel
