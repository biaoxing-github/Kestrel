#pragma once

#include <array>

#include <QColor>
#include <QHash>
#include <QString>

namespace kestrel {

// 一套已编译的主题。颜色令牌名与原型 CSS 变量一致（去掉 "--"），由 Rust theme.rs 生成，例如：
// bg-canvas / bg-chrome / bg-elevated / bg-hover / bg-active / border-subtle / border-strong /
// fg-primary / fg-secondary / fg-muted / syn-keyword …… / term-bg / term-fg。
struct Theme {
    QString id;   // "builtin:shadcn-zinc"、"user:<文件名>"
    QString name; // 主题 JSON 中的 name
    QString path; // 主题文件；内置主题为 qrc 路径
    bool dark = true;
    bool imported = false;
    QHash<QString, QColor> colors;
    std::array<QColor, 16> ansi;

    QColor color(const QString& token) const;
};

} // namespace kestrel
