#pragma once

#include <QJsonObject>

namespace kestrel {

class CoreBridge;
class ThemeManager;
class MainWindow;
class FileEvents;
struct AppContext;

// `kestrel.exe --self-test`：检查各依赖确实链接可用、跨语言两条通道可用，结果写入 app.log，
// 失败项数作为进程退出码（0 = 全部通过）。由 tools/dev.ps1 -SelfTest 调用。
void runSelfTest(const AppContext& context, MainWindow& window);

// 独立后台功能进程复用真实LSP/Git/任务检查，结果仍逐条交父进程汇总。
QJsonObject runLspSelfTest(const AppContext& context, FileEvents& events);

} // namespace kestrel
