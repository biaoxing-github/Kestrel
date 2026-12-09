#include "panels/GitPanel.h"

#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSet>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "core/Git.h"
#include "theme/FileIcons.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

enum GitItemRole {
    RolePath = Qt::UserRole + 1,
    RoleOriginalPath,
    RoleStatusCode,
};

QString statusColorToken(const QString& code)
{
    if (code == QStringLiteral("A") || code == QStringLiteral("?"))
        return QStringLiteral("status-added");
    if (code == QStringLiteral("M") || code == QStringLiteral("R") || code == QStringLiteral("C"))
        return QStringLiteral("status-modified");
    if (code == QStringLiteral("D") || code == QStringLiteral("U"))
        return QStringLiteral("status-error");
    return QStringLiteral("fg-muted");
}

} // namespace

// Git 文件行自绘委托：4px 圆角选区/悬停底色、文件图标、文件名（重命名显示 旧→新）与右侧等宽状态字母。
class GitListDelegate : public QStyledItemDelegate {
public:
    explicit GitListDelegate(const Theme& theme, QObject* parent)
        : QStyledItemDelegate(parent)
        , m_theme(theme)
    {
        m_badgeFont.setFamily("NSimSun");
        m_badgeFont.setPixelSize(11);
        m_badgeFont.setWeight(QFont::DemiBold);
    }

    void applyTheme(const Theme& theme) { m_theme = theme; }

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

        int x = rowRect.left() + 8;
        const QIcon icon = index.data(Qt::DecorationRole).value<QIcon>();
        if (!icon.isNull()) {
            icon.paint(p, QRect(x, rowRect.top() + (rowRect.height() - 14) / 2, 14, 14));
            x += 20;
        }

        const QString code = index.data(RoleStatusCode).toString();
        const int badgeW = 16;
        const QRect badgeRect(rowRect.right() - 6 - badgeW, rowRect.top(), badgeW, rowRect.height());
        p->setFont(m_badgeFont);
        p->setPen(m_theme.color(statusColorToken(code)));
        p->drawText(badgeRect, Qt::AlignVCenter | Qt::AlignRight, code);

        const int textRight = badgeRect.left() - 6;
        const int availW = std::max(0, textRight - x);
        const QString orig = index.data(RoleOriginalPath).toString();
        const QString path = index.data(RolePath).toString();

        QFont nameFont = option.font;
        nameFont.setPixelSize(12);
        if (selected)
            nameFont.setWeight(QFont::Medium);
        p->setFont(nameFont);
        p->setPen(m_theme.color((selected || hovered) ? "fg-primary" : "fg-secondary"));

