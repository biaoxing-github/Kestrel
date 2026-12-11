#include <mutex>
#include <qt_windows.h>
#include <shellapi.h>

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QIcon>
#include <QJsonArray>
#include <QMessageBox>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QUuid>

#include "../tools/bench/FirstFrame.h"

#include "SelfTest.h"
#include "core/AppContext.h"
#include "core/BackupStore.h"
#include "core/Commands.h"
#include "core/CoreBridge.h"
#include "core/EditorCommands.h"
#include "core/ExternalOpen.h"
#include "core/FileEvents.h"
#include "core/Git.h"
#include "core/Lsp.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Tasks.h"
#include "core/Workspace.h"
#include "core/ProcessLogs.h"
#include "editor/Documents.h"
#include "editor/Document.h"
#include "editor/EditorView.h"
#include "shell/MainWindow.h"
#include "theme/ThemeApplier.h"
#include "theme/ThemeManager.h"

namespace {

// C++ 侧日志写到 <logDir>/app.log（每次启动覆盖）；Rust 侧写 core.log。
void installFileLog(const QString& logDir)
{
    static QFile file;
    static std::mutex mutex;
    QDir().mkpath(logDir);
    file.setFileName(logDir + "/app.log");
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return;
    qInstallMessageHandler([](QtMsgType type, const QMessageLogContext&, const QString& msg) {
        static const char* levels[] = {"DEBUG", "WARN", "CRIT", "FATAL", "INFO"};
        const QString line = QStringLiteral("%1 [%2] %3\n")
                                 .arg(QDateTime::currentDateTime().toString("HH:mm:ss.zzz"), levels[type], msg);
        std::lock_guard lock(mutex);
        file.write(line.toUtf8());
        file.flush();
    });
}

void configureUiFont()
{
    // 系统字体覆盖启动界面的中英文，避免多字体族引发首次回退枚举。
    QFont ui;
    ui.setFamily("Microsoft YaHei UI");
    ui.setPixelSize(13);
    QApplication::setFont(ui);
}

} // namespace

