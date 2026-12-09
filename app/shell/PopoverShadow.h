#pragma once

class QPainter;
class QRect;

namespace kestrel {

// 预渲染 9-slice 浮层阴影的外扩边距（与 4px 垂直下移偏移量精确匹配，零逐帧模糊开销）
inline constexpr int kShadowSpread = 12;
inline constexpr int kShadowOffsetY = 4;
inline constexpr int kShadowLeft = kShadowSpread;
inline constexpr int kShadowTop = kShadowSpread - kShadowOffsetY;
inline constexpr int kShadowRight = kShadowSpread;
inline constexpr int kShadowBottom = kShadowSpread + kShadowOffsetY;

// 用预先模糊缓存的 9-slice 阴影图在浮层卡片下方贴软阴影，替代高开销的 QGraphicsDropShadowEffect。
void drawPopoverShadow(QPainter& p, const QRect& cardRect, int borderRadius, bool dark);

} // namespace kestrel
