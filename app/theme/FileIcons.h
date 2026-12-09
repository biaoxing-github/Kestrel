#pragma once

#include <QAbstractFileIconProvider>
#include <QFileInfo>
#include <QIcon>

#include "theme/Theme.h"

namespace kestrel {

// 按扩展名与文件夹状态提供主题色 Lucide SVG 图标（U4）。
// 既直接作为 QFileSystemModel 的图标提供器，也供标签栏、搜索结果与命令面板复用。
class FileIcons : public QAbstractFileIconProvider {
public:
    explicit FileIcons(const Theme& theme);

    void applyTheme(const Theme& theme);

    QIcon icon(IconType type) const override;
    QIcon icon(const QFileInfo& info) const override;
    QIcon iconForPath(const QString& path) const;
    QIcon folderIcon() const { return m_folder; }

private:
    void rebuild();

    Theme m_theme;
    QIcon m_folder;
    QIcon m_genericFile;
    QHash<QString, QIcon> m_byExt;
};

} // namespace kestrel
