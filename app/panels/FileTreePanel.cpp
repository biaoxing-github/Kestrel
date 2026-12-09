#include "panels/FileTreePanel.h"

#include <QDir>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QFont>
#include <QHash>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QSortFilterProxyModel>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

#include "core/Workspace.h"
#include "theme/FileIcons.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

constexpr int kRebuildMinIntervalMs = 500;

// 纯字符串规范化路径（不触发任何磁盘属性查询），统一 `/` 分隔并去除非盘符根尾部 `/`
QString normalizePath(const QString& path)
{
    if (path.isEmpty())
        return {};
    QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    while (clean.size() > 1 && clean.endsWith(QLatin1Char('/')) &&
           !(clean.size() == 3 && clean[1] == QLatin1Char(':'))) {
        clean.chop(1);
    }
    return clean;
}

// 纯字符串提取父目录路径，避免在事件过滤阶段访问磁盘元数据
QString parentDirPath(const QString& normalizedPath)
{
    const int slash = normalizedPath.lastIndexOf(QLatin1Char('/'));
    if (slash < 0)
        return {};
    if (slash == 0)
        return QStringLiteral("/");
    if (slash == 2 && normalizedPath[1] == QLatin1Char(':'))
        return normalizedPath.left(3);
    return normalizedPath.left(slash);
}

// 若 path 等于 oldPrefix 或位于 oldPrefix 子树下，则按路径段前缀映射到 newPrefix
QString remapPathPrefix(const QString& path, const QString& oldPrefix, const QString& newPrefix)
{
    if (path.compare(oldPrefix, Qt::CaseInsensitive) == 0)
        return newPrefix;
    const QString oldWithSlash = oldPrefix.endsWith(QLatin1Char('/')) ? oldPrefix : oldPrefix + QLatin1Char('/');
    if (path.startsWith(oldWithSlash, Qt::CaseInsensitive))
        return newPrefix + path.mid(oldPrefix.size());
    return path;
}

// 判断候选目录及其到 rootPath 之间的所有祖先均处于展开集合，避免预加载已折叠分支的孤立子目录
bool isReachableExpanded(const QString& dirPath, const QString& rootKey, const QHash<QString, QString>& expandedDirs)
{
    QString parent = parentDirPath(dirPath);
    while (!parent.isEmpty()) {
        const QString pKey = parent.toLower();
        if (pKey == rootKey)
            return true;
        if (!expandedDirs.contains(pKey))
            return false;
        const QString next = parentDirPath(parent);
        if (next == parent)
            return false;
        parent = next;
    }
    return false;
}

} // namespace

// 过滤代理：始终隐藏 .git 及 Workspace::isExcluded 命中的条目，按目录逐级过滤；
// 同时放行工作区根路径本身及其祖先目录，保证 setRootIndex(mapFromSource(root)) 有效。
class ExcludeFilterModel : public QSortFilterProxyModel {
public:
    ExcludeFilterModel(const Workspace& workspace, QObject* parent)
        : QSortFilterProxyModel(parent)
        , m_workspace(workspace)
    {
        setDynamicSortFilter(true);
    }

    void setRootPath(const QString& root)
    {
        m_rootPath = root.isEmpty() ? QString() : QDir::cleanPath(root);
        invalidateFilter();
    }

    void refreshFilter() { invalidateFilter(); }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override
    {
        if (m_rootPath.isEmpty())
            return true;
        auto* fs = static_cast<const QFileSystemModel*>(sourceModel());
        const QModelIndex idx = fs->index(sourceRow, 0, sourceParent);
        const QString path = QDir::cleanPath(fs->filePath(idx));

        const QString pathWithSlash = path.endsWith('/') ? path : path + '/';
        if (path.compare(m_rootPath, Qt::CaseInsensitive) == 0 ||
            m_rootPath.startsWith(pathWithSlash, Qt::CaseInsensitive))
            return true;
        const QString rootPrefix = m_rootPath.endsWith('/') ? m_rootPath : m_rootPath + '/';
        if (!path.startsWith(rootPrefix, Qt::CaseInsensitive))
            return false;

        if (fs->fileName(idx).compare(QStringLiteral(".git"), Qt::CaseInsensitive) == 0)
            return false;
        const QString rel = path.mid(rootPrefix.size());
        return !m_workspace.isExcluded(rel, fs->isDir(idx));
    }

