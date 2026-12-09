#pragma once

#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QHBoxLayout;

namespace kestrel {

// 28px 路径面包屑栏（U7）：按工作区相对路径切段并用 chevron-right 图标连接，末尾文件名高亮。
class Breadcrumb : public QWidget {
    Q_OBJECT

public:
    explicit Breadcrumb(const Theme& theme, QWidget* parent = nullptr);

    void setPath(const QString& filePath, const QString& workspaceRoot = {});
    void applyTheme(const Theme& theme);

private:
    void rebuild();

    Theme m_theme;
    QString m_filePath;
    QString m_workspaceRoot;
    QHBoxLayout* m_layout;
};

} // namespace kestrel
