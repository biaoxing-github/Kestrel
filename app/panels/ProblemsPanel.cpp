#include "panels/ProblemsPanel.h"

#include <QDir>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QHeaderView>
#include <QLabel>
#include <QPainter>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

#include "theme/FileIcons.h"

namespace kestrel {

namespace {

constexpr int kFileRowHeight = 26;
constexpr int kDiagRowHeight = 26;

enum ProblemsRoles {
    IsFileGroupRole = Qt::UserRole + 1,
    FilePathRole,
    DirPathRole,
    FileErrorCountRole,
    FileWarnCountRole,
    SeverityRole,
    MessageRole,
    SourceCodeRole,
    LocationTextRole,
    RangeRole,
};

QString normalizeDiagPath(const QString& path)
{
    return QDir::cleanPath(path);
}

QString formatSourceCode(const QJsonObject& diag)
{
    const QString source = diag.value(QStringLiteral("source")).toString().trimmed();
    const QJsonValue codeVal = diag.value(QStringLiteral("code"));
    QString code;
    if (codeVal.isString())
        code = codeVal.toString().trimmed();
    else if (codeVal.isDouble())
        code = QString::number(codeVal.toInteger());
    if (!source.isEmpty() && !code.isEmpty())
        return QStringLiteral("%1(%2)").arg(source, code);
    return !source.isEmpty() ? source : code;
}

} // namespace

class ProblemsDelegate : public QStyledItemDelegate {
public:
    explicit ProblemsDelegate(const Theme& theme, QObject* parent = nullptr)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
    {
    }

    void setTheme(const Theme& theme) { m_theme = theme; }

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex& index) const override
    {
        return {200, index.data(IsFileGroupRole).toBool() ? kFileRowHeight : kDiagRowHeight};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, true);

        const QRect r = opt.rect;
        const bool selected = opt.state & QStyle::State_Selected;
        const bool hovered = opt.state & QStyle::State_MouseOver;
        if (selected) {
            p->fillRect(r, m_theme.color("bg-selection"));
        } else if (hovered) {
            p->fillRect(r, m_theme.color("ghost-hover"));
        }

        if (index.data(IsFileGroupRole).toBool()) {
            paintFileRow(p, r, index, selected);
        } else {
            paintDiagRow(p, r, index, selected);
        }

        p->restore();
    }