        if (!orig.isEmpty()) {
            const QFileInfo origFi(orig);
            const QFileInfo newFi(path);
            const QString origDir = origFi.path() == QStringLiteral(".") ? QString() : origFi.path();
            const QString newDir = newFi.path() == QStringLiteral(".") ? QString() : newFi.path();
            const QFontMetrics nfm(nameFont);
            const QString arrow = QStringLiteral(" → ");
            const int arrowW = nfm.horizontalAdvance(arrow);
            const bool sameDir = origDir == newDir;
            const QString leftText = sameDir ? origFi.fileName() : orig;
            const QString rightText = sameDir ? newFi.fileName() : path;
            // 同目录仅展示“旧文件名 → 新文件名”加淡色目录；空间不足时分别截断两端，确保“→”始终可见
            QString renamed = leftText + arrow + rightText;
            if (nfm.horizontalAdvance(renamed) > availW && availW > arrowW + 8) {
                const int halfW = (availW - arrowW) / 2;
                renamed = nfm.elidedText(leftText, Qt::ElideMiddle, halfW) + arrow +
                          nfm.elidedText(rightText, Qt::ElideMiddle, availW - arrowW - halfW);
            }
            const int renamedW = std::min(availW, nfm.horizontalAdvance(renamed));
            p->drawText(QRect(x, rowRect.top(), availW, rowRect.height()), Qt::AlignVCenter | Qt::AlignLeft, renamed);
            const int dirX = x + renamedW + 6;
            if (sameDir && !newDir.isEmpty() && dirX + 12 < textRight) {
                QFont dirFont = option.font;
                dirFont.setPixelSize(11);
                p->setFont(dirFont);
                p->setPen(m_theme.color("fg-muted"));
                const int dirW = textRight - dirX;
                p->drawText(QRect(dirX, rowRect.top(), dirW, rowRect.height()), Qt::AlignVCenter | Qt::AlignLeft,
                            p->fontMetrics().elidedText(newDir, Qt::ElideMiddle, dirW));
            }
        } else {
            const QFileInfo fi(path);
            const QString name = fi.fileName();
            const QString dir = fi.path() == QStringLiteral(".") ? QString() : fi.path();
            const QFontMetrics nfm(nameFont);
            const int nameW = std::min(availW, nfm.horizontalAdvance(name));
            const QString elidedName = nfm.elidedText(name, Qt::ElideRight, availW);
            p->drawText(QRect(x, rowRect.top(), availW, rowRect.height()), Qt::AlignVCenter | Qt::AlignLeft,
                        elidedName);

            const int dirX = x + nameW + 6;
            if (!dir.isEmpty() && dirX + 12 < textRight) {
                QFont dirFont = option.font;
                dirFont.setPixelSize(11);
                p->setFont(dirFont);
                p->setPen(m_theme.color("fg-muted"));
                const int dirW = textRight - dirX;
                const QString elidedDir = p->fontMetrics().elidedText(dir, Qt::ElideMiddle, dirW);
                p->drawText(QRect(dirX, rowRect.top(), dirW, rowRect.height()), Qt::AlignVCenter | Qt::AlignLeft,
                            elidedDir);
            }
        }
        p->restore();
    }

private:
    Theme m_theme;
    QFont m_badgeFont;
};

