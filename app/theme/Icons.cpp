#include "theme/Icons.h"

#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QSvgRenderer>

#include "theme/Theme.h"

namespace kestrel::icons {

namespace {

// 原始 SVG 内容与已着色像素图均按需缓存，切换主题时清掉像素图缓存（4.3 节）。
QHash<QString, QByteArray>& svgCache()
{
    static QHash<QString, QByteArray> cache;
    return cache;
}

QHash<QString, QPixmap>& pixmapCache()
{
    static QHash<QString, QPixmap> cache;
    return cache;
}

QPixmap canvas(int logicalSize)
{
    const qreal dpr = qApp->devicePixelRatio();
    QPixmap pm(QSize(logicalSize, logicalSize) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    return pm;
}

const QByteArray& loadSvg(const QString& name)
{
    auto& cache = svgCache();
    auto it = cache.constFind(name);
    if (it != cache.constEnd())
        return *it;
    QFile f(QStringLiteral(":/icons/%1.svg").arg(name));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning() << "缺少图标资源" << name;
        return *cache.insert(name, {});
    }
    return *cache.insert(name, f.readAll());
}

} // namespace

QPixmap pixmap(const QString& name, const QColor& color, int logicalSize)
{
    const qreal dpr = qApp->devicePixelRatio();
    const QString key = QStringLiteral("%1|%2|%3|%4").arg(name).arg(color.rgba()).arg(logicalSize).arg(int(dpr * 100));
    auto& cache = pixmapCache();
    auto it = cache.constFind(key);
    if (it != cache.constEnd())
        return *it;

    const QByteArray& svg = loadSvg(name);
    if (svg.isEmpty())
        return {};
    QByteArray colored = svg;
    colored.replace("currentColor", color.name().toLatin1());
    QSvgRenderer renderer(colored);
    QPixmap pm = canvas(logicalSize);
    QPainter p(&pm);
    renderer.render(&p, QRectF(0, 0, logicalSize, logicalSize));
    return *cache.insert(key, pm);
}

QIcon make(const QString& name, const QColor& normal, const QColor& active, int logicalSize)
{
    const QPixmap normalPm = pixmap(name, normal, logicalSize);
    if (normalPm.isNull())
        return {};
    QIcon icon;
    icon.addPixmap(normalPm, QIcon::Normal);
    icon.addPixmap(pixmap(name, active.isValid() ? active : normal, logicalSize), QIcon::Active);
    return icon;
}

QIcon swatch(const Theme& theme, int logicalSize)
{
    // 原型 .theme-trigger-dot：圆点沿对角线一半画布色、一半函数色，外圈 border-strong
    QPixmap pm = canvas(logicalSize);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal d = logicalSize * 0.75;
    const QRectF dot((logicalSize - d) / 2, (logicalSize - d) / 2, d, d);
    QPainterPath circle;
    circle.addEllipse(dot);
    p.fillPath(circle, theme.color("bg-canvas"));
    p.setClipPath(circle);
    const QPolygonF lower{dot.topRight(), dot.bottomRight(), dot.bottomLeft()};
    p.setPen(Qt::NoPen);
    p.setBrush(theme.color("syn-fn"));
    p.drawPolygon(lower);
    p.setClipping(false);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(theme.color("border-strong"), 1));
    p.drawEllipse(dot);
    return QIcon(pm);
}

QPixmap swatchStack(const Theme& theme)
{
    // 原型 .theme-swatch-stack：padding 2px、圆角 5px、4 条 10x12 圆角 2px 语法/画布色条，间距 2px
    constexpr int w = 52;
    constexpr int h = 18;
    const qreal dpr = qApp->devicePixelRatio();
    QPixmap pm(QSize(w, h) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(theme.color("bg-chrome"));
    p.setPen(QPen(theme.color("border-subtle"), 1));
    p.drawRoundedRect(QRectF(0.5, 0.5, w - 1.0, h - 1.0), 5, 5);

    const char* tokens[4] = {"bg-canvas", "syn-keyword", "syn-fn", "syn-string"};
    p.setPen(Qt::NoPen);
    for (int i = 0; i < 4; ++i) {
        p.setBrush(theme.color(tokens[i]));
        p.drawRoundedRect(QRectF(3.0 + i * 12.0, 3.0, 10.0, 12.0), 2, 2);
    }
    return pm;
}

void clearCache()
{
    pixmapCache().clear();
}

} // namespace kestrel::icons
