#pragma once

#include <QMenu>

class QAction;
class QWidgetAction;

namespace kestrel {

class ThemeManager;

// shadcn 风格主题选择浮层（对应原型 Section 8 .theme-popover）：
// 宽 306px，按“已导入 / 亮色主题 / 深色主题”分组展示 4 色块预览卡与当前勾选项，
// 底部固定“导入 VS Code .json 主题”按钮与 Alt T 轮换徽章。
class ThemeMenu : public QMenu {
    Q_OBJECT

public:
    ThemeMenu(ThemeManager& themes, QList<QAction*> extraActions, QWidget* parent = nullptr);

signals:
    void message(const QString& text);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void rebuild();
    void importTheme();

    ThemeManager& m_themes;
    QList<QAction*> m_extra;
    QWidgetAction* m_contentAction = nullptr;
};

} // namespace kestrel