    bool lessThan(const QModelIndex& left, const QModelIndex& right) const override
    {
        auto* fs = static_cast<const QFileSystemModel*>(sourceModel());
        const bool leftDir = fs->isDir(left);
        const bool rightDir = fs->isDir(right);
        if (leftDir != rightDir)
            return leftDir; // 目录排在文件前面
        return fs->fileName(left).compare(fs->fileName(right), Qt::CaseInsensitive) < 0;
    }

private:
    const Workspace& m_workspace;
    QString m_rootPath;
};

// 严格对应原型 .tree-item：整行 4px 圆角悬停/激活底色、Lucide 11px 折叠箭头、14px 逐级缩进、
// 主题化文件图标，以及右侧 Git 文件字母徽章与目录汇总圆点。
class FileTreeDelegate : public QStyledItemDelegate {
public:
    struct GitBadge {
        QString letter;
        QString colorToken;
        int priority = 0;
    };

    FileTreeDelegate(const Theme& theme, const QTreeView* tree, const ExcludeFilterModel* proxy, QObject* parent)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
        , m_tree(tree)
        , m_proxy(proxy)
    {
        m_badgeFont.setFamily("NSimSun");
        m_badgeFont.setPixelSize(11);
        m_badgeFont.setWeight(QFont::DemiBold);
    }

    void applyTheme(const Theme& theme) { m_theme = theme; }

    void setGitBadges(QHash<QString, GitBadge> fileBadges, QHash<QString, GitBadge> dirDots)
    {
        m_fileBadges = std::move(fileBadges);
        m_dirDots = std::move(dirDots);
    }

    QString badgeForKey(const QString& key) const
    {
        const auto it = m_fileBadges.constFind(key);
        return it != m_fileBadges.constEnd() ? it->letter : QString();
    }

    bool hasDirDotForKey(const QString& key) const { return m_dirDots.contains(key); }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), 26};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QRect rowRect = option.rect.adjusted(6, 1, -6, -1);
        const bool selected = option.state & QStyle::State_Selected;
        const bool hovered = option.state & QStyle::State_MouseOver;
        if (selected || hovered) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color(selected ? "bg-active-file" : "ghost-hover"));
            p->drawRoundedRect(rowRect, 4, 4);
        }

        // 计算相对工作区根节点的深度，每级缩进 14px，并绘制对齐上级目录箭头中心的 1px 缩进竖线
        int depth = 0;
        const QModelIndex root = m_tree->rootIndex();
        for (QModelIndex cur = index.parent(); cur.isValid() && cur != root; cur = cur.parent())
            ++depth;
        if (depth > 0) {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.color("border-subtle"));
            for (int d = 0; d < depth; ++d) {
                const int gx = rowRect.left() + 8 + d * 14 + 5;
                p->drawRect(gx, option.rect.top(), 1, option.rect.height());
            }
        }

        int x = rowRect.left() + 8 + depth * 14;
        const auto* fs = static_cast<const QFileSystemModel*>(m_proxy->sourceModel());
        const QModelIndex srcIdx = m_proxy->mapToSource(index);
        if (!fs || !srcIdx.isValid()) {
            p->restore();
            return;
        }
        const bool isDir = fs->isDir(srcIdx);
        if (isDir) {
            const bool expanded = m_tree->isExpanded(index);
            const QPixmap chevron =
                icons::pixmap(expanded ? "chevron-down" : "chevron-right", m_theme.color("fg-muted"), 11);
            p->drawPixmap(x, rowRect.top() + (rowRect.height() - 11) / 2, chevron);
        }
        x += 15;

        const QIcon icon = index.data(Qt::DecorationRole).value<QIcon>();
        if (!icon.isNull()) {
            const QIcon::State state = (isDir && m_tree->isExpanded(index)) ? QIcon::On : QIcon::Off;
            icon.paint(p, QRect(x, rowRect.top() + (rowRect.height() - 14) / 2, 14, 14), Qt::AlignCenter, QIcon::Normal,
                       state);
            x += 20;
        }

        const QString pathKey = QDir::cleanPath(fs->filePath(srcIdx)).toLower();
        int rightEdge = rowRect.right() - 8;
        QColor textColor = m_theme.color((selected || hovered) ? "fg-primary" : "fg-secondary");

        if (isDir) {
            if (const auto it = m_dirDots.constFind(pathKey); it != m_dirDots.constEnd()) {
                p->setPen(Qt::NoPen);
                p->setBrush(m_theme.color(it->colorToken));
                p->drawEllipse(QRectF(rightEdge - 6, rowRect.top() + (rowRect.height() - 6.0) / 2.0, 6.0, 6.0));
                rightEdge -= 12;
            }
        } else if (const auto it = m_fileBadges.constFind(pathKey); it != m_fileBadges.constEnd()) {
            const QColor badgeColor = m_theme.color(it->colorToken);
            textColor = badgeColor;
            p->setFont(m_badgeFont);
            p->setPen(badgeColor);
            p->drawText(QRect(rightEdge - 12, rowRect.top(), 12, rowRect.height()), Qt::AlignVCenter | Qt::AlignRight,
                        it->letter);
            rightEdge -= 16;
        }

        QFont f = option.font;
        f.setPixelSize(12);
        if (selected)
            f.setWeight(QFont::Medium);
        p->setFont(f);
        p->setPen(textColor);

        const QRect textRect(x, rowRect.top(), std::max(0, rightEdge - x), rowRect.height());
        const QString name =
            p->fontMetrics().elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, textRect.width());
        p->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, name);
        p->restore();
    }

