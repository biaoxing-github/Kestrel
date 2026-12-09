#pragma once

#include <QStringList>

class QWidget;

namespace kestrel {
class Workspace;
class Documents;

// 和既有 main 一样仅处理末尾路径，cwd 来自发送方，不改变进程当前目录。
QString externalOpenPath(const QString& cwd, const QStringList& args);
// 文档错误由Documents报告，切换结果只走Workspace::switchFinished。
void applyExternalOpen(const QString& path, Workspace& workspace, Documents& documents, QWidget* parent);
} // namespace kestrel
