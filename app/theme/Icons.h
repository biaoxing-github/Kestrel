#pragma once

#include <QColor>
#include <QIcon>
#include <QPixmap>

namespace kestrel {

struct Theme;

namespace icons {

// 从 :/icons/<name>.svg 生成主题色像素图（按当前屏幕 DPR 渲染，带缓存）。
QPixmap pixmap(const QString& name, const QColor& color, int logicalSize = 14);

// 从 :/icons/<name>.svg 生成主题色图标：Lucide 图标用 stroke="currentColor"，渲染前替换成指定颜色。
// active 为悬停色（QIcon::Active），不传则与 normal 相同。
QIcon make(const QString& name, const QColor& normal, const QColor& active = {}, int logicalSize = 14);

// 主题色点：对角一半画布色、一半函数色，对应原型 .theme-trigger-dot。
QIcon swatch(const Theme& theme, int logicalSize = 14);

// 主题 4 色块预览卡（画布 + 关键字 + 函数 + 字符串），对应原型 .theme-swatch-stack。
QPixmap swatchStack(const Theme& theme);

// 切换主题时清空图标缓存，避免旧主题像素图驻留。
void clearCache();

} // namespace icons
} // namespace kestrel
