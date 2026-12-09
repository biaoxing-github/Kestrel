#include "panels/TerminalDecorations.h"
#include <QPainter>

namespace kestrel {
TerminalSelectionColors terminalSelectionColors(const Theme& theme, bool focused)
{
    return {theme.color("fg-primary"), theme.color(focused ? "bg-selection" : "bg-selection-inactive")};
}
void paintTerminalLink(QPainter& painter, const QList<QRectF>& cells, const Theme& theme)
{
    painter.setPen(theme.color("status-info"));
    for (const auto& rect : cells)
        painter.drawLine(rect.bottomLeft(), rect.bottomRight());
}
} // namespace kestrel