int main(int argc, char* argv[])
{
    // 只在入口前置读取倍率；Qt构造之后再改环境不会改变本进程的DPR。
    QCoreApplication::setApplicationName("Kestrel");
    QCoreApplication::setApplicationVersion(KESTREL_VERSION);
    const auto cwd = QDir::currentPath();
    int argumentCount = 0;
    auto** arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    QStringList args;
    for (int i = 1; i < argumentCount; ++i)
        args.append(QString::fromWCharArray(arguments[i]));
    LocalFree(arguments);
    // 日志保留真实路径；self-test/bench的设置与会话在QApplication前就隔离。
    const auto normalLogDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/logs";
    QString benchOutput, benchLocal, benchRoaming;
    const int benchIndex = args.indexOf("--bench");
    if (benchIndex >= 0) {
        if (benchIndex + 1 == args.size() || args.at(benchIndex + 1).startsWith("--"))
            return 1;
        benchOutput = QFileInfo(args.takeAt(benchIndex + 1)).absoluteFilePath();
        args.removeAt(benchIndex);
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setApplicationName("Kestrel-bench-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
        benchLocal = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        benchRoaming = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    }
    const bool selfTest = args.contains("--self-test");
    if (selfTest)
        QStandardPaths::setTestModeEnabled(true);
    QString scaleError;
    const int startupScale = kestrel::Settings::startupUiScale(&scaleError);
    const bool hadScale = qEnvironmentVariableIsSet("QT_SCALE_FACTOR");
    const auto previousScale = qgetenv("QT_SCALE_FACTOR");
    qputenv("QT_SCALE_FACTOR", QByteArray::number(startupScale / 100.0, 'f', 2));
    QApplication app(argc, argv);
    // Qt消费-platform/-style等参数后，只将剩余业务参数交给单实例和外部打开。
    args = app.arguments().mid(1);
    args.removeAll("--self-test");
    if (!benchOutput.isEmpty()) {
        const int index = args.indexOf("--bench");
        args.removeAt(index + 1);
        args.removeAt(index);
    }
    // Qt已捕获因子；子进程继承用户原环境，不继承Kestrel的额外缩放。
    if (hadScale)
        qputenv("QT_SCALE_FACTOR", previousScale);
    else
        qunsetenv("QT_SCALE_FACTOR");
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/branding/kestrel.ico")));
    const auto benchCleanup = qScopeGuard([&] {
        if (!benchOutput.isEmpty()) {
            QDir(benchLocal).removeRecursively();
            if (benchRoaming != benchLocal)
                QDir(benchRoaming).removeRecursively();
        }
    });
    QString instanceName = benchOutput.isEmpty() ? QStringLiteral("default") : app.applicationName();
    for (int i = 0; i < args.size();) {
        if (args.at(i) != "--instance-name") {
            ++i;
            continue;
        }
        if (i + 1 == args.size() || args.at(i + 1).isEmpty() || args.at(i + 1).startsWith("--")) {
            QMessageBox::critical(nullptr, "Kestrel", QStringLiteral("--instance-name 需要一个实例名称"));
            return 1;
        }
        instanceName = args.takeAt(i + 1);
        args.removeAt(i);
    }
    const QString statePath = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/state.json";
    QString fallbackRoot;
    if (selfTest) fallbackRoot = cwd;
    else {
        QFile stateFile(statePath);
        if (stateFile.open(QIODevice::ReadOnly)) {
            const auto recent = QJsonDocument::fromJson(stateFile.readAll()).object().value("workspace.recent").toArray();
            if (!recent.isEmpty()) fallbackRoot = recent.first().toString();
        }
    }
    const auto instanceIdentity = kestrel::SingleInstance::serverName(instanceName);
    kestrel::SingleInstance instance(
        instanceIdentity, QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/instances");
    if (instanceIdentity.isEmpty()) {
        QMessageBox::critical(nullptr, "Kestrel", instance.errorString());
        return 1;
    }
    const auto started = instance.start(cwd, args, fallbackRoot);
    if (started == kestrel::SingleInstance::StartResult::Forwarded)
        return 0;
    if (started == kestrel::SingleInstance::StartResult::Failed) {
        QMessageBox::critical(nullptr, "Kestrel", instance.errorString());
        return 1;
    }

    kestrel::ProcessLogs processLogs(normalLogDir);
    const QString logDir = benchOutput.isEmpty() ? processLogs.directory() : benchOutput + ".logs";
    installFileLog(logDir);
    if (!processLogs.error().isEmpty()) qWarning().noquote() << processLogs.error();
    qInfo().noquote() << "项目窗口" << app.applicationPid() << instance.root() << instance.serviceName();
    configureUiFont();

    // 自检不碰真实的用户数据：state.json、用户主题目录切到 Qt 测试路径并清空（日志仍写真实目录，供 dev.ps1 读取）
    if (selfTest) {
        QDir(kestrel::ThemeManager::userThemeDir()).removeRecursively();
    }
    if (selfTest)
        QFile::remove(statePath);

    // 主题先于主窗口加载，第一帧就是正确配色
    kestrel::Settings settings;
    kestrel::CoreBridge bridge(logDir, settings, instanceIdentity);
    kestrel::Session session(statePath);
    kestrel::ThemeManager themes(session);
    themes.load();
    kestrel::theme::applyToApplication(themes.current());
    QObject::connect(&themes, &kestrel::ThemeManager::themeChanged, &kestrel::theme::applyToApplication);

    kestrel::Workspace workspace(session, settings);
    const auto backupRoot = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/backup";
    kestrel::Documents documents(themes, settings, workspace, session,
                                 kestrel::BackupStore::instanceDirectory(backupRoot, instanceIdentity));
    kestrel::Commands commands(nullptr);
    kestrel::Git git(bridge, workspace, documents);
    kestrel::Lsp lsp(bridge, workspace, documents, settings, kestrel::Lsp::JavaCatalog::AfterFirstFrame);
    kestrel::Tasks tasks(bridge, workspace, documents, settings, session);
    kestrel::connectTaskRuntime(documents, tasks, lsp);
    lsp.setCmakeContexts(tasks.cmakeContexts());
    const kestrel::AppContext context{bridge,    themes,   session, settings, workspace,
                                      documents, commands, git,     lsp,      tasks, instance};
    commands.applyOverrides(settings.value("keybindings").toObject());
    QObject::connect(&settings, &kestrel::Settings::changed, &commands,
                     [&] { commands.applyOverrides(settings.value("keybindings").toObject()); });
    kestrel::MainWindow window(context);
    workspace.bindWindows(instance, tasks, lsp);
    QObject::connect(&workspace, &kestrel::Workspace::switchFinished, &window,
        [&](kestrel::Workspace::SwitchOutcome, const QString& error) { if (!error.isEmpty()) window.showMessage(error); });
    QObject::connect(&instance, &kestrel::SingleInstance::message, &window, &kestrel::MainWindow::showMessage);
    QObject::connect(&session, &kestrel::Session::failed, &window, &kestrel::MainWindow::showMessage);
    QObject::connect(&session, &kestrel::Session::message, &window, &kestrel::MainWindow::showMessage);
    instance.setCloseHandler([&](std::function<void(const QString&)> completed) {
        documents.prepareWorkspaceChange();
        const auto remaining = std::make_shared<int>(2);
        const auto closed = [&, remaining, completed] {
            if (--*remaining == 0) session.whenIdle([&, completed](const QString& error) {
                if (!error.isEmpty()) {
                    documents.restoreSession();
                    lsp.resumeSession();
                    tasks.open();
                }
                completed(error);
            });
        };
        tasks.closeSession(closed);
        lsp.closeSession(closed);
    });
    kestrel::connectTaskRuntime(*window.fileEvents(), tasks);
    instance.watchWindow(&window);
    QObject::connect(&instance, &kestrel::SingleInstance::activationRequested, &window,
                     &kestrel::MainWindow::activateFromExternalOpen);
    QObject::connect(&instance, &kestrel::SingleInstance::openRequested, &window,
                     [&](const QString& sourceCwd, const QStringList& sourceArgs) {
                         kestrel::applyExternalOpen(kestrel::externalOpenPath(sourceCwd, sourceArgs),
                                                    workspace, documents, &window);
                     });
    QObject::connect(&git, &kestrel::Git::message, &window, &kestrel::MainWindow::showMessage);
    QObject::connect(&lsp, &kestrel::Lsp::message, &window, &kestrel::MainWindow::showMessage);
    QObject::connect(&tasks, &kestrel::Tasks::message, &window, &kestrel::MainWindow::showMessage);
    kestrel::registerEditorCommands(context, &window);
    new kestrel::bench::FirstFrame(window, [&](double) {
        lsp.finishStartup();
        processLogs.prune();
    });
    // 界面构造时已恢复窗口几何，只有首次启动才使用默认尺寸。
    const auto projectLayout = session.workspaceValue("windows.layout", instance.root()).toObject();
    if (projectLayout.value("geometry").toString().isEmpty() &&
        session.value("layout.geometry").toString().isEmpty())
        window.resize(1280, 800);
    if (!benchOutput.isEmpty()) {
        new kestrel::bench::FirstFrame(window, [&](double ms) {
            const QJsonObject result{{"firstFrameMs", ms},
                                     {"project", workspace.root()},
                                     {"dpi", window.logicalDpiX()},
                                     {"devicePixelRatio", window.devicePixelRatioF()},
                                     {"kind", "kestrel-project-first-frame"}};
            qInfo().noquote() << "BENCH" << QJsonDocument(result).toJson(QJsonDocument::Compact);
            app.exit(ms >= 0 && kestrel::bench::writeJson(benchOutput, result) ? 0 : 1);
        });
        QTimer::singleShot(15000, &app, [] { QCoreApplication::exit(2); });
    }
    const auto path = kestrel::externalOpenPath(cwd, args);
    if (!instance.root().isEmpty())
        git.deferStartupScan();
    workspace.initialize([&](const QString& error) {
        if (!error.isEmpty()) {
            QMessageBox::critical(nullptr, "Kestrel", error);
            app.exit(1);
            return;
        }
        window.show();
        git.finishStartupScan();
        if (!scaleError.isEmpty()) window.showMessage(scaleError);
        if (selfTest) {
            instance.setReady();
            kestrel::runSelfTest(context, window);
        } else if (!path.isEmpty()) {
            if (!QFileInfo(path).isDir()) {
                if (workspace.root().isEmpty())
                    documents.restoreSession();
                documents.open(path);
            }
        } else if (workspace.root().isEmpty()) {
            documents.restoreSession();
            if (!fallbackRoot.isEmpty() && !args.contains("--new-window"))
                window.showMessage(QStringLiteral("上次的工作区不存在：%1").arg(fallbackRoot));
        }
        if (!selfTest) instance.setReady();
    });

    // 状态提交在线程中执行；此时创建隐藏原生窗口，让 HWND 初始化与磁盘提交重叠。
    // 仍由 initialize 成功回调显示完整窗口，不提前显示空壳，也不跳过提交失败处理。
    if (!instance.root().isEmpty())
        (void)window.winId();

    // 旧目录没有可核实的实例身份，保留原文并报告位置，不让任意新实例接管或清理。
    for (const auto& directory : QDir(backupRoot).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (directory.fileName() != "instances" &&
            !QDir(directory.absoluteFilePath()).entryList({"*.bak"}, QDir::Files).isEmpty()) {
            const auto message = QStringLiteral("发现旧版未隔离备份，已保留且未自动恢复：%1").arg(backupRoot);
            qWarning().noquote() << message;
            window.showMessage(message);
            break;
        }
    }

    return app.exec();
}