private:
    Theme m_theme;
    QFont m_badgeFont;
    const QTreeView* m_tree;
    const ExcludeFilterModel* m_proxy;
    QHash<QString, GitBadge> m_fileBadges;
    QHash<QString, GitBadge> m_dirDots;
};

FileTreePanel::FileTreePanel(const Theme& theme, FileIcons& fileIcons, const Workspace& workspace, QWidget* parent)
    : QWidget(parent)
    , m_fileIcons(fileIcons)
{
    setObjectName("FileTreePanel");

    m_stack = new QStackedWidget(this);

    // 页 0：未打开文件夹时的空状态
    auto* emptyPage = new QWidget(m_stack);
    emptyPage->setObjectName("EmptyState");
    auto* emptyLayout = new QVBoxLayout(emptyPage);
    emptyLayout->setContentsMargins(16, 36, 16, 16);
    emptyLayout->setSpacing(10);
    emptyLayout->setAlignment(Qt::AlignTop | Qt::AlignHCenter);

    auto* emptyLabel = new QLabel(QStringLiteral("尚未打开文件夹"), emptyPage);
    emptyLabel->setObjectName("EmptyHint");
    emptyLabel->setAlignment(Qt::AlignCenter);

    auto* openBtn = new QPushButton(QStringLiteral("打开文件夹"), emptyPage);
    openBtn->setObjectName("PrimaryButton");
    openBtn->setCursor(Qt::PointingHandCursor);
    openBtn->setFixedHeight(28);
    openBtn->setMinimumWidth(132);
    connect(openBtn, &QPushButton::clicked, this, &FileTreePanel::openFolderRequested);

    emptyLayout->addWidget(emptyLabel);
    emptyLayout->addWidget(openBtn, 0, Qt::AlignHCenter);
    emptyLayout->addStretch();

    // 页 1：工作区文件树
    auto* treePage = new QWidget(m_stack);
    auto* treeLayout = new QVBoxLayout(treePage);
    treeLayout->setContentsMargins(0, 0, 0, 0);
    treeLayout->setSpacing(0);

    m_headerTitle = new QLabel(QStringLiteral("WORKSPACE"), treePage);
    m_headerTitle->setObjectName("SectionHeading");
    QFont hdrFont = m_headerTitle->font();
    hdrFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.5);
    m_headerTitle->setFont(hdrFont);
    treeLayout->addWidget(m_headerTitle);

    m_fsModel = createFsModel();

    m_proxy = new ExcludeFilterModel(workspace, this);
    m_proxy->setSourceModel(m_fsModel);

    m_tree = new QTreeView(treePage);
    m_tree->setObjectName("FileTree");
    m_tree->setModel(m_proxy);
    m_delegate = new FileTreeDelegate(theme, m_tree, m_proxy, this);
    m_tree->setItemDelegate(m_delegate);
    m_tree->setHeaderHidden(true);
    m_tree->setRootIsDecorated(false);
    m_tree->setIndentation(0);
    m_tree->setAnimated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->setMouseTracking(true);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(0, Qt::AscendingOrder);
    for (int col = 1; col < 4; ++col)
        m_tree->hideColumn(col);
    treeLayout->addWidget(m_tree, 1);

    connect(m_tree, &QTreeView::clicked, this, [this](const QModelIndex& proxyIdx) {
        const QModelIndex srcIdx = m_proxy->mapToSource(proxyIdx);
        if (m_fsModel->isDir(srcIdx)) {
            m_tree->setExpanded(proxyIdx, !m_tree->isExpanded(proxyIdx));
            return;
        }
        emit fileActivated(m_fsModel->filePath(srcIdx));
    });
    connect(m_tree, &QTreeView::expanded, this, [this](const QModelIndex& proxyIdx) {
        if (m_restoringView)
            return;
        const QModelIndex srcIdx = m_proxy->mapToSource(proxyIdx);
        if (!srcIdx.isValid())
            return;
        const QString dir = normalizePath(m_fsModel->filePath(srcIdx));
        if (dir.isEmpty())
            return;
        const QString key = dir.toLower();
        m_expandedDirs.insert(key, dir);
        m_loadedDirs.insert(key);
    });
    connect(m_tree, &QTreeView::collapsed, this, [this](const QModelIndex& proxyIdx) {
        if (m_restoringView)
            return;
        const QModelIndex srcIdx = m_proxy->mapToSource(proxyIdx);
        if (!srcIdx.isValid())
            return;
        m_expandedDirs.remove(normalizePath(m_fsModel->filePath(srcIdx)).toLower());
    });
    if (QItemSelectionModel* sel = m_tree->selectionModel()) {
        connect(sel, &QItemSelectionModel::currentChanged, this, [this](const QModelIndex&, const QModelIndex&) {
            if (!m_restoringView)
                m_desiredCurrentPath.clear();
        });
    }

    m_rebuildTimer.setSingleShot(true);
    connect(&m_rebuildTimer, &QTimer::timeout, this, [this] {
        if (m_rebuildTrailing && !m_pendingModel && !m_rootPath.isEmpty())
            startRebuild();
    });

    m_stack->addWidget(emptyPage);
    m_stack->addWidget(treePage);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(m_stack);
}