GitPanel::GitPanel(const Theme& theme, FileIcons& fileIcons, Git& git, QWidget* parent)
    : QWidget(parent)
    , m_fileIcons(fileIcons)
    , m_git(git)
{
    setObjectName("GitPanel");
    setAttribute(Qt::WA_StyledBackground);

    m_stack = new QStackedWidget(this);

    // 页 0：非 Git 仓库空状态
    auto* emptyPage = new QWidget(m_stack);
    emptyPage->setObjectName("EmptyState");
    auto* emptyLayout = new QVBoxLayout(emptyPage);
    emptyLayout->setContentsMargins(16, 36, 16, 16);
    emptyLayout->setAlignment(Qt::AlignTop | Qt::AlignHCenter);
    m_emptyLabel = new QLabel(QStringLiteral("当前文件夹不在 Git 仓库中"), emptyPage);
    m_emptyLabel->setObjectName("EmptyHint");
    m_emptyLabel->setWordWrap(true);
    m_emptyLabel->setAlignment(Qt::AlignCenter);
    emptyLayout->addWidget(m_emptyLabel);
    emptyLayout->addStretch();

    // 页 1：Git 仓库视图
    auto* repoPage = new QWidget(m_stack);
    auto* repoLayout = new QVBoxLayout(repoPage);
    repoLayout->setContentsMargins(0, 0, 0, 0);
    repoLayout->setSpacing(0);

    // 顶部提交区（标题 + 刷新按钮 + 提交输入框 + 提交按钮 + 忙态/错误区）
    auto* commitBox = new QWidget(repoPage);
    commitBox->setObjectName("GitCommitBox");
    commitBox->setAttribute(Qt::WA_StyledBackground);
    auto* commitLayout = new QVBoxLayout(commitBox);
    commitLayout->setContentsMargins(10, 8, 10, 10);
    commitLayout->setSpacing(6);

    auto* titleRow = new QHBoxLayout;
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(4);
    auto* heading = new QLabel(QStringLiteral("源代码管理"), commitBox);
    heading->setObjectName("SectionHeadingCompact");
    m_refreshBtn = new QToolButton(commitBox);
    m_refreshBtn->setObjectName("GitActionButton");
    m_refreshBtn->setAutoRaise(true);
    m_refreshBtn->setFocusPolicy(Qt::NoFocus);
    m_refreshBtn->setCursor(Qt::PointingHandCursor);
    m_refreshBtn->setFixedSize(22, 22);
    m_refreshBtn->setIconSize({12, 12});
    m_refreshBtn->setToolTip(QStringLiteral("刷新 Git 状态"));
    connect(m_refreshBtn, &QToolButton::clicked, this, [this] {
        clearError();
        emit refreshRequested();
    });
    titleRow->addWidget(heading);
    titleRow->addStretch();
    titleRow->addWidget(m_refreshBtn);
    commitLayout->addLayout(titleRow);

    m_commitInput = new QPlainTextEdit(commitBox);
    m_commitInput->setObjectName("GitCommitInput");
    m_commitInput->setPlaceholderText(QStringLiteral("提交信息（Ctrl+Enter 提交）"));
    m_commitInput->setFixedHeight(64);
    m_commitInput->setTabChangesFocus(true);
    m_commitInput->installEventFilter(this);
    connect(m_commitInput, &QPlainTextEdit::textChanged, this, &GitPanel::updateActionStates);
    commitLayout->addWidget(m_commitInput);

    m_commitBtn = new QPushButton(QStringLiteral("提交"), commitBox);
    m_commitBtn->setObjectName("GitCommitButton");
    m_commitBtn->setCursor(Qt::PointingHandCursor);
    m_commitBtn->setFocusPolicy(Qt::NoFocus);
    m_commitBtn->setFixedHeight(28);
    connect(m_commitBtn, &QPushButton::clicked, this, &GitPanel::commitRequested);
    commitLayout->addWidget(m_commitBtn);

    m_busyLabel = new QLabel(QStringLiteral("正在执行 Git 操作…"), commitBox);
    m_busyLabel->setObjectName("GitBusyLabel");
    m_busyLabel->hide();
    commitLayout->addWidget(m_busyLabel);

    m_errorLabel = new QLabel(commitBox);
    m_errorLabel->setObjectName("GitErrorLabel");
    m_errorLabel->setWordWrap(true);
    m_errorLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_errorLabel->hide();
    commitLayout->addWidget(m_errorLabel);

    repoLayout->addWidget(commitBox);

    auto makeSectionHeader = [&](const QString& title, QLabel*& countOut, QToolButton*& btnOut, const QString& btnTip) {
        auto* hdr = new QWidget(repoPage);
        auto* hl = new QHBoxLayout(hdr);
        hl->setContentsMargins(12, 8, 10, 2);
        hl->setSpacing(6);
        auto* lbl = new QLabel(title, hdr);
        lbl->setObjectName("SectionHeadingCompact");
        countOut = new QLabel(QStringLiteral("0"), hdr);
        countOut->setObjectName("GitSectionCount");
        btnOut = new QToolButton(hdr);
        btnOut->setObjectName("GitActionButton");
        btnOut->setAutoRaise(true);
        btnOut->setFocusPolicy(Qt::NoFocus);
        btnOut->setCursor(Qt::PointingHandCursor);
        btnOut->setFixedSize(22, 22);
        btnOut->setIconSize({12, 12});
        btnOut->setToolTip(btnTip);
        hl->addWidget(lbl);
        hl->addWidget(countOut);
        hl->addStretch();
        hl->addWidget(btnOut);
        return hdr;
    };

    auto configureList = [&](QListWidget* list, GitListDelegate* delegate, const char* name) {
        list->setObjectName(name);
        list->setItemDelegate(delegate);
        list->setSelectionMode(QAbstractItemView::ExtendedSelection);
        list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        list->setMouseTracking(true);
        list->setUniformItemSizes(true);
        connect(list, &QListWidget::itemSelectionChanged, this, &GitPanel::updateActionStates);
        connect(list, &QListWidget::itemDoubleClicked, this,
                [this, list](QListWidgetItem* item) { activateItem(list, list->row(item)); });
    };

    // 暂存区列表
    repoLayout->addWidget(
        makeSectionHeader(QStringLiteral("已暂存"), m_stagedCount, m_unstageBtn, QStringLiteral("取消暂存选中文件")));
    connect(m_unstageBtn, &QToolButton::clicked, this, &GitPanel::unstageRequested);
    m_stagedList = new QListWidget(repoPage);
    m_stagedDelegate = new GitListDelegate(theme, this);
    configureList(m_stagedList, m_stagedDelegate, "GitStagedList");
    repoLayout->addWidget(m_stagedList, 1);

    // 工作区列表
    repoLayout->addWidget(
        makeSectionHeader(QStringLiteral("工作区更改"), m_changesCount, m_stageBtn, QStringLiteral("暂存选中文件")));
    connect(m_stageBtn, &QToolButton::clicked, this, &GitPanel::stageRequested);
    m_changesList = new QListWidget(repoPage);
    m_changesDelegate = new GitListDelegate(theme, this);
    configureList(m_changesList, m_changesDelegate, "GitChangesList");
    repoLayout->addWidget(m_changesList, 1);

    m_stack->addWidget(emptyPage);
    m_stack->addWidget(repoPage);

    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->addWidget(m_stack);

    // 仅连接 AppContext::git 门面信号，不直接接触 CoreBridge 原始事件
    connect(&m_git, &Git::statusChanged, this, &GitPanel::onStatusChanged);
    connect(&m_git, &Git::statusPreview, this, &GitPanel::onStatusChanged);
    connect(&m_git, &Git::operationFinished, this, &GitPanel::onOperationFinished);
    connect(&m_git, &Git::busyChanged, this, &GitPanel::onBusyChanged);
    connect(&m_git, &Git::message, this, &GitPanel::onGitMessage);

    applyTheme(theme);
    onBusyChanged(m_git.busy());
    onStatusChanged(0, m_git.status());
}

