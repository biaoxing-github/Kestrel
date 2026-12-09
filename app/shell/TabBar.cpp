#include "shell/TabBar.h"

#include <QAbstractButton>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QSignalBlocker>
#include <QTabBar>
#include <algorithm>
#include <functional>

#include "theme/FileIcons.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

// 关闭按钮：未保存且未悬停时画 6px 状态圆点；悬停或已保存时画 ×。
class TabCloseButton : public QAbstractButton {
public:
    TabCloseButton(const Theme& theme, QWidget* parent)
        : QAbstractButton(parent)
        , m_theme(theme)
    {
        setFixedSize(18, 18);
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setToolTip(QStringLiteral("关闭标签（Ctrl+W）"));
    }

    void setModified(bool modified)
    {
        if (m_modified == modified)
            return;
        m_modified = modified;
        update();
    }

    void setTabHovered(bool hovered)
    {
        if (m_tabHovered == hovered)
            return;
        m_tabHovered = hovered;
        update();
    }

    void applyTheme(const Theme& theme)
    {
        m_theme = theme;
        update();
    }

protected:
    void enterEvent(QEnterEvent* e) override
    {
        m_hovered = true;
        update();
        QAbstractButton::enterEvent(e);
    }

    void leaveEvent(QEvent* e) override
    {
        m_hovered = false;
        update();
        QAbstractButton::leaveEvent(e);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);

        if (m_hovered) {
            p.setPen(Qt::NoPen);
            p.setBrush(m_theme.color("ghost-active"));
            p.drawRoundedRect(rect(), 4, 4);
        }

        if (m_modified && !m_hovered) {
            p.setPen(Qt::NoPen);
            p.setBrush(m_theme.color("status-modified"));
            const QRectF dot((width() - 6.0) / 2.0, (height() - 6.0) / 2.0, 6.0, 6.0);
            p.drawEllipse(dot);
            return;
        }

        // 未修改标签的关闭按钮仅在悬停标签或按钮本身时显露，保持标签栏干净克制
        if (!m_modified && !m_tabHovered && !m_hovered)
            return;

        const QColor fg = m_hovered ? m_theme.color("fg-primary") : m_theme.color("icon-secondary");
        const QPixmap pm = icons::pixmap("x", fg, 12);
        p.drawPixmap((width() - 12) / 2, (height() - 12) / 2, pm);
    }

private:
    Theme m_theme;
    bool m_modified = false;
    bool m_tabHovered = false;
    bool m_hovered = false;
};

QString formatTabLabel(const TabItem& item)
{
    QString text = item.title;
    if (item.deleted)
        text += QStringLiteral(" · 已删除");
    else if (item.readOnly)
        text += QStringLiteral(" · 只读");
    return text;
}

// 每个标签在 insertTab 时都会挂上右侧 TabCloseButton，直接按不变量取用。
TabCloseButton* closeButtonAt(const QTabBar* strip, int index)
{
    auto* btn = static_cast<TabCloseButton*>(strip->tabButton(index, QTabBar::RightSide));
    Q_ASSERT(btn);
    return btn;
}

} // namespace

// 自绘顶部 1.5px 激活指示线、底部细线（激活标签下方无缝接入编辑画布）并响应中键关闭的 QTabBar。
class TabStrip : public QTabBar {
public:
    explicit TabStrip(const Theme& theme, QWidget* parent)
        : QTabBar(parent)
        , m_theme(theme)
    {
        setObjectName("TabStrip");
        setMovable(true);
        setExpanding(false);
        setDrawBase(false);
        setElideMode(Qt::ElideRight);
        setUsesScrollButtons(true);
        setIconSize({14, 14});
        setFixedHeight(36);
        setMouseTracking(true);
    }

    int hoveredTab() const { return m_hovered; }

    void applyTheme(const Theme& theme)
    {
        m_theme = theme;
        update();
    }

    std::function<void(int)> onHoverChanged;

protected:
    QSize tabSizeHint(int index) const override
    {
        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(QFont::Medium);
        const int textW = QFontMetrics(f).horizontalAdvance(tabText(index));
        // 左 12px + 图标 14px + 间距 7px + 标题 + 间距 6px + 关闭/圆点槽 18px + 右 8px
        const int w = std::clamp(12 + 14 + 7 + textW + 6 + 18 + 8, 92, 220);
        return {w, 36};
    }

    void paintEvent(QPaintEvent* event) override
    {
        QTabBar::paintEvent(event);
        QPainter p(this);
        p.setPen(Qt::NoPen);

        // 底部 1px border-subtle 细线，在激活标签下方用 tab-active-bg 抹平以无缝衔接面包屑画布
        p.setBrush(m_theme.color("border-subtle"));
        p.drawRect(0, height() - 1, width(), 1);

        const int idx = currentIndex();
        if (idx < 0)
            return;
        const QRect r = tabRect(idx);
        if (!r.isValid())
            return;
        p.setBrush(m_theme.color("tab-active-bg"));
        p.drawRect(r.left(), height() - 1, r.width() - 1, 1);

        // 原型 .editor-tab.active::before：1.5px 顶部激活指示线
        p.setBrush(m_theme.color("fg-primary"));
        p.drawRect(QRectF(r.left(), r.top(), r.width(), 1.5));
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        const int idx = tabAt(event->pos());
        if (idx != m_hovered) {
            m_hovered = idx;
            if (onHoverChanged)
                onHoverChanged(m_hovered);
        }
        QTabBar::mouseMoveEvent(event);
    }

