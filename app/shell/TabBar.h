#pragma once

#include <QString>
#include <QWidget>

#include "theme/Theme.h"

namespace kestrel {

class FileIcons;
class TabStrip;

// 标签栏单项数据：由调用方从 Document 投影填充，标签栏不持有文档状态。
struct TabItem {
    quint64 id = 0;
    QString title;
    QString path;
    bool modified = false;
    bool readOnly = false;
    bool deleted = false;
};

// 36px 多文件标签栏（U6）：
// - 激活标签顶部绘制 1.5px 指示线；
// - 右侧关闭按钮在未保存时显示圆点、悬停时切换为 ×；
// - 支持中键关闭、拖动排序、只读与已删除标记。
class TabBar : public QWidget {
    Q_OBJECT

public:
    TabBar(const Theme& theme, const FileIcons& fileIcons, QWidget* parent = nullptr);

    int count() const;
    int currentIndex() const;
    int indexOf(quint64 id) const;
    const TabItem& itemAt(int index) const { return m_items[index]; }
    void insertTab(int index, const TabItem& item);
    void updateTab(int index, const TabItem& item);
    void removeTab(int index);
    void setCurrentIndex(int index);
    void applyTheme(const Theme& theme);

signals:
    void currentChanged(int index);
    void closeRequested(int index);
    void moved(int from, int to);

private:
    void syncTabAppearance(int index, const TabItem& item);
    void refreshAllIcons();

    Theme m_theme;
    const FileIcons& m_fileIcons;
    TabStrip* m_strip;
    QList<TabItem> m_items;
};

} // namespace kestrel
