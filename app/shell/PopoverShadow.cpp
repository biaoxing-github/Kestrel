#include "shell/PopoverShadow.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QPainter>
#include <QPixmap>
#include <QRect>
#include <algorithm>
#include <cstdint>
#include <vector>

namespace kestrel {

namespace {

constexpr int kBlurRadius = 4;
constexpr int kInnerSlice = 4;

// 对单通道 alpha 做一次可分离二维盒式模糊，连续 3 次即可得到平滑高斯软阴影。
void boxBlurPass(std::vector<uint8_t>& src, std::vector<uint8_t>& tmp, int size)
{
    const int span = kBlurRadius * 2 + 1;
    for (int y = 0; y < size; ++y) {
        const int row = y * size;
        for (int x = 0; x < size; ++x) {
            int sum = 0;
            for (int k = -kBlurRadius; k <= kBlurRadius; ++k)
                sum += src[row + std::clamp(x + k, 0, size - 1)];
            tmp[row + x] = uint8_t(sum / span);
        }
    }
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            int sum = 0;
            for (int k = -kBlurRadius; k <= kBlurRadius; ++k)
                sum += tmp[std::clamp(y + k, 0, size - 1) * size + x];
            src[y * size + x] = uint8_t(sum / span);
        }
    }
}

const QPixmap& shadowSprite(int borderRadius, bool dark)
{
    static QHash<int, QPixmap> cache;
    const int key = (borderRadius << 1) | (dark ? 1 : 0);
    if (auto it = cache.constFind(key); it != cache.constEnd())
        return *it;

    const int cut = kShadowSpread + borderRadius;
    const int size = cut * 2 + kInnerSlice;

    QImage mask(size, size, QImage::Format_ARGB32_Premultiplied);
    mask.fill(Qt::transparent);
    {
        QPainter mp(&mask);
        mp.setRenderHint(QPainter::Antialiasing, true);
        mp.setPen(Qt::NoPen);
        mp.setBrush(QColor(0, 0, 0, dark ? 115 : 46));
        mp.drawRoundedRect(QRectF(kShadowSpread, kShadowSpread, size - kShadowSpread * 2, size - kShadowSpread * 2),
                           borderRadius, borderRadius);
    }

    std::vector<uint8_t> alpha(size * size);
    std::vector<uint8_t> tmp(size * size);
    for (int y = 0; y < size; ++y) {
        const auto* scan = reinterpret_cast<const QRgb*>(mask.constScanLine(y));
        for (int x = 0; x < size; ++x)
            alpha[y * size + x] = uint8_t(qAlpha(scan[x]));
    }
    for (int pass = 0; pass < 3; ++pass)
        boxBlurPass(alpha, tmp, size);

    QImage blurred(size, size, QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < size; ++y) {
        auto* scan = reinterpret_cast<QRgb*>(blurred.scanLine(y));
        for (int x = 0; x < size; ++x)
            scan[x] = qRgba(0, 0, 0, alpha[y * size + x]);
    }

    return *cache.insert(key, QPixmap::fromImage(blurred));
}

} // namespace

void drawPopoverShadow(QPainter& p, const QRect& cardRect, int borderRadius, bool dark)
{
    if (!cardRect.isValid())
        return;

    const QPixmap& sprite = shadowSprite(borderRadius, dark);
    const int cut = kShadowSpread + borderRadius;
    const int s = sprite.width();
    const QRect out = cardRect.adjusted(-kShadowLeft, -kShadowTop, kShadowRight, kShadowBottom);
    const int midW = std::max(0, out.width() - cut * 2);
    const int midH = std::max(0, out.height() - cut * 2);
    const int rX = out.right() + 1 - cut;
    const int bY = out.bottom() + 1 - cut;

    // 四角原样贴图
    p.drawPixmap(QRect(out.left(), out.top(), cut, cut), sprite, QRect(0, 0, cut, cut));
    p.drawPixmap(QRect(rX, out.top(), cut, cut), sprite, QRect(s - cut, 0, cut, cut));
    p.drawPixmap(QRect(out.left(), bY, cut, cut), sprite, QRect(0, s - cut, cut, cut));
    p.drawPixmap(QRect(rX, bY, cut, cut), sprite, QRect(s - cut, s - cut, cut, cut));

    // 四边单向拉伸（跳过卡片遮挡的中心区域）
    if (midW > 0) {
        p.drawPixmap(QRect(out.left() + cut, out.top(), midW, cut), sprite, QRect(cut, 0, kInnerSlice, cut));
        p.drawPixmap(QRect(out.left() + cut, bY, midW, cut), sprite, QRect(cut, s - cut, kInnerSlice, cut));
    }
    if (midH > 0) {
        p.drawPixmap(QRect(out.left(), out.top() + cut, cut, midH), sprite, QRect(0, cut, cut, kInnerSlice));
        p.drawPixmap(QRect(rX, out.top() + cut, cut, midH), sprite, QRect(s - cut, cut, cut, kInnerSlice));
    }
}

} // namespace kestrel
