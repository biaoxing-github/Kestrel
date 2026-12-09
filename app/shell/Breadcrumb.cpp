#include "shell/Breadcrumb.h"

#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>

#include "theme/Icons.h"

namespace kestrel {

Breadcrumb::Breadcrumb(const Theme& theme, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
{
    setObjectName("Breadcrumb");
    setAttribute(Qt::WA_StyledBackground);
    setFixedHeight(28);

    m_layout = new QHBoxLayout(this);
    m_layout->setContentsMargins(14, 0, 14, 0);
    m_layout->setSpacing(5);
    rebuild();
}

void Breadcrumb::setPath(const QString& filePath, const QString& workspaceRoot)
{
    m_filePath = filePath;
    m_workspaceRoot = workspaceRoot;
    rebuild();
}

void Breadcrumb::applyTheme(const Theme& theme)
{
    m_theme = theme;
    rebuild();
}

void Breadcrumb::rebuild()
{
    while (QLayoutItem* item = m_layout->takeAt(0)) {
        delete item->widget();
        delete item;
    }

    if (m_filePath.isEmpty()) {
        auto* empty = new QLabel(QStringLiteral("未打开文件"), this);
        empty->setObjectName("BreadcrumbSegment");
        m_layout->addWidget(empty);
        m_layout->addStretch();
        return;
    }

    QString display = QDir::cleanPath(m_filePath);
    if (!m_workspaceRoot.isEmpty()) {
        const QString rel = QDir(m_workspaceRoot).relativeFilePath(display);
        if (!rel.startsWith(QStringLiteral("..")))
            display = rel;
    }
    const QStringList parts = display.split('/', Qt::SkipEmptyParts);
    const QPixmap sepPm = icons::pixmap("chevron-right", m_theme.color("fg-muted"), 11);

    for (int i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            auto* sep = new QLabel(this);
            sep->setPixmap(sepPm);
            m_layout->addWidget(sep);
        }
        auto* seg = new QLabel(parts[i], this);
        seg->setObjectName(i + 1 == parts.size() ? "BreadcrumbCurrent" : "BreadcrumbSegment");
        m_layout->addWidget(seg);
    }
    m_layout->addStretch();
}

} // namespace kestrel
