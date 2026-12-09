#pragma once

class QWidget;
namespace kestrel {
struct AppContext;
// 仅注册功能线负责的命令；界面命令由 MainWindow 注册。
void registerEditorCommands(const AppContext& context, QWidget* window);
} // namespace kestrel