QFileSystemModel* FileTreePanel::createFsModel()
{
    auto* model = new QFileSystemModel(this);
    // 4.14 契约：模型自创建起永久设置 DontWatchForChanges，此后不再开启 Qt 目录监听
    model->setOption(QFileSystemModel::DontWatchForChanges, true);
    model->setFilter(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    model->setIconProvider(&m_fileIcons);
    return model;
}

void FileTreePanel::cancelPendingRebuild()
{
    ++m_rebuildGen;
    m_rebuildTimer.stop();
    m_rebuildTrailing = false;
    m_pendingDirs.clear();
    m_remainingExpanded.clear();
    if (m_pendingModel) {
        m_pendingModel->disconnect(this);
        m_pendingModel->deleteLater();
        m_pendingModel = nullptr;
    }
}

void FileTreePanel::setRootPath(const QString& rootPath)
{
    cancelPendingRebuild();
    m_expandedDirs.clear();
    m_loadedDirs.clear();
    m_desiredCurrentPath.clear();
    m_lastRebuildTimer.invalidate();

    m_rootPath = normalizePath(rootPath);
    if (m_rootPath.isEmpty()) {
        m_stack->setCurrentIndex(0);
        return;
    }
    m_loadedDirs.insert(m_rootPath.toLower());
    m_headerTitle->setText(QFileInfo(m_rootPath).fileName().toUpper());
    m_proxy->setRootPath(m_rootPath);
    // 已装载过旧工作区时切到全新 DontWatchForChanges 模型，避免复用旧目录缓存
    if (!m_fsModel->rootPath().isEmpty()) {
        QFileSystemModel* oldModel = m_fsModel;
        m_fsModel = createFsModel();
        m_proxy->setSourceModel(m_fsModel);
        for (int col = 1; col < 4; ++col)
            m_tree->hideColumn(col);
        m_tree->sortByColumn(0, Qt::AscendingOrder);
        oldModel->deleteLater();
    }
    const QModelIndex srcRoot = m_fsModel->setRootPath(m_rootPath);
    m_tree->setRootIndex(m_proxy->mapFromSource(srcRoot));
    m_stack->setCurrentIndex(1);
}

void FileTreePanel::refreshFilter()
{
    m_proxy->refreshFilter();
    if (!m_rootPath.isEmpty()) {
        const QModelIndex srcRoot = m_fsModel->index(m_rootPath);
        if (srcRoot.isValid())
            m_tree->setRootIndex(m_proxy->mapFromSource(srcRoot));
    }
}

void FileTreePanel::setCurrentFile(const QString& absolutePath)
{
    if (m_rootPath.isEmpty() || absolutePath.isEmpty())
        return;
    const QString clean = normalizePath(absolutePath);
    m_desiredCurrentPath = clean;
    const QModelIndex srcIdx = m_fsModel->index(clean);
    if (!srcIdx.isValid())
        return;
    const QModelIndex proxyIdx = m_proxy->mapFromSource(srcIdx);
    if (!proxyIdx.isValid())
        return;
    m_restoringView = true;
    m_tree->setCurrentIndex(proxyIdx);
    m_tree->scrollTo(proxyIdx);
    m_restoringView = false;
    // 定位文档会自动展开父目录；恢复保护跳过了 expanded 槽，必须补记实际可见的目录。
    for (QModelIndex parent = proxyIdx.parent(); parent.isValid() && parent != m_tree->rootIndex();
         parent = parent.parent()) {
        if (m_tree->isExpanded(parent)) {
            const QString dir = normalizePath(m_fsModel->filePath(m_proxy->mapToSource(parent)));
            m_expandedDirs.insert(dir.toLower(), dir);
            m_loadedDirs.insert(dir.toLower());
        }
    }
}

void FileTreePanel::onFileChanges(const QJsonObject& batch)
{
    if (m_rootPath.isEmpty())
        return;
    bool needRebuild = batch.value(QStringLiteral("rescan")).toBool(false);
    const QJsonArray changes = batch.value(QStringLiteral("changes")).toArray();
    QHash<QString, qsizetype> renameDestinations;
    for (qsizetype index = 0; index < changes.size(); ++index) {
        const auto change = changes[index].toObject();
        if (change.value(QStringLiteral("kind")) == QStringLiteral("rename"))
            renameDestinations.insert(normalizePath(change.value(QStringLiteral("path")).toString()).toLower(), index);
    }
    for (qsizetype index = 0; index < changes.size(); ++index) {
        const QJsonObject obj = changes[index].toObject();
        const QString kind = obj.value(QStringLiteral("kind")).toString();
        // 纯 modify 不触发树重建；仅 create / remove / rename 参与判断，且不查询磁盘文件类型
        if (kind != QStringLiteral("create") && kind != QStringLiteral("remove") && kind != QStringLiteral("rename"))
            continue;
        const QString path = normalizePath(obj.value(QStringLiteral("path")).toString());
        const QString oldPath = normalizePath(obj.value(QStringLiteral("oldPath")).toString());

        const QString pathParent = parentDirPath(path).toLower();
        const QString oldParent = parentDirPath(oldPath).toLower();
        const bool pathParentLoaded =
            !path.isEmpty() && (m_loadedDirs.contains(pathParent) || m_expandedDirs.contains(pathParent));
        const bool oldParentLoaded =
            !oldPath.isEmpty() && (m_loadedDirs.contains(oldParent) || m_expandedDirs.contains(oldParent));
        if (pathParentLoaded || oldParentLoaded)
            needRebuild = true;

        // 成对重命名时同步重映射已展开目录与目标选中路径前缀，重建后可保持原展开与选中状态
        if (kind == QStringLiteral("rename") && !oldPath.isEmpty() && !path.isEmpty()) {
            // 后续还有临时→目标时，目标→备份属于替换，不搬走选中路径；大小写改名仍须映射。
            // 只用事件已有路径，不查询磁盘属性，也不猜临时文件名或跨批等待。
            if (oldPath.compare(path, Qt::CaseInsensitive) != 0 &&
                renameDestinations.value(oldPath.toLower(), -1) > index)
                continue;
            QHash<QString, QString> remapped;
            remapped.reserve(m_expandedDirs.size());
            for (auto it = m_expandedDirs.cbegin(); it != m_expandedDirs.cend(); ++it) {
                const QString updated = remapPathPrefix(it.value(), oldPath, path);
                remapped.insert(updated.toLower(), updated);
            }
            m_expandedDirs = std::move(remapped);
            if (!m_desiredCurrentPath.isEmpty()) {
                m_desiredCurrentPath = remapPathPrefix(m_desiredCurrentPath, oldPath, path);
            } else if (m_tree->currentIndex().isValid()) {
                const QModelIndex src = m_proxy->mapToSource(m_tree->currentIndex());
                if (src.isValid()) {
                    const QString cur = normalizePath(m_fsModel->filePath(src));
                    const QString remappedCur = remapPathPrefix(cur, oldPath, path);
                    if (remappedCur != cur)
                        m_desiredCurrentPath = remappedCur;
                }
            }
        }
    }
    if (needRebuild)
        scheduleRebuild();
}

void FileTreePanel::scheduleRebuild()
{
    if (m_rootPath.isEmpty())
        return;
    if (m_pendingModel) {
        // 当前已有异步重建在途：标记末批补刷，待本轮切换完成后按限频间隔再补一次
        m_rebuildTrailing = true;
        return;
    }
    if (!m_lastRebuildTimer.isValid() || m_lastRebuildTimer.elapsed() >= kRebuildMinIntervalMs) {
        startRebuild();
        return;
    }
    // 仍在 500 ms 限频窗口内：保持单次倒计时不延后，窗口结束立刻执行补刷
    m_rebuildTrailing = true;
    if (!m_rebuildTimer.isActive()) {
        const int remaining = std::max(1, kRebuildMinIntervalMs - int(m_lastRebuildTimer.elapsed()));
        m_rebuildTimer.start(remaining);
    }
}

void FileTreePanel::startRebuild()
{
    if (m_rootPath.isEmpty())
        return;
    m_rebuildTimer.stop();
    m_rebuildTrailing = false;
    m_lastRebuildTimer.restart();
    m_rebuildMeasureTimer.restart();
    const quint64 gen = ++m_rebuildGen;

    const QString rootKey = m_rootPath.toLower();
    m_remainingExpanded.clear();
    for (auto it = m_expandedDirs.cbegin(); it != m_expandedDirs.cend(); ++it) {
        if (isReachableExpanded(it.value(), rootKey, m_expandedDirs))
            m_remainingExpanded.append(it.value());
    }
    std::sort(m_remainingExpanded.begin(), m_remainingExpanded.end(), [](const QString& a, const QString& b) {
        const int da = a.count(QLatin1Char('/'));
        const int db = b.count(QLatin1Char('/'));
        return da != db ? da < db : a.compare(b, Qt::CaseInsensitive) < 0;
    });

    m_pendingModel = createFsModel();
    m_pendingDirs.clear();
    m_pendingDirs.insert(rootKey);
    connect(m_pendingModel, &QFileSystemModel::directoryLoaded, this,
            [this, gen](const QString& loadedPath) { onPendingDirectoryLoaded(gen, loadedPath); });
    m_pendingModel->setRootPath(m_rootPath);
}

void FileTreePanel::queueLoadedChildren(const QString& loadedPath)
{
    if (!m_pendingModel || m_remainingExpanded.isEmpty())
        return;
    const QString cleanLoaded = normalizePath(loadedPath);
    const QString loadedKey = cleanLoaded.toLower();

    // 找出所有直接父目录为 loadedKey 的待加载展开目录
    QSet<QString> wantedChildren;
    for (const QString& dir : m_remainingExpanded) {
        if (parentDirPath(dir).toLower() == loadedKey)
            wantedChildren.insert(dir.toLower());
    }
    if (wantedChildren.isEmpty())
        return;

    QStringList alreadyReady;
    const QModelIndex parentIdx = m_pendingModel->index(cleanLoaded);
    if (parentIdx.isValid()) {
        const int rows = m_pendingModel->rowCount(parentIdx);
        for (int r = 0; r < rows; ++r) {
            const QModelIndex child = m_pendingModel->index(r, 0, parentIdx);
            const QString childPath = normalizePath(m_pendingModel->filePath(child));
            const QString childKey = childPath.toLower();
            if (!wantedChildren.contains(childKey))
                continue;
            wantedChildren.remove(childKey);
            if (!m_pendingModel->isDir(child))
                continue;
            if (m_pendingModel->canFetchMore(child)) {
                m_pendingDirs.insert(childKey);
                m_pendingModel->fetchMore(child);
            } else {
                alreadyReady.append(childPath);
            }
        }
    }

    // 清理已调度及在磁盘上已不存在的子目录（含其后代），防止等待不存在目录造成挂起
    QStringList kept;
    kept.reserve(m_remainingExpanded.size());
    for (const QString& dir : m_remainingExpanded) {
        const QString dirKey = dir.toLower();
        if (parentDirPath(dir).toLower() == loadedKey)
            continue;
        bool underMissing = false;
        for (const QString& missingKey : wantedChildren) {
            const QString prefix = missingKey + QLatin1Char('/');
            if (dirKey == missingKey || dirKey.startsWith(prefix)) {
                underMissing = true;
                break;
            }
        }
        if (!underMissing)
            kept.append(dir);
    }
    m_remainingExpanded = std::move(kept);

    for (const QString& readyPath : alreadyReady)
        queueLoadedChildren(readyPath);
}

void FileTreePanel::onPendingDirectoryLoaded(quint64 gen, const QString& loadedPath)
{
    if (gen != m_rebuildGen || !m_pendingModel)
        return;
    const QString loadedKey = normalizePath(loadedPath).toLower();
    if (!m_pendingDirs.remove(loadedKey))
        return;
    queueLoadedChildren(loadedPath);
    if (m_pendingDirs.isEmpty())
        commitRebuild();
}

void FileTreePanel::commitRebuild()
{
    if (!m_pendingModel)
        return;
    QFileSystemModel* nextModel = m_pendingModel;
    m_pendingModel = nullptr;
    nextModel->disconnect(this);

    // 切换前从当前视图抓取最新滚动位置、选中项与当前项（全部按路径保存，不跨模型留存 QModelIndex）
    const int scrollPos = m_tree->verticalScrollBar()->value();
    QString currentPath = m_desiredCurrentPath;
    if (currentPath.isEmpty() && m_tree->currentIndex().isValid()) {
        const QModelIndex src = m_proxy->mapToSource(m_tree->currentIndex());
        if (src.isValid())
            currentPath = normalizePath(m_fsModel->filePath(src));
    }
    QStringList selectedPaths;
    if (QItemSelectionModel* sel = m_tree->selectionModel()) {
        for (const QModelIndex& proxyIdx : sel->selectedRows(0)) {
            const QModelIndex src = m_proxy->mapToSource(proxyIdx);
            if (src.isValid())
                selectedPaths.append(normalizePath(m_fsModel->filePath(src)));
        }
    }

    const QString rootKey = m_rootPath.toLower();
    QStringList expandedToRestore;
    expandedToRestore.reserve(m_expandedDirs.size());
    for (auto it = m_expandedDirs.cbegin(); it != m_expandedDirs.cend(); ++it) {
        if (isReachableExpanded(it.value(), rootKey, m_expandedDirs))
            expandedToRestore.append(it.value());
    }
    std::sort(expandedToRestore.begin(), expandedToRestore.end(), [](const QString& a, const QString& b) {
        const int da = a.count(QLatin1Char('/'));
        const int db = b.count(QLatin1Char('/'));
        return da != db ? da < db : a.compare(b, Qt::CaseInsensitive) < 0;
    });

    m_restoringView = true;
    m_tree->setUpdatesEnabled(false);

    QFileSystemModel* oldModel = m_fsModel;
    m_fsModel = nextModel;
    m_proxy->setSourceModel(m_fsModel);
    const QModelIndex newRoot = m_proxy->mapFromSource(m_fsModel->index(m_rootPath));
    m_tree->setRootIndex(newRoot);
    for (int col = 1; col < 4; ++col)
        m_tree->hideColumn(col);
    m_tree->sortByColumn(0, Qt::AscendingOrder);

    QHash<QString, QString> restoredExpanded;
    QSet<QString> restoredLoaded;
    restoredLoaded.insert(rootKey);
    for (const QString& dirPath : expandedToRestore) {
        const QModelIndex srcIdx = m_fsModel->index(dirPath);
        if (!srcIdx.isValid() || !m_fsModel->isDir(srcIdx))
            continue;
        const QModelIndex proxyIdx = m_proxy->mapFromSource(srcIdx);
        if (!proxyIdx.isValid())
            continue;
        m_tree->setExpanded(proxyIdx, true);
        const QString key = dirPath.toLower();
        restoredExpanded.insert(key, dirPath);
        restoredLoaded.insert(key);
    }
    m_expandedDirs = std::move(restoredExpanded);
    m_loadedDirs = std::move(restoredLoaded);

    if (QItemSelectionModel* sel = m_tree->selectionModel()) {
        bool anySelected = false;
        for (const QString& p : selectedPaths) {
            const QModelIndex src = m_fsModel->index(p);
            const QModelIndex proxy = src.isValid() ? m_proxy->mapFromSource(src) : QModelIndex();
            if (proxy.isValid()) {
                sel->select(proxy, QItemSelectionModel::Select | QItemSelectionModel::Rows);
                anySelected = true;
            }
        }
        if (!currentPath.isEmpty()) {
            const QModelIndex src = m_fsModel->index(currentPath);
            const QModelIndex proxy = src.isValid() ? m_proxy->mapFromSource(src) : QModelIndex();
            if (proxy.isValid()) {
                const auto flags = anySelected ? QItemSelectionModel::NoUpdate
                                               : (QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                sel->setCurrentIndex(proxy, flags);
            }
        }
    }
    m_desiredCurrentPath.clear();

    m_tree->doItemsLayout();
    m_tree->verticalScrollBar()->setValue(std::min(scrollPos, m_tree->verticalScrollBar()->maximum()));
    m_tree->setUpdatesEnabled(true);
    m_restoringView = false;
    m_tree->viewport()->update();

    oldModel->deleteLater();
    const qint64 elapsedMs = m_rebuildMeasureTimer.isValid() ? m_rebuildMeasureTimer.elapsed() : 0;
    emit modelRebuilt(elapsedMs);

    // 若重建期间又收到新的变更批次，则按 500 ms 限频再补最后一次
    if (m_rebuildTrailing && !m_rootPath.isEmpty()) {
        const qint64 sinceLast = m_lastRebuildTimer.isValid() ? m_lastRebuildTimer.elapsed() : kRebuildMinIntervalMs;
        if (sinceLast >= kRebuildMinIntervalMs)
            startRebuild();
        else if (!m_rebuildTimer.isActive())
            m_rebuildTimer.start(std::max(1, kRebuildMinIntervalMs - int(sinceLast)));
    }
}

void FileTreePanel::setGitStatus(const QJsonObject& status)
{
    QHash<QString, FileTreeDelegate::GitBadge> fileBadges;
    QHash<QString, FileTreeDelegate::GitBadge> dirDots;

    if (status.value(QStringLiteral("state")).toString() == QStringLiteral("ready")) {
        const QString repoRoot = QDir::cleanPath(status.value(QStringLiteral("root")).toString());
        if (!repoRoot.isEmpty()) {
            const QString repoPrefix = repoRoot.endsWith('/') ? repoRoot : repoRoot + '/';
            for (const QJsonValue& v : status.value(QStringLiteral("files")).toArray()) {
                const QJsonObject f = v.toObject();
                const QString rel = f.value(QStringLiteral("path")).toString();
                const QString x = f.value(QStringLiteral("x")).toString();
                const QString y = f.value(QStringLiteral("y")).toString();
                if (rel.isEmpty())
                    continue;

                FileTreeDelegate::GitBadge badge;
                if (x == QStringLiteral("U") || y == QStringLiteral("U") ||
                    (x == QStringLiteral("A") && y == QStringLiteral("A")) ||
                    (x == QStringLiteral("D") && y == QStringLiteral("D"))) {
                    badge = {QStringLiteral("!"), QStringLiteral("status-error"), 4};
                } else if (y == QStringLiteral("D") || x == QStringLiteral("D")) {
                    badge = {QStringLiteral("D"), QStringLiteral("status-error"), 3};
                } else if (y == QStringLiteral("M") || x == QStringLiteral("M")) {
                    badge = {QStringLiteral("M"), QStringLiteral("status-modified"), 2};
                } else if (x == QStringLiteral("R") || x == QStringLiteral("C")) {
                    badge = {x, QStringLiteral("status-modified"), 2};
                } else if (x == QStringLiteral("A")) {
                    badge = {QStringLiteral("A"), QStringLiteral("status-added"), 1};
                } else if (x == QStringLiteral("?") || y == QStringLiteral("?")) {
                    badge = {QStringLiteral("U"), QStringLiteral("status-added"), 1};
                } else {
                    continue;
                }

                // Git 状态路径相对仓库根，统一换算为规范绝对路径，打开仓库任意子目录均可准确匹配
                const QString absPath = QDir::cleanPath(repoPrefix + rel);
                fileBadges.insert(absPath.toLower(), badge);

                // 逐级向上汇总到仓库根之下的每一层目录，保留最高优先级状态色作为目录圆点
                QString dir = QFileInfo(absPath).path();
                while (dir.size() > repoRoot.size() && dir.startsWith(repoPrefix, Qt::CaseInsensitive)) {
                    const QString dirKey = dir.toLower();
                    const auto existing = dirDots.constFind(dirKey);
                    if (existing == dirDots.constEnd() || badge.priority > existing->priority)
                        dirDots.insert(dirKey, badge);
                    const QString parent = QFileInfo(dir).path();
                    if (parent == dir)
                        break;
                    dir = parent;
                }
            }
        }
    }

    m_delegate->setGitBadges(std::move(fileBadges), std::move(dirDots));
    m_tree->viewport()->update();
}

QString FileTreePanel::gitBadgeForPath(const QString& absolutePath) const
{
    return m_delegate->badgeForKey(QDir::cleanPath(absolutePath).toLower());
}

bool FileTreePanel::hasDirtyDotForPath(const QString& absolutePath) const
{
    return m_delegate->hasDirDotForKey(QDir::cleanPath(absolutePath).toLower());
}

void FileTreePanel::applyTheme(const Theme& theme)
{
    m_delegate->applyTheme(theme);
    // QFileSystemModel 内部会缓存已获取的图标，重设一次 iconProvider 以触发全部节点重取主题色图标
    m_fsModel->setIconProvider(nullptr);
    m_fsModel->setIconProvider(&m_fileIcons);
    if (m_pendingModel) {
        m_pendingModel->setIconProvider(nullptr);
        m_pendingModel->setIconProvider(&m_fileIcons);
    }
    m_tree->viewport()->update();
}

} // namespace kestrel
