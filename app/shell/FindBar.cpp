#include "shell/FindBar.h"

#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "shell/PopoverShadow.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

// 紧贴查找栏卡片后方的同级软阴影层；设为鼠标事件透传，保证点击阴影边距直接落到下方编辑区。
class FindShadowOverlay : public QWidget {
public:
    explicit FindShadowOverlay(bool dark, QWidget* parent)
        : QWidget(parent)
        , m_dark(dark)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

    void setDark(bool dark)
    {
        if (m_dark == dark)
            return;
        m_dark = dark;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        const QRect card(kShadowLeft, kShadowTop, width() - kShadowLeft - kShadowRight,
                         height() - kShadowTop - kShadowBottom);
        drawPopoverShadow(p, card, 8, m_dark);
    }

private:
    bool m_dark = true;
};

QToolButton* makeIconBtn(QWidget* parent, const char* objectName, const QString& tip, bool checkable = false)
{
    auto* b = new QToolButton(parent);
    b->setObjectName(objectName);
    b->setCheckable(checkable);
    b->setAutoRaise(true);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    b->setFixedSize(22, 22);
    b->setIconSize({13, 13});
    b->setToolTip(tip);
    return b;
}

} // namespace

FindBar::FindBar(const Theme& theme, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_shadow(new FindShadowOverlay(theme.dark, parent))
{
    setObjectName("FindBar");
    setAttribute(Qt::WA_StyledBackground);
    hide();

    // 第一行：展开替换按钮 + 查找框 + 三个开关 + 计数 + 上/下/关闭
    auto* row1 = new QHBoxLayout;
    row1->setSpacing(4);

    m_expandBtn = makeIconBtn(this, "FindIconButton", QStringLiteral("展开 / 收起替换（Ctrl+H）"));
    m_findInput = new QLineEdit(this);
    m_findInput->setObjectName("FindInput");
    m_findInput->setPlaceholderText(QStringLiteral("查找…"));
    m_findInput->setFixedSize(200, 24);
    m_findInput->installEventFilter(this);

    m_caseBtn = makeIconBtn(this, "ToggleIconButton", QStringLiteral("区分大小写"), true);
    m_wordBtn = makeIconBtn(this, "ToggleIconButton", QStringLiteral("全词匹配"), true);
    m_regexBtn = makeIconBtn(this, "ToggleIconButton", QStringLiteral("正则表达式"), true);

    m_countLabel = new QLabel(this);
    m_countLabel->setObjectName("FindCount");
    m_countLabel->setAlignment(Qt::AlignCenter);
    m_countLabel->setMinimumWidth(78);

    m_prevBtn = makeIconBtn(this, "FindIconButton", QStringLiteral("上一个（Shift+Enter）"));
    m_nextBtn = makeIconBtn(this, "FindIconButton", QStringLiteral("下一个（Enter）"));
    m_closeBtn = makeIconBtn(this, "FindIconButton", QStringLiteral("关闭（Esc）"));

    row1->addWidget(m_expandBtn);
    row1->addWidget(m_findInput);
    row1->addWidget(m_caseBtn);
    row1->addWidget(m_wordBtn);
    row1->addWidget(m_regexBtn);
    row1->addWidget(m_countLabel);
    row1->addWidget(m_prevBtn);
    row1->addWidget(m_nextBtn);
    row1->addWidget(m_closeBtn);

    // 第二行：替换框 + 替换 / 全部替换
    m_replaceRow = new QWidget(this);
    auto* row2 = new QHBoxLayout(m_replaceRow);
    row2->setContentsMargins(26, 0, 0, 0);
    row2->setSpacing(4);

    m_replaceInput = new QLineEdit(m_replaceRow);
    m_replaceInput->setObjectName("FindInput");
    m_replaceInput->setPlaceholderText(QStringLiteral("替换为…"));
    m_replaceInput->setFixedSize(200, 24);
    m_replaceInput->installEventFilter(this);

    m_replaceBtn = makeIconBtn(m_replaceRow, "FindIconButton", QStringLiteral("替换当前"));
    m_replaceAllBtn = makeIconBtn(m_replaceRow, "FindIconButton", QStringLiteral("全部替换"));

    row2->addWidget(m_replaceInput);
    row2->addWidget(m_replaceBtn);
    row2->addWidget(m_replaceAllBtn);
    row2->addStretch();
    m_replaceRow->hide();

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(4);
    layout->addLayout(row1);
    layout->addWidget(m_replaceRow);

    connect(m_expandBtn, &QToolButton::clicked, this, [this] { setReplaceVisible(m_replaceRow->isHidden()); });
    connect(m_findInput, &QLineEdit::textChanged, this, &FindBar::emitQuery);
    connect(m_caseBtn, &QToolButton::toggled, this, &FindBar::emitQuery);
    connect(m_wordBtn, &QToolButton::toggled, this, &FindBar::emitQuery);
    connect(m_regexBtn, &QToolButton::toggled, this, &FindBar::emitQuery);
    connect(m_prevBtn, &QToolButton::clicked, this, [this] { emit findNextRequested(true); });
    connect(m_nextBtn, &QToolButton::clicked, this, [this] { emit findNextRequested(false); });
    connect(m_replaceBtn, &QToolButton::clicked, this, [this] { emit replaceRequested(m_replaceInput->text()); });
    connect(m_replaceAllBtn, &QToolButton::clicked, this, [this] { emit replaceAllRequested(m_replaceInput->text()); });
    connect(m_closeBtn, &QToolButton::clicked, this, &FindBar::closeBar);

    parent->installEventFilter(this);
    applyTheme(theme);
}

void FindBar::openFind()
{
    setReplaceVisible(false);
    reposition();
    m_shadow->show();
    m_shadow->raise();
    show();
    raise();
    m_findInput->setFocus();
    m_findInput->selectAll();
    emitQuery();
}

void FindBar::openReplace()
{
    setReplaceVisible(true);
    reposition();
    m_shadow->show();
    m_shadow->raise();
    show();
    raise();
    m_findInput->setFocus();
    m_findInput->selectAll();
    emitQuery();
}

void FindBar::closeBar()
{
    if (!isVisible())
        return;
    m_shadow->hide();
    hide();
    emit closed();
}

void FindBar::setMatchStatus(int current, int total)
{
    if (m_findInput->text().isEmpty()) {
        m_countLabel->clear();
        return;
    }
    if (total <= 0) {
        m_countLabel->setText(QStringLiteral("无结果"));
        return;
    }
    if (current <= 0) {
        m_countLabel->setText(QStringLiteral("共 %1 个").arg(total));
        return;
    }
    m_countLabel->setText(QStringLiteral("第 %1 / 共 %2 个").arg(current).arg(total));
}

void FindBar::reposition()
{
    adjustSize();
    const int x = std::max(8, parentWidget()->width() - width() - 16);
    move(x, 8);
    m_shadow->setGeometry(geometry().adjusted(-kShadowLeft, -kShadowTop, kShadowRight, kShadowBottom));
}

void FindBar::applyTheme(const Theme& theme)
{
    m_theme = theme;
    static_cast<FindShadowOverlay*>(m_shadow)->setDark(theme.dark);
    const QColor fg = theme.color("icon-secondary");
    const QColor hover = theme.color("fg-primary");
    m_expandBtn->setIcon(icons::make(m_replaceRow->isVisible() ? "chevron-down" : "chevron-right", fg, hover, 13));
    m_caseBtn->setIcon(icons::make("case-sensitive", fg, hover, 13));
    m_wordBtn->setIcon(icons::make("whole-word", fg, hover, 13));
    m_regexBtn->setIcon(icons::make("regex", fg, hover, 13));
    m_prevBtn->setIcon(icons::make("chevron-up", fg, hover, 13));
    m_nextBtn->setIcon(icons::make("chevron-down", fg, hover, 13));
    m_closeBtn->setIcon(icons::make("x", fg, hover, 13));
    m_replaceBtn->setIcon(icons::make("replace", fg, hover, 13));
    m_replaceAllBtn->setIcon(icons::make("replace-all", fg, hover, 13));
}

QString FindBar::query() const
{
    return m_findInput->text();
}

bool FindBar::caseSensitive() const
{
    return m_caseBtn->isChecked();
}

bool FindBar::wholeWord() const
{
    return m_wordBtn->isChecked();
}

bool FindBar::regex() const
{
    return m_regexBtn->isChecked();
}

bool FindBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible()) {
        reposition();
    } else if ((watched == m_findInput || watched == m_replaceInput) && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Escape) {
            closeBar();
            return true;
        }
        if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            if (watched == m_findInput)
                emit findNextRequested(ke->modifiers() & Qt::ShiftModifier);
            else
                emit replaceRequested(m_replaceInput->text());
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void FindBar::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        closeBar();
        return;
    }
    QWidget::keyPressEvent(event);
}

void FindBar::setReplaceVisible(bool visible)
{
    m_replaceRow->setVisible(visible);
    const QColor fg = m_theme.color("fg-secondary");
    const QColor hover = m_theme.color("fg-primary");
    m_expandBtn->setIcon(icons::make(visible ? "chevron-down" : "chevron-right", fg, hover, 13));
    if (isVisible())
        reposition();
}

void FindBar::emitQuery()
{
    if (m_findInput->text().isEmpty())
        m_countLabel->clear();
    emit queryChanged(m_findInput->text(), m_caseBtn->isChecked(), m_wordBtn->isChecked(), m_regexBtn->isChecked());
}

} // namespace kestrel
