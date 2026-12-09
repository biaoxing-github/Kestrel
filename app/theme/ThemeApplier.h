#pragma once

#include <QString>

namespace kestrel {

struct Theme;

namespace theme {

// 用主题颜色替换 :/style.qss.in 中的 @令牌@，得到最终样式表。
// unresolved 非空时返回未能替换的令牌名（模板写错或主题缺令牌）。
QString buildStyleSheet(const Theme& theme, QStringList* unresolved = nullptr);

// 应用到整个程序：样式表 + QPalette。编辑区（Scintilla）和自绘控件各自订阅 themeChanged。
void applyToApplication(const Theme& theme);

} // namespace theme
} // namespace kestrel
