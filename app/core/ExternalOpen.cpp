#include "core/ExternalOpen.h"

#include <QDir>
#include <QFileInfo>

#include "core/Workspace.h"
#include "editor/Documents.h"

namespace kestrel {
QString externalOpenPath(const QString& cwd, const QStringList& args)
{
    if (args.isEmpty() || args.last().startsWith("--"))
        return {};
    return QDir::cleanPath(QDir::fromNativeSeparators(QDir(cwd).absoluteFilePath(args.last())));
}

void applyExternalOpen(const QString& path, Workspace& workspace, Documents& documents, QWidget* parent)
{
    if (path.isEmpty())
        return;
    if (!QFileInfo(path).isDir()) {
        documents.open(path);
        return;
    }
    workspace.switchTo(path, documents, parent, Workspace::SwitchSource::Folder);
}
} // namespace kestrel