private:
    void paintFileRow(QPainter* p, const QRect& r, const QModelIndex& index, bool selected) const
    {
        int x = r.left() + 4;
        const QIcon icon = index.data(Qt::DecorationRole).value<QIcon>();
        if (!icon.isNull()) {
            icon.paint(p, QRect(x, r.top() + (r.height() - 14) / 2, 14, 14));
            x += 20;
        }

        const int errors = index.data(FileErrorCountRole).toInt();
        const int warnings = index.data(FileWarnCountRole).toInt();

        QFont badgeFont(QStringLiteral("NSimSun"));
        badgeFont.setPixelSize(10.5);
        const QFontMetrics badgeFm(badgeFont);

        int right = r.right() - 10;
        auto drawCountPill = [&](int count, const QColor& fg, const QColor& bg) {
            if (count <= 0)
                return;
            const QString text = QString::number(count);
            const int w = std::max(18, badgeFm.horizontalAdvance(text) + 10);
            const QRect pill(right - w, r.top() + (r.height() - 16) / 2, w, 16);
            p->setPen(Qt::NoPen);
            p->setBrush(bg);
            p->drawRoundedRect(pill, 4, 4);
            p->setFont(badgeFont);
            p->setPen(fg);
            p->drawText(pill, Qt::AlignCenter, text);
            right -= w + 4;
        };
        drawCountPill(warnings, m_theme.color("status-modified"), m_theme.color("status-modified-bg"));
        drawCountPill(errors, m_theme.color("status-error"), m_theme.color("status-error-bg"));

        QFont nameFont = p->font();
        nameFont.setPixelSize(12);
        nameFont.setWeight(QFont::Medium);
        const QFontMetrics nameFm(nameFont);

        const QString fileName = index.data(Qt::DisplayRole).toString();
        const QString dirPath = index.data(DirPathRole).toString();
        const int avail = std::max(24, right - x - 6);
        const QString elidedName = nameFm.elidedText(fileName, Qt::ElideRight, avail);
        p->setFont(nameFont);
        p->setPen(m_theme.color(selected ? "fg-primary" : "fg-primary"));
        p->drawText(QRect(x, r.top(), avail, r.height()), Qt::AlignVCenter | Qt::AlignLeft, elidedName);
        x += nameFm.horizontalAdvance(elidedName) + 8;

        if (!dirPath.isEmpty() && right - x > 24) {
            QFont dirFont = p->font();
            dirFont.setPixelSize(11);
            dirFont.setWeight(QFont::Normal);
            const QFontMetrics dirFm(dirFont);
            const QString elidedDir = dirFm.elidedText(dirPath, Qt::ElideMiddle, right - x - 4);
            p->setFont(dirFont);
            p->setPen(m_theme.color("fg-muted"));
            p->drawText(QRect(x, r.top(), right - x - 4, r.height()), Qt::AlignVCenter | Qt::AlignLeft, elidedDir);
        }
    }

    void paintDiagRow(QPainter* p, const QRect& r, const QModelIndex& index, bool selected) const
    {
        const int severity = index.data(SeverityRole).toInt();
        const QString msg = index.data(MessageRole).toString();
        const QString sourceCode = index.data(SourceCodeRole).toString();
        const QString locText = index.data(LocationTextRole).toString();

        // 严重级别色点：1=错误(status-error)、2=警告(status-modified)、3/4=信息/提示(status-info)
        const QColor dotColor = severity == 1   ? m_theme.color("status-error")
                                : severity == 2 ? m_theme.color("status-modified")
                                                : m_theme.color("status-info");
        int x = r.left() + 6;
        p->setPen(Qt::NoPen);
        p->setBrush(dotColor);
        p->drawEllipse(QPointF(x + 3.5, r.center().y() + 0.5), 3.5, 3.5);
        x += 14;

        QFont monoFont(QStringLiteral("NSimSun"));
        monoFont.setPixelSize(11);
        const QFontMetrics monoFm(monoFont);

        int right = r.right() - 10;
        if (!locText.isEmpty()) {
            const int locW = monoFm.horizontalAdvance(locText);
            p->setFont(monoFont);
            p->setPen(m_theme.color("fg-muted"));
            p->drawText(QRect(right - locW, r.top(), locW, r.height()), Qt::AlignVCenter | Qt::AlignRight, locText);
            right -= locW + 10;
        }

        if (!sourceCode.isEmpty() && right - x > 140) {
            const int srcW = std::min(monoFm.horizontalAdvance(sourceCode), 160);
            const QString elidedSrc = monoFm.elidedText(sourceCode, Qt::ElideRight, srcW);
            p->setFont(monoFont);
            p->setPen(m_theme.color("fg-muted"));
            p->drawText(QRect(right - srcW, r.top(), srcW, r.height()), Qt::AlignVCenter | Qt::AlignRight, elidedSrc);
            right -= srcW + 10;
        }

        QFont msgFont = p->font();
        msgFont.setPixelSize(12);
        msgFont.setWeight(QFont::Normal);
        const QFontMetrics msgFm(msgFont);
        const int availMsg = std::max(30, right - x);
        const QString elidedMsg = msgFm.elidedText(msg, Qt::ElideRight, availMsg);
        p->setFont(msgFont);
        p->setPen(m_theme.color(selected ? "fg-primary" : "fg-secondary"));
        p->drawText(QRect(x, r.top(), availMsg, r.height()), Qt::AlignVCenter | Qt::AlignLeft, elidedMsg);
    }

    Theme m_theme;
};

ProblemsPanel::ProblemsPanel(const Theme& theme, const FileIcons& fileIcons, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_fileIcons(fileIcons)
{
    setObjectName("ProblemsPanel");
    setAttribute(Qt::WA_StyledBackground);

    m_stack = new QStackedWidget(this);

    m_emptyLabel = new QLabel(QStringLiteral("没有诊断问题"), m_stack);
    m_emptyLabel->setObjectName("ProblemsEmpty");
    m_emptyLabel->setAlignment(Qt::AlignCenter);

    m_model = new QStandardItemModel(this);
    m_delegate = new ProblemsDelegate(theme, this);

    m_tree = new QTreeView(m_stack);
    m_tree->setObjectName("ProblemsTree");
    m_tree->setModel(m_model);
    m_tree->setItemDelegate(m_delegate);
    m_tree->setHeaderHidden(true);
    m_tree->setFrameShape(QFrame::NoFrame);
    m_tree->setRootIsDecorated(true);
    m_tree->setIndentation(16);
    m_tree->setUniformRowHeights(true);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->setExpandsOnDoubleClick(false);
    m_tree->setMouseTracking(true);
    m_tree->header()->setStretchLastSection(true);

    m_stack->addWidget(m_emptyLabel);
    m_stack->addWidget(m_tree);
    m_stack->setCurrentWidget(m_emptyLabel);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_stack);

    connect(m_tree, &QTreeView::clicked, this, &ProblemsPanel::activateIndex);
    connect(m_tree, &QTreeView::activated, this, &ProblemsPanel::activateIndex);
}