QStringList GitPanel::selectedWorkingPaths() const
{
    QStringList paths;
    for (const QListWidgetItem* item : m_changesList->selectedItems())
        paths.append(item->data(RolePath).toString());
    return paths;
}

QStringList GitPanel::selectedStagedPaths() const
{
    QStringList paths;
    for (const QListWidgetItem* item : m_stagedList->selectedItems())
        paths.append(item->data(RolePath).toString());
    return paths;
}

QString GitPanel::commitMessage() const
{
    return m_commitInput->toPlainText();
}

void GitPanel::clearCommitMessage()
{
    m_commitInput->clear();
    clearError();
    updateActionStates();
}

void GitPanel::focusCommitInput()
{
    if (m_stack->currentIndex() == 1)
        m_commitInput->setFocus();
}

void GitPanel::applyTheme(const Theme& theme)
{
    const QColor fg = theme.color("icon-secondary");
    const QColor hover = theme.color("fg-primary");
    m_refreshBtn->setIcon(icons::make("refresh-cw", fg, hover, 12));
    m_stageBtn->setIcon(icons::make("plus", fg, hover, 12));
    m_unstageBtn->setIcon(icons::make("minus", fg, hover, 12));
    m_stagedDelegate->applyTheme(theme);
    m_changesDelegate->applyTheme(theme);
    for (QListWidget* list : {m_stagedList, m_changesList}) {
        for (int i = 0; i < list->count(); ++i) {
            auto* item = list->item(i);
            item->setIcon(m_fileIcons.iconForPath(item->data(RolePath).toString()));
        }
        list->viewport()->update();
    }
}

