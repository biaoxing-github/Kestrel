#include "theme/ThemeApplier.h"

#include <QApplication>
#include <QFile>
#include <QPalette>
#include <QRegularExpression>

#include "theme/Icons.h"
#include "theme/Theme.h"

namespace kestrel::theme {

QString buildStyleSheet(const Theme& theme, QStringList* unresolved)
{
    static const QString tmpl = [] {
        QFile f(":/style.qss.in");
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }();
    // 4px 间距网格与圆角比例尺占位符，与颜色令牌统一由模板展开
    static const QHash<QString, QString> layoutTokens = {
        {QStringLiteral("space-1"), QStringLiteral("4px")},    {QStringLiteral("space-2"), QStringLiteral("8px")},
        {QStringLiteral("space-3"), QStringLiteral("12px")},   {QStringLiteral("space-4"), QStringLiteral("16px")},
        {QStringLiteral("space-6"), QStringLiteral("24px")},   {QStringLiteral("radius-xs"), QStringLiteral("4px")},
        {QStringLiteral("radius-sm"), QStringLiteral("6px")},  {QStringLiteral("radius-md"), QStringLiteral("8px")},
        {QStringLiteral("radius-lg"), QStringLiteral("10px")},
    };
    static const QRegularExpression token(QStringLiteral("@([a-z0-9-]+)@"));

    QString out;
    out.reserve(tmpl.size());
    qsizetype last = 0;
    for (auto it = token.globalMatch(tmpl); it.hasNext();) {
        const auto m = it.next();
        out += QStringView(tmpl).mid(last, m.capturedStart() - last);
        const QString key = m.captured(1);
        if (const auto c = theme.colors.constFind(key); c != theme.colors.constEnd()) {
            out += c->name();
        } else if (const auto l = layoutTokens.constFind(key); l != layoutTokens.constEnd()) {
            out += *l;
        } else {
            out += m.captured(0);
            if (unresolved)
                unresolved->append(key);
        }
        last = m.capturedEnd();
    }
    out += QStringView(tmpl).mid(last);
    return out;
}

void applyToApplication(const Theme& theme)
{
    icons::clearCache();
    QStringList unresolved;
    qApp->setStyleSheet(buildStyleSheet(theme, &unresolved));
    if (!unresolved.isEmpty())
        qWarning() << "样式表中有未替换的令牌" << unresolved;

    QPalette p;
    p.setColor(QPalette::Window, theme.color("bg-chrome"));
    p.setColor(QPalette::WindowText, theme.color("fg-primary"));
    p.setColor(QPalette::Base, theme.color("bg-canvas"));
    p.setColor(QPalette::AlternateBase, theme.color("bg-subtle"));
    p.setColor(QPalette::Text, theme.color("fg-primary"));
    p.setColor(QPalette::Button, theme.color("bg-chrome"));
    p.setColor(QPalette::ButtonText, theme.color("fg-primary"));
    p.setColor(QPalette::Highlight, theme.color("bg-selection"));
    p.setColor(QPalette::HighlightedText, theme.color("fg-primary"));
    p.setColor(QPalette::ToolTipBase, theme.color("bg-elevated"));
    p.setColor(QPalette::ToolTipText, theme.color("fg-primary"));
    p.setColor(QPalette::PlaceholderText, theme.color("fg-placeholder"));
    p.setColor(QPalette::Link, theme.color("status-info"));
    p.setColor(QPalette::Light, theme.color("border-default"));
    p.setColor(QPalette::Midlight, theme.color("border-default"));
    p.setColor(QPalette::Mid, theme.color("border-subtle"));
    p.setColor(QPalette::Dark, theme.color("border-subtle"));
    p.setColor(QPalette::Shadow, theme.color("bg-canvas"));
    for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, role, theme.color("fg-muted"));
    QApplication::setPalette(p);
}

} // namespace kestrel::theme
