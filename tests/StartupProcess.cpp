// 启动与内存采样探针：复用真实产品对象，在 QApplication 前隔离配置，不改产品入口。
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QUuid>
#include <QTimer>
#include "../tools/bench/FirstFrame.h"
#include "core/AppContext.h"
#include "core/BackupStore.h"
#include "core/Commands.h"
#include "core/CoreBridge.h"
#include "core/EditorCommands.h"
#include "core/FileEvents.h"
#include "core/Git.h"
#include "core/Lsp.h"
#include "core/ProcessLogs.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Tasks.h"
#include "core/Workspace.h"
#include "editor/Documents.h"
#include "editor/Document.h"
#include "editor/EditorView.h"
#include "shell/MainWindow.h"
#include "theme/ThemeApplier.h"
#include "theme/ThemeManager.h"

using namespace kestrel;
int main(int argc, char** argv)
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName("Kestrel-startup-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const auto roaming = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const auto cleanup = qScopeGuard([&] {
        QDir(local).removeRecursively();
        if (roaming != local) QDir(roaming).removeRecursively();
    });
    QString scaleError;
    const auto scale = Settings::startupUiScale(&scaleError);
    qputenv("QT_SCALE_FACTOR", QByteArray::number(scale / 100.0, 'f', 2));
    QApplication app(argc, argv);
    qunsetenv("QT_SCALE_FACTOR");
    const auto args = app.arguments();
    if (args.size() < 2 || args.size() > 3 || QDir::currentPath() != "D:/lightweight-editor") return 2;
    const auto output = args[1];
    const auto project = QDir::currentPath();
    QFont font("Microsoft YaHei UI");
    font.setPixelSize(13);
    app.setFont(font);
    const auto identity = SingleInstance::serverName(app.applicationName());
    SingleInstance instance(identity, local + "/instances");
    if (instance.start(project, {project}, {}) != SingleInstance::StartResult::Primary) return 3;
    Settings settings;
    CoreBridge bridge(local + "/logs", settings, identity);
    Session session(local + "/state.json");
    ThemeManager themes(session);
    themes.load();
    theme::applyToApplication(themes.current());
    Workspace workspace(session, settings);
    Documents documents(themes, settings, workspace, session,
        BackupStore::instanceDirectory(local + "/backup", identity));
    Commands commands(nullptr);
    Git git(bridge, workspace, documents);
    Lsp lsp(bridge, workspace, documents, settings, Lsp::JavaCatalog::AfterFirstFrame);
    Tasks tasks(bridge, workspace, documents, settings, session);
    connectTaskRuntime(documents, tasks, lsp);
    lsp.setCmakeContexts(tasks.cmakeContexts());
    const AppContext context{bridge, themes, session, settings, workspace, documents, commands, git, lsp, tasks, instance};
    MainWindow window(context);
    workspace.bindWindows(instance, tasks, lsp);
    connectTaskRuntime(*window.fileEvents(), tasks);
    instance.watchWindow(&window);
    registerEditorCommands(context, &window);
    window.resize(1280, 800);
    new bench::FirstFrame(window, [&](double ms) {
        lsp.finishStartup();
        if (!bench::writeJson(output, {{"firstFrameMs", ms}, {"project", workspace.root()}})) app.exit(4);
    });
    git.deferStartupScan();
    workspace.initialize([&](const QString& error) {
        if (!error.isEmpty()) { app.exit(5); return; }
        if (workspace.root() != project) { app.exit(6); return; }
        window.show();
        git.finishStartupScan();
        if (args.size() == 3) {
            // 超阈值时确认框会再次打开文档；以实际激活的标签为准，避免误报取消或失败。
            documents.open(args[2]);
            const auto doc = documents.current();
            if (!doc || doc->path() != QFileInfo(args[2]).absoluteFilePath()) { app.exit(7); return; }
            const QJsonObject content{{"contentLoadedMs", bench::processAgeMs()},
                                      {"bytes", qint64(doc->view()->sci(SCI_GETLENGTH))},
                                      {"readOnly", doc->isReadOnly()}};
            if (!bench::writeJson(output + ".content", content)) { app.exit(8); return; }
        }
        instance.setReady();
    });
    (void)window.winId();
    return app.exec();
}
