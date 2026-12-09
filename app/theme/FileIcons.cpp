#include "theme/FileIcons.h"

#include "theme/Icons.h"

namespace kestrel {

namespace {

constexpr int kIconSize = 14;

struct ExtSpec {
    const char* ext;
    const char* icon;
    const char* colorToken;
};

// U4 指定的扩展名映射：全部使用主题令牌着色，不写死颜色值。
constexpr ExtSpec kExtSpecs[] = {
    {"py", "file-code", "syn-fn"},
    {"pyi", "file-code", "syn-fn"},
    {"java", "file-code", "syn-keyword"},
    {"go", "file-code", "syn-type"},
    {"json", "file-json", "syn-number"},
    {"jsonc", "file-json", "syn-number"},
    {"yaml", "file-sliders", "syn-macro"},
    {"yml", "file-sliders", "syn-macro"},
    {"xml", "code-xml", "syn-keyword"},
    {"md", "file-text", "status-info"},
    {"markdown", "file-text", "status-info"},
    {"toml", "file-cog", "syn-string"},
    {"gradle", "file-code", "syn-string"},
    {"kts", "file-code", "syn-string"},
};

} // namespace

FileIcons::FileIcons(const Theme& theme)
    : m_theme(theme)
{
    rebuild();
}

void FileIcons::applyTheme(const Theme& theme)
{
    m_theme = theme;
    rebuild();
}

void FileIcons::rebuild()
{
    const QColor folderColor = m_theme.color("fg-secondary");
    const QColor folderActive = m_theme.color("fg-primary");

    // QIcon::Off / QIcon::On 让 QTreeView 展开与收起文件夹时自动切换开合图标
    m_folder = QIcon();
    m_folder.addPixmap(icons::pixmap("folder", folderColor, kIconSize), QIcon::Normal, QIcon::Off);
    m_folder.addPixmap(icons::pixmap("folder", folderActive, kIconSize), QIcon::Active, QIcon::Off);
    m_folder.addPixmap(icons::pixmap("folder-open", folderColor, kIconSize), QIcon::Normal, QIcon::On);
    m_folder.addPixmap(icons::pixmap("folder-open", folderActive, kIconSize), QIcon::Active, QIcon::On);

    m_genericFile = icons::make("file", folderColor, folderActive, kIconSize);

    m_byExt.clear();
    for (const auto& spec : kExtSpecs) {
        const QColor c = m_theme.color(QString::fromLatin1(spec.colorToken));
        m_byExt.insert(QString::fromLatin1(spec.ext), icons::make(QString::fromLatin1(spec.icon), c, c, kIconSize));
    }
}

QIcon FileIcons::icon(IconType type) const
{
    return type == Folder ? m_folder : m_genericFile;
}

QIcon FileIcons::icon(const QFileInfo& info) const
{
    if (info.isDir())
        return m_folder;
    const QString ext = info.suffix().toLower();
    const auto it = m_byExt.constFind(ext);
    return it != m_byExt.constEnd() ? *it : m_genericFile;
}

QIcon FileIcons::iconForPath(const QString& path) const
{
    const QString ext = QFileInfo(path).suffix().toLower();
    const auto it = m_byExt.constFind(ext);
    return it != m_byExt.constEnd() ? *it : m_genericFile;
}

} // namespace kestrel
