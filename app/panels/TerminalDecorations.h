#pragma once

#include "theme/Theme.h"
#include <QList>
#include <QRectF>

class QPainter;

namespace kestrel {
// 界面独占的无状态终端装饰；不接触输入、PTY 或选择状态。
struct TerminalSelectionColors {
    QColor foreground, background;
};
TerminalSelectionColors terminalSelectionColors(const Theme& theme, bool focused);
void paintTerminalLink(QPainter& painter, const QList<QRectF>& cellRects, const Theme& theme);
} // namespace kestrel