    void leaveEvent(QEvent* event) override
    {
        if (m_hovered != -1) {
            m_hovered = -1;
            if (onHoverChanged)
                onHoverChanged(-1);
        }
        QTabBar::leaveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::MiddleButton) {
            const int idx = tabAt(event->pos());
            if (idx >= 0) {
                emit tabCloseRequested(idx);
                return;
            }
        }
        QTabBar::mouseReleaseEvent(event);
    }

private:
    Theme m_theme;
    int m_hovered = -1;
};

TabBar::TabBar(const Theme& theme, const FileIcons& fileIcons, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_fileIcons(fileIcons)
{
    setObjectName("TabBarContainer");
    setAttribute(Qt::WA_StyledBackground);
    setFixedHeight(36);

    m_strip = new TabStrip(theme, this);
    m_strip->onHoverChanged = [this](int) {
        for (int i = 0; i < m_items.size(); ++i)
            syncTabAppearance(i, m_items[i]);
    };

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_strip, 1);

    connect(m_strip, &QTabBar::currentChanged, this, [this](int idx) {
        for (int i = 0; i < m_strip->count(); ++i)
            syncTabAppearance(i, m_items[i]);
        emit currentChanged(idx);
    });
    connect(m_strip, &QTabBar::tabCloseRequested, this, &TabBar::closeRequested);
    connect(m_strip, &QTabBar::tabMoved, this, [this](int from, int to) {
        m_items.move(from, to);
        emit moved(from, to);
    });
}

int TabBar::count() const
{
    return m_strip->count();
}

int TabBar::currentIndex() const
{
    return m_strip->currentIndex();
}

int TabBar::indexOf(quint64 id) const
{
    for (int i = 0; i < m_items.size(); ++i) {
        if (m_items[i].id == id)
            return i;
    }
    return -1;
}

void TabBar::insertTab(int index, const TabItem& item)
{
    const QSignalBlocker blocker(m_strip);
    m_items.insert(index, item);
    const int actual = m_strip->insertTab(index, m_fileIcons.iconForPath(item.path), formatTabLabel(item));

    auto* closeBtn = new TabCloseButton(m_theme, m_strip);
    closeBtn->setModified(item.modified);
    connect(closeBtn, &QAbstractButton::clicked, this, [this, closeBtn] {
        for (int i = 0; i < m_strip->count(); ++i) {
            if (m_strip->tabButton(i, QTabBar::RightSide) == closeBtn) {
                emit closeRequested(i);
                return;
            }
        }
    });
    m_strip->setTabButton(actual, QTabBar::RightSide, closeBtn);
    syncTabAppearance(actual, item);
}

void TabBar::updateTab(int index, const TabItem& item)
{
    m_items[index] = item;
    syncTabAppearance(index, item);
}

void TabBar::removeTab(int index)
{
    const QSignalBlocker blocker(m_strip);
    m_items.removeAt(index);
    m_strip->removeTab(index);
    for (int i = 0; i < m_strip->count(); ++i)
        syncTabAppearance(i, m_items[i]);
}

void TabBar::setCurrentIndex(int index)
{
    const QSignalBlocker blocker(m_strip);
    m_strip->setCurrentIndex(index);
    for (int i = 0; i < m_strip->count(); ++i)
        syncTabAppearance(i, m_items[i]);
    m_strip->update();
}

void TabBar::applyTheme(const Theme& theme)
{
    m_theme = theme;
    m_strip->applyTheme(theme);
    refreshAllIcons();
}

void TabBar::syncTabAppearance(int index, const TabItem& item)
{
    QIcon tabIcon = m_fileIcons.iconForPath(item.path);
    if (item.deleted) {
        QPixmap pm = tabIcon.pixmap(QSize(14, 14), devicePixelRatio());
        QPainter p(&pm);
        p.setCompositionMode(QPainter::CompositionMode_SourceIn);
        p.fillRect(pm.rect(), m_theme.color("status-error"));
        p.end();
        tabIcon = QIcon(pm);
    }
    m_strip->setTabIcon(index, tabIcon);
    m_strip->setTabText(index, formatTabLabel(item));
    m_strip->setTabToolTip(index, item.path.isEmpty() ? item.title : item.path);
    // style.qss.in 不在 #TabStrip::tab 上写死 color，使 setTabTextColor 对“已删除”红字与激活/悬停/普通态均生效
    const bool activeOrHovered = index == m_strip->currentIndex() || index == m_strip->hoveredTab();
    const QColor fg =
        item.deleted ? m_theme.color("status-error") : m_theme.color(activeOrHovered ? "fg-primary" : "fg-secondary");
    m_strip->setTabTextColor(index, fg);
    auto* closeBtn = closeButtonAt(m_strip, index);
    closeBtn->setModified(item.modified);
    closeBtn->setTabHovered(index == m_strip->hoveredTab());
}

void TabBar::refreshAllIcons()
{
    for (int i = 0; i < m_items.size(); ++i) {
        closeButtonAt(m_strip, i)->applyTheme(m_theme);
        syncTabAppearance(i, m_items[i]);
    }
}

} // namespace kestrel