bool GitPanel::eventFilter(QObject* watched, QEvent* event)
{
    // 仅提交框局部支持 Ctrl+Enter 提交，不影响窗口其他区域按键
    if (watched == m_commitInput && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if ((ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) &&
            ke->modifiers().testFlag(Qt::ControlModifier)) {
            if (m_stack->currentIndex() == 1)
                emit commitRequested();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void GitPanel::onStatusChanged(quint64, const QJsonObject& status)
{
    const QString state = status.value(QStringLiteral("state")).toString();
    if (state == QStringLiteral("ready")) {
        m_repoRoot = QDir::cleanPath(status.value(QStringLiteral("root")).toString());
        QList<QJsonObject> stagedEntries;
        QList<QJsonObject> workingEntries;
        for (const QJsonValue& v : status.value(QStringLiteral("files")).toArray()) {
            const QJsonObject f = v.toObject();
            const QString x = f.value(QStringLiteral("x")).toString();
            const QString y = f.value(QStringLiteral("y")).toString();
            if (!x.isEmpty() && x != QStringLiteral(".") && x != QStringLiteral("?"))
                stagedEntries.append(f);
            if (!y.isEmpty() && y != QStringLiteral("."))
                workingEntries.append(f);
        }
        populateList(m_stagedList, stagedEntries, true);
        populateList(m_changesList, workingEntries, false);
        m_stagedCount->setText(QString::number(m_stagedList->count()));
        m_changesCount->setText(QString::number(m_changesList->count()));
        m_stack->setCurrentIndex(1);
        updateActionStates();
        return;
    }

    if (state == QStringLiteral("error")) {
        const QString msg = status.value(QStringLiteral("message")).toString();
        if (m_repoRoot.isEmpty()) {
            m_emptyLabel->setText(msg.isEmpty() ? QStringLiteral("Git 状态读取失败") : msg);
            m_stack->setCurrentIndex(0);
        } else {
            showError(msg);
        }
        updateActionStates();
        return;
    }

    // notRepository 或探测初始空状态
    m_repoRoot.clear();
    m_stagedList->clear();
    m_changesList->clear();
    m_stagedCount->setText(QStringLiteral("0"));
    m_changesCount->setText(QStringLiteral("0"));
    clearError();
    m_emptyLabel->setText(QStringLiteral("当前文件夹不在 Git 仓库中"));
    m_stack->setCurrentIndex(0);
    updateActionStates();
}

void GitPanel::onOperationFinished(quint64, const QJsonObject& result)
{
    const QString opRoot = QDir::cleanPath(result.value(QStringLiteral("root")).toString());
    if (!opRoot.isEmpty() && !m_repoRoot.isEmpty() && opRoot.compare(m_repoRoot, Qt::CaseInsensitive) != 0)
        return;
    if (result.value(QStringLiteral("ok")).toBool()) {
        clearError();
        if (result.value(QStringLiteral("op")).toString() == QStringLiteral("commit"))
            m_commitInput->clear();
    } else {
        // 失败原样显示错误并保留提交框文字
        showError(result.value(QStringLiteral("message")).toString());
    }
    updateActionStates();
}

void GitPanel::onBusyChanged(bool busy)
{
    m_busy = busy;
    m_busyLabel->setVisible(busy);
    updateActionStates();
}

void GitPanel::onGitMessage(const QString& text)
{
    if (!text.isEmpty() && m_stack->currentIndex() == 1)
        showError(text);
}

void GitPanel::updateActionStates()
{
    const int stagedCount = m_stagedList->count();
    const bool hasText = !m_commitInput->toPlainText().trimmed().isEmpty();
    const bool inRepo = m_stack->currentIndex() == 1;
    m_commitBtn->setEnabled(inRepo && stagedCount > 0 && hasText && !m_busy);
    m_commitBtn->setText(m_busy            ? QStringLiteral("正在处理…")
                         : stagedCount > 0 ? QStringLiteral("提交 (%1)").arg(stagedCount)
                                           : QStringLiteral("提交"));
    m_stageBtn->setEnabled(inRepo && !m_busy && !m_changesList->selectedItems().isEmpty());
    m_unstageBtn->setEnabled(inRepo && !m_busy && !m_stagedList->selectedItems().isEmpty());
}

void GitPanel::showError(const QString& text)
{
    if (text.isEmpty())
        return;
    m_errorLabel->setText(text);
    m_errorLabel->setToolTip(text);
    m_errorLabel->show();
}

void GitPanel::clearError()
{
    m_errorLabel->clear();
    m_errorLabel->hide();
}

void GitPanel::populateList(QListWidget* list, const QList<QJsonObject>& entries, bool staged)
{
    // 列表条目与状态完全未变时跳过重建，保留滚动条位置、选中项与键盘焦点项
    if (list->count() == entries.size()) {
        bool unchanged = true;
        for (int i = 0; i < entries.size(); ++i) {
            const QJsonObject& f = entries[i];
            const QListWidgetItem* item = list->item(i);
            const QString path = f.value(QStringLiteral("path")).toString();
            const QString orig = f.value(QStringLiteral("originalPath")).toString();
            const QString x = f.value(QStringLiteral("x")).toString();
            const QString y = f.value(QStringLiteral("y")).toString();
            const QString code = staged ? x : y;
            const QString label = orig.isEmpty() ? path : QStringLiteral("%1 → %2").arg(orig, path);
            const QString tip = QStringLiteral("%1  [%2/%3]").arg(label, x, y);
            if (item->data(RolePath).toString() != path || item->data(RoleOriginalPath).toString() != orig ||
                item->data(RoleStatusCode).toString() != code || item->toolTip() != tip) {
                unchanged = false;
                break;
            }
        }
        if (unchanged)
            return;
    }

    const int scrollPos = list->verticalScrollBar()->value();
    const QString currentPath = list->currentItem() ? list->currentItem()->data(RolePath).toString() : QString();
    QSet<QString> selected;
    for (const QListWidgetItem* item : list->selectedItems())
        selected.insert(item->data(RolePath).toString());

    list->clear();
    QListWidgetItem* restoredCurrent = nullptr;
    for (const QJsonObject& f : entries) {
        const QString path = f.value(QStringLiteral("path")).toString();
        const QString orig = f.value(QStringLiteral("originalPath")).toString();
        const QString x = f.value(QStringLiteral("x")).toString();
        const QString y = f.value(QStringLiteral("y")).toString();
        const QString code = staged ? x : y;
        const QString label = orig.isEmpty() ? path : QStringLiteral("%1 → %2").arg(orig, path);

        auto* item = new QListWidgetItem(m_fileIcons.iconForPath(path), label, list);
        item->setData(RolePath, path);
        item->setData(RoleOriginalPath, orig);
        item->setData(RoleStatusCode, code);
        item->setToolTip(QStringLiteral("%1  [%2/%3]").arg(label, x, y));
        if (selected.contains(path))
            item->setSelected(true);
        if (!currentPath.isEmpty() && path == currentPath)
            restoredCurrent = item;
    }
    if (restoredCurrent)
        list->setCurrentItem(restoredCurrent, QItemSelectionModel::NoUpdate);
    // 重建后先同步布局再恢复滚动位置，避免延迟布局将 maximum 滞留在 0
    list->doItemsLayout();
    list->verticalScrollBar()->setValue(std::min(scrollPos, list->verticalScrollBar()->maximum()));
}

void GitPanel::activateItem(QListWidget* list, int row)
{
    if (m_repoRoot.isEmpty() || row < 0 || row >= list->count())
        return;
    const QString rel = list->item(row)->data(RolePath).toString();
    const QString full = QDir::cleanPath(m_repoRoot + QLatin1Char('/') + rel);
    if (QFileInfo::exists(full))
        emit fileActivated(full);
}

} // namespace kestrel
