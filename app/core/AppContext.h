#pragma once

namespace kestrel {
class CoreBridge;
class ThemeManager;
class Session;
class Settings;
class Workspace;
class Documents;
class Commands;
class Git;
class Lsp;
class Tasks;
class SingleInstance;

// main 持有服务；工作台只借用，不接管生命周期。
struct AppContext {
    CoreBridge& bridge;
    ThemeManager& themes;
    Session& session;
    Settings& settings;
    Workspace& workspace;
    Documents& documents;
    Commands& commands;
    Git& git;
    Lsp& lsp;
    Tasks& tasks;
    SingleInstance& windows;
};
} // namespace kestrel