void ProblemsPanel::setWorkspaceRoot(const QString& root)
{
    m_workspaceRoot = root.isEmpty() ? QString() : QDir::cleanPath(root);
    rebuildModel();
}

void ProblemsPanel::setDiagnostics(const QString& path, const QJsonArray& diagnostics)
{
    const QString key = normalizeDiagPath(path);
    if (diagnostics.isEmpty())
        m_byPath.remove(key);
    else
        m_byPath.insert(key, diagnostics);
    rebuildModel();
}

void ProblemsPanel::clearAll()
{
    if (m_byPath.isEmpty())
        return;
    m_byPath.clear();
    rebuildModel();
}

void ProblemsPanel::applyTheme(const Theme& theme)
{
    m_theme = theme;
    m_delegate->setTheme(theme);
    rebuildModel();
    m_tree->viewport()->update();
}

void ProblemsPanel::rebuildModel()
{
    const int scrollY = m_tree->verticalScrollBar()->value();
    m_model->clear();
    m_errorCount = 0;
    m_warningCount = 0;
    m_totalCount = 0;

    for (auto it = m_byPath.cbegin(); it != m_byPath.cend(); ++it) {
        const QString& fullPath = it.key();
        const QJsonArray& items = it.value();
        if (items.isEmpty())
            continue;

        int fileErrors = 0;
        int fileWarnings = 0;

        QFileInfo fi(fullPath);
        QString dirText = fi.path();
        if (!m_workspaceRoot.isEmpty()) {
            const QString rel = QDir(m_workspaceRoot).relativeFilePath(fullPath);
            if (!rel.startsWith(QStringLiteral(".."))) {
                const QString relDir = QFileInfo(rel).path();
                dirText = (relDir == QStringLiteral(".")) ? QString() : relDir;
            }
        }

        auto* fileItem = new QStandardItem(fi.fileName());
        fileItem->setIcon(m_fileIcons.iconForPath(fullPath));
        fileItem->setData(true, IsFileGroupRole);
        fileItem->setData(fullPath, FilePathRole);
        fileItem->setData(dirText, DirPathRole);
        fileItem->setToolTip(fullPath);

        for (const QJsonValue& val : items) {
            const QJsonObject diag = val.toObject();
            const int severity = diag.value(QStringLiteral("severity")).toInt(1);
            if (severity == 1)
                ++fileErrors;
            else if (severity == 2)
                ++fileWarnings;
            ++m_totalCount;

            const QJsonObject range = diag.value(QStringLiteral("range")).toObject();
            const QJsonObject start = range.value(QStringLiteral("start")).toObject();
            const int line = start.value(QStringLiteral("line")).toInt(0) + 1;
            const int col = start.value(QStringLiteral("character")).toInt(0) + 1;
            const QString msg = diag.value(QStringLiteral("message")).toString().section(QLatin1Char('\n'), 0, 0);
            const QString srcCode = formatSourceCode(diag);

            auto* diagItem = new QStandardItem(msg);
            diagItem->setData(false, IsFileGroupRole);
            diagItem->setData(fullPath, FilePathRole);
            diagItem->setData(severity, SeverityRole);
            diagItem->setData(msg, MessageRole);
            diagItem->setData(srcCode, SourceCodeRole);
            diagItem->setData(QStringLiteral("%1:%2").arg(line).arg(col), LocationTextRole);
            diagItem->setData(range, RangeRole);
            diagItem->setToolTip(diag.value(QStringLiteral("message")).toString());
            fileItem->appendRow(diagItem);
        }

        fileItem->setData(fileErrors, FileErrorCountRole);
        fileItem->setData(fileWarnings, FileWarnCountRole);
        m_errorCount += fileErrors;
        m_warningCount += fileWarnings;
        m_model->appendRow(fileItem);
    }

    m_stack->setCurrentWidget(m_totalCount > 0 ? static_cast<QWidget*>(m_tree) : static_cast<QWidget*>(m_emptyLabel));
    if (m_totalCount > 0) {
        m_tree->expandAll();
        m_tree->verticalScrollBar()->setValue(scrollY);
    }
    emit countsChanged(m_errorCount, m_warningCount);
}

void ProblemsPanel::activateIndex(const QModelIndex& index)
{
    if (!index.isValid())
        return;
    if (index.data(IsFileGroupRole).toBool()) {
        m_tree->setExpanded(index, !m_tree->isExpanded(index));
        return;
    }
    const QString path = index.data(FilePathRole).toString();
    const QJsonObject range = index.data(RangeRole).toJsonObject();
    if (!path.isEmpty())
        emit diagnosticActivated(path, range);
}

} // namespace kestrel
