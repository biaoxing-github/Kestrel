#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>
#include <cstdio>
#include <algorithm>
#include <functional>
#include <qt_windows.h>

#include "core/ExternalOpen.h"
#include "core/AppContext.h"
#include "core/Commands.h"
#include "core/EditorCommands.h"
#include "core/Git.h"
#include "core/CoreBridge.h"
#include "core/Lsp.h"
#include "core/Tasks.h"
#include "core/BackupStore.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/ProcessLogs.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "theme/ThemeManager.h"

using namespace kestrel;
// 只在夹具进程替换Win32导入槽，固定身份读取失败；生产代码不增加故障注入入口。
extern "C" BOOL (WINAPI* __imp_OpenProcessToken)(HANDLE, DWORD, PHANDLE);
namespace {
BOOL WINAPI deniedToken(HANDLE, DWORD, PHANDLE)
{
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}
bool waitUntil(const std::function<bool()>& condition, int timeout = 5000)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition()) {
        if (elapsed.elapsed() >= timeout)
            return false;
        QEventLoop loop;
        QTimer::singleShot(1, Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}
void output(const QJsonObject& result)
{
    const auto line = QJsonDocument(result).toJson(QJsonDocument::Compact) + char(10);
    fwrite(line.constData(), 1, size_t(line.size()), stdout);
    fflush(stdout);
}
bool put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
struct Environment {
    Settings settings;
    Session session;
    ThemeManager themes;
    Workspace workspace;
    Documents documents;
    explicit Environment(const QString& directory)
        : session(directory + "/state.json")
        , themes(session)
        , workspace(session, settings)
        , documents(themes, settings, workspace, session, directory + "/backup")
    {
        themes.load();
    }
};
void configure(QProcess& child, const QStringList& args, const QString& cwd)
{
    child.setProgram(QCoreApplication::applicationFilePath());
    child.setArguments(QStringList{"-platform", "offscreen"} + args);
    child.setWorkingDirectory(cwd);
    child.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* a) { a->flags |= CREATE_NO_WINDOW; });
}
void stop(QProcess& child)
{
    if (child.state() != QProcess::NotRunning) {
        child.kill();
        child.waitForFinished(5000);
    }
}
// 真实次进程只通过正常的服务名、锁目录和参数调用生产 start。
bool send(const QString& directory, const QString& name, const QString& cwd, const QStringList& args)
{
    QProcess child;
    configure(child, QStringList{"send", directory, name} + args, cwd);
    child.start();
    const bool ended = waitUntil([&] { return child.state() == QProcess::NotRunning; });
    if (!ended)
        stop(child);
    const bool ok = ended && child.exitCode() == 0 && child.exitStatus() == QProcess::NormalExit;
    if (!ok)
        qWarning().noquote() << child.readAllStandardError();
    return ok;
}
bool choose(const QString& label, const std::function<void()>& action)
{
    bool clicked = false;
    QTimer click, deadline;
    deadline.setSingleShot(true);
    QObject::connect(&click, &QTimer::timeout, &click, [&] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!dialog) return;
        for (auto* button : dialog->buttons())
            if (button->text() == label) {
                click.stop();
                clicked = true;
                button->click();
                return;
            }
    });
    QObject::connect(&deadline, &QTimer::timeout, &deadline, [&] {
        click.stop();
        if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) dialog->reject();
    });
    click.start(1);
    deadline.start(1000);
    action();
    return clicked;
}

// 自动选择真实文件夹对话框中的目标，触发生产命令，不替换命令动作。
bool chooseFolder(const QString& path, const std::function<void()>& action)
{
    bool selected = false;
    QTimer choose, deadline;
    deadline.setSingleShot(true);
    QObject::connect(&choose, &QTimer::timeout, &choose, [&] {
        if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget())) {
            choose.stop();
            dialog->setDirectory(path);
            selected = QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection);
        }
    });
    QObject::connect(&deadline, &QTimer::timeout, &deadline, [&] {
        choose.stop();
        if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget())) dialog->reject();
    });
    choose.start(1);
    deadline.start(1000);
    action();
    return selected;
}

// 真实窗口进程用生产项目锁/路由；屏障只控制夹具写入时序，不进入产品。
QStringList multiWindowChecks(const QString& directory, const QString& project)
{
    QElapsedTimer clock;
    clock.start();
    const auto stage = [&](const char* label) { qWarning() << "MULTI_WINDOW_STAGE" << label << clock.elapsed(); };
    QStringList errors;
    const auto require = [&](bool ok, const QString& what) {
        if (!ok) {
            errors.append(what);
            qWarning() << "MULTI_WINDOW_FAILURE" << what;
        }
    };
    const auto name = SingleInstance::serverName("multi-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    const auto secondRoot = directory + "/project-two";
    const auto nestedRoot = secondRoot + "/nested";
    QDir().mkpath(nestedRoot);
    const auto nestedFile = nestedRoot + "/file.txt";
    const auto outsideFile = directory + "/outside.txt";
    require(put(nestedFile, "nested") && put(outsideFile, "outside"), "multiFixture");
    SingleInstance empty(name + "-empty", directory + "/empty-locks");
    require(empty.start(project, {outsideFile}) == SingleInstance::StartResult::Primary && empty.root().isEmpty(),
        "fileWithoutAnyWindowOwnsEmptyProject");
    empty.setReady();
    SingleInstance anotherEmpty(name + "-empty", directory + "/empty-locks");
    require(anotherEmpty.start(project, {"--new-window"}, project) == SingleInstance::StartResult::Forwarded,
        "explicitEmptyWindowOnlyHasOneOwner");
    QProcess a, b, nested;
    QStringList logDirectories;
    bool recoveredOwnBackup = false;
    const auto javaRoot = directory + "/shared-java";
    QDir().mkpath(javaRoot);
    put(javaRoot + "/Probe.java", "class Probe {}\n");
    const auto javaScript = QDir(project).filePath("tests/lsp_identity_server.py");
    const auto cleanup = qScopeGuard([&] { stop(a); stop(b); stop(nested); });
    const auto launch = [&](QProcess& child, const QString& root) {
        configure(child, {"serve", directory + "/multi", name, root, javaScript, javaRoot}, project);
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("LOCALAPPDATA", directory + "/java-data");
        child.setProcessEnvironment(environment);
        child.start();
        QByteArray output;
        const bool ready = waitUntil([&] { output += child.readAllStandardOutput(); return output.contains("primary") || child.state() == QProcess::NotRunning; });
        if (ready && output.contains("primary")) {
            const auto result = QJsonDocument::fromJson(output.trimmed()).object();
            logDirectories.append(result.value("logDirectory").toString());
            recoveredOwnBackup = result.value("recoveredOwnBackup").toBool();
        }
        if (!ready || !output.contains("primary")) qWarning().noquote() << "窗口夹具未就绪：" << root << output << child.readAllStandardError();
        return ready && child.state() == QProcess::Running && output.contains("primary");
    };
    const bool alive = launch(a, project) && launch(b, secondRoot) && launch(nested, nestedRoot);
    require(alive, "differentProjectsAlive");
    if (!alive) return errors;
    stage("threeProcesses");
    const auto forwardedTo = [&](QProcess& target, const QString& path) {
        a.readAllStandardOutput(); b.readAllStandardOutput(); nested.readAllStandardOutput();
        if (!send(directory + "/multi", name, project, {path})) return false;
        QByteArray output;
        return waitUntil([&] { output += target.readAllStandardOutput(); return output.contains("received"); });
    };
    require(forwardedTo(a, project) && a.state() == QProcess::Running && b.state() == QProcess::Running, "sameProjectOnlyActivates");
    require(forwardedTo(nested, nestedFile), "fileLongestRoot");
    require(forwardedTo(a, project + "/app/main.cpp"), "fileContainingProject");
    // 上一条显式唤起A；无包含根的文件应交最后活动者A，而非最后启动者。
    require(forwardedTo(a, outsideFile), "fileLastActive");
    stage("routing");
    const auto javaMarker = [&](const QString& root) {
        QFile file(directory + "/multi/java-" + BackupStore::workspaceKey(root) + ".json");
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
    };
    const auto parentJava = javaMarker(project), nestedJava = javaMarker(nestedRoot);
    const auto parentData = QDir::fromNativeSeparators(parentJava.value("dataDir").toString());
    const auto nestedData = QDir::fromNativeSeparators(nestedJava.value("dataDir").toString());
    require(parentJava.value("rootUri") == nestedJava.value("rootUri") && !parentData.isEmpty() && parentData != nestedData &&
        parentData.contains('/' + BackupStore::workspaceKey(project) + '/') && nestedData.contains('/' + BackupStore::workspaceKey(nestedRoot) + '/'),
        "liveJavaLspInstancesUseIsolatedDataDirectoriesForSameLanguageRoot");
    const auto javaProcess = OpenProcess(SYNCHRONIZE, FALSE, DWORD(parentJava.value("pid").toInteger()));
    const auto javaHandle = qScopeGuard([&] { if (javaProcess) CloseHandle(javaProcess); });
    a.readAllStandardOutput();
    require(send(directory + "/multi", name, project, {project + "/__close_java_fixture__.txt"}), "requestLspSessionClose");
    QByteArray closeOutput;
    require(javaProcess && waitUntil([&] { closeOutput += a.readAllStandardOutput(); return closeOutput.contains("javaClosed"); }) &&
        WaitForSingleObject(javaProcess, 0) == WAIT_OBJECT_0, "lspSessionClosedArrivesAfterRealServiceProcessExited");
    const auto currentRoot = directory + "/current";
    QDir().mkpath(currentRoot);
    SingleInstance current(name, directory + "/multi/locks");
    require(current.start(project, {currentRoot}) == SingleInstance::StartResult::Primary, "switchSourcePrimary");
    Environment switching(directory + "/switch-state");
    CoreBridge switchingBridge(directory + "/switch-logs", switching.settings, name);
    Lsp switchingLsp(switchingBridge, switching.workspace, switching.documents, switching.settings);
    const auto tasksPath = directory + "/switch-tasks.json";
    const auto taskMarker = directory + "/task-started";
    put(tasksPath, QJsonDocument(QJsonArray{QJsonObject{{"label", "switch-long"},
        {"command", QJsonArray{QStandardPaths::findExecutable("python.exe"), "-S", "-c",
            "import sys,time; open(sys.argv[1],'w').write('started'); time.sleep(60)", taskMarker}},
        {"cwd", project}}}).toJson());
    Tasks switchingTasks(switchingBridge, switching.workspace, switching.documents, switching.settings, switching.session,
        TaskResources{tasksPath});
    connectTaskRuntime(switching.documents, switchingTasks, switchingLsp);
    switching.workspace.bindWindows(current, switchingTasks, switchingLsp);
    bool initialized = false;
    switching.workspace.initialize([&](const QString& error) { initialized = error.isEmpty(); });
    require(waitUntil([&] { return initialized; }), "initialProjectCommitted");
    stage("switchInitialized");
    current.setReady();
    const auto original = current.root();
    bool listed = false, running = false, stopped = false;
    QObject::connect(&switchingTasks, &Tasks::listChanged, &switchingTasks, [&](quint64, const QJsonArray& items) { listed = !items.isEmpty(); });
    QObject::connect(&switchingTasks, &Tasks::stateChanged, &switchingTasks, [&](const QJsonObject& state) {
        running |= state.value("state") == "running";
        stopped |= state.value("state") == "stopped";
    });
    switchingTasks.refresh();
    require(waitUntil([&] { return listed; }), "switchTaskIdentified");
    switchingTasks.run("user:switch-long", QSize(80, 12));
    require(waitUntil([&] { return running && QFileInfo::exists(taskMarker); }), "switchTaskReallyRunning");
    stage("taskRunning");
    const auto dirtyPath = directory + "/switch-dirty.txt";
    put(dirtyPath, "original");
    auto* dirty = switching.documents.open(dirtyPath);
    dirty->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
    auto outcome = Workspace::SwitchOutcome::Unchanged;
    bool switched = false;
    QString switchMessage;
    int switchResults = 0, documentMessages = 0;
    QObject::connect(&switching.workspace, &Workspace::switchFinished, &switching.workspace,
        [&](Workspace::SwitchOutcome result, const QString& message) { outcome = result; switchMessage = message; switched = true; ++switchResults; });
    const auto documentMessageConnection = QObject::connect(&switching.documents, &Documents::message, &switching.documents,
        [&](const QString&) { ++documentMessages; });
    Commands commands(nullptr);
    Git git(switchingBridge, switching.workspace, switching.documents);
    const AppContext context{switchingBridge, switching.themes, switching.session, switching.settings, switching.workspace,
        switching.documents, commands, git, switchingLsp, switchingTasks, current};
    registerEditorCommands(context, nullptr);
    const bool folderSelected = chooseFolder(project, [&] { commands.run("file.openFolder"); });
    QObject::disconnect(documentMessageConnection);
    require(folderSelected && switchResults == 1 && documentMessages == 0,
        "openFolderReportsSwitchMessageOnlyOnceViaFinished");
    require(switched && outcome == Workspace::SwitchOutcome::ActivatedOther && current.root() == original &&
        switching.workspace.root() == original && dirty->isModified() && !stopped,
        "occupiedProjectActivatesWithoutDiscardingOrStopping");
    require(switchMessage == QStringLiteral("lightweight-editor 已在其他窗口打开"),
        "occupiedProjectReportsTargetName");
    const auto nextRoot = directory + "/switch-target";
    QDir().mkpath(nextRoot);
    require(choose(QStringLiteral("取消"), [&] {
        switching.workspace.switchTo(nextRoot, switching.documents, nullptr, Workspace::SwitchSource::Folder);
    }) && outcome == Workspace::SwitchOutcome::Cancelled && dirty->isModified() && !stopped && current.root() == original,
        "cancelKeepsOriginalLockDocumentAndTask");
    // 真正拒绝一次state替换，等失败已发布后再释放占用；后续切换不应复用这条旧错误。
    bool previousWritesDone = false;
    switching.session.whenIdle([&](const QString& error) { previousWritesDone = error.isEmpty(); });
    const bool stateReady = waitUntil([&] { return previousWritesDone; });
    const auto statePath = switching.session.path().toStdWString();
    const auto occupiedState = CreateFileW(statePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool failurePublished = false;
    QString failedWriteMessage;
    quint64 failedOperation = 0;
    const auto failedWriteConnection = QObject::connect(&switching.session, &Session::committed, &switching.session,
        [&](quint64 id, const QString& error) {
            if (id == failedOperation) { failedWriteMessage = error; failurePublished = true; }
        });
    failedOperation = switching.session.setValue("fixture.previousFailure", true);
    // 同一未完成失败属于两个重叠屏障；各自都必须收到，不能由先完成的屏障消费。
    int pendingBarriersDone = 0, pendingBarriersFailed = 0;
    for (int i = 0; i < 2; ++i)
        switching.session.whenIdle([&](const QString& error) {
            ++pendingBarriersDone;
            if (!error.isEmpty()) ++pendingBarriersFailed;
        });
    const bool pendingFailureReported = stateReady && occupiedState != INVALID_HANDLE_VALUE &&
        waitUntil([&] { return failurePublished && pendingBarriersDone == 2; }) &&
        !failedWriteMessage.isEmpty() && pendingBarriersFailed == 2;
    // 再制造一次只发布、未经过屏障的旧失败，保留原回归对“错误粘住”的复现能力。
    failurePublished = false;
    failedWriteMessage.clear();
    failedOperation = switching.session.setValue("fixture.previousFailure", true);
    const bool stateFailureReported = waitUntil([&] { return failurePublished; }) && !failedWriteMessage.isEmpty();
    QObject::disconnect(failedWriteConnection);
    if (occupiedState != INVALID_HANDLE_VALUE) CloseHandle(occupiedState);
    qWarning().noquote() << "SESSION_PREVIOUS_FAILURE" << stateFailureReported << failedWriteMessage
                        << "pendingBarriers" << pendingBarriersDone << pendingBarriersFailed;
    switched = false;
    const bool confirmed = choose(QStringLiteral("不保存"), [&] {
        switching.workspace.switchTo(nextRoot, switching.documents, nullptr, Workspace::SwitchSource::Folder);
    });
    const bool switchCompleted = confirmed && waitUntil([&] { return switched; });
    QLockFile released(directory + "/multi/locks/" + current.projectService(original) + ".lock");
    released.setStaleLockTime(0);
    require(pendingFailureReported && stateFailureReported && switchCompleted && outcome == Workspace::SwitchOutcome::Switched && stopped && current.root() == nextRoot &&
        switching.workspace.root() == nextRoot && switching.session.value("workspace.recent").toArray().first() == nextRoot && released.tryLock(0),
        "reportedStateFailureDoesNotRejectNextSwitchOrReleaseLockEarly");
    stage("switchCompleted");
    const auto secondBackup = directory + "/multi/serve/backup/" + BackupStore::workspaceKey(secondRoot);
    const auto secondBackups = QDir(secondBackup).entryList({"*.bak"}, QDir::Files);
    QFile preserved(secondBackups.isEmpty() ? QString{} : QDir(secondBackup).filePath(secondBackups.first()));
    const auto secondBytes = preserved.open(QIODevice::ReadOnly) ? preserved.readAll() : QByteArray{};
    preserved.close();
    a.kill();
    require(waitUntil([&] { return a.state() == QProcess::NotRunning; }) && launch(a, project) && b.state() == QProcess::Running,
        "projectTakeoverLeavesOtherAlive");
    require(recoveredOwnBackup && !secondBytes.isEmpty() && preserved.open(QIODevice::ReadOnly) && preserved.readAll() == secondBytes,
        "takeoverRestoresOnlyItsProjectAndLeavesOtherBackupUntouched");
    stage("takeover");

    QProcess firstWriter, secondWriter;
    const auto stateCleanup = qScopeGuard([&] { stop(firstWriter); stop(secondWriter); });
    const auto stateDir = directory + "/state-race";
    QDir().mkpath(stateDir);
    for (auto item : {qMakePair(&firstWriter, QStringLiteral("a")), qMakePair(&secondWriter, QStringLiteral("b"))}) {
        configure(*item.first, {"write-state", stateDir, item.second}, project);
        item.first->start();
    }
    require(waitUntil([&] { return QFileInfo::exists(stateDir + "/a.ready") && QFileInfo::exists(stateDir + "/b.ready"); }), "bothStateSnapshotsReady");
    put(stateDir + "/go", "go");
    require(waitUntil([&] { return firstWriter.state() == QProcess::NotRunning && secondWriter.state() == QProcess::NotRunning; }) &&
        firstWriter.exitCode() == 0 && secondWriter.exitCode() == 0, "stateWritersComplete");
    QFile file(stateDir + "/state.json");
    file.open(QIODevice::ReadOnly);
    const auto data = QJsonDocument::fromJson(file.readAll()).object();
    const auto tabs = data.value("workspace.tabs").toObject();
    require(data.value("a") == 1 && data.value("b") == 1 && tabs.value(project.toLower()).toObject().value("mark") == "a" &&
        tabs.value((stateDir + "/fixture").toLower()).toObject().value("mark") == "b" && data.value("lsp.installPromptDismissed").toArray().size() == 2,
        "differentKeysWorkspaceChildrenAndSetMerged");
    bool separateLogs = logDirectories.size() == 4 && QSet<QString>(logDirectories.begin(), logDirectories.end()).size() == 4;
    for (const auto& path : logDirectories) {
        QFile appLog(path + "/app.log"), coreLog(path + "/core.log");
        separateLogs &= !path.isEmpty() && appLog.open(QIODevice::ReadOnly) && coreLog.open(QIODevice::ReadOnly) &&
            appLog.readAll().startsWith("app:") && coreLog.readAll().contains("core:");
    }
    require(separateLogs, "realProcessLogsRemainSeparateAfterTakeover");
    stage("stateAndLogs");
    return errors;
}
QJsonObject checks(const QString& directory, const QString& project)
{
    QElapsedTimer elapsed;
    elapsed.start();
    QStringList forwardingErrors, frameErrors, ruleErrors, lifecycleErrors;
    const auto require = [](bool condition, QStringList& errors, const QString& label) {
        if (!condition)
            errors.append(label);
    };
    // 正常启动器参数观察真实门面；不创建额外工作台窗口，不添加产品测试开关。
    QJsonArray launchRequests;
    bool launchSucceeded = true;
    SingleInstance launchWindow(SingleInstance::serverName("launch-name-with-hyphens"), directory + "/launch-locks");
    auto originalLauncher = launchWindow.setProcessLauncher(
        [&](const QString& program, const QStringList& args, const QString& cwd) {
            launchRequests.append(QJsonObject{{"program", program}, {"args", QJsonArray::fromStringList(args)}, {"cwd", cwd}});
            return launchSucceeded;
        });
    QString launchMessage;
    QObject::connect(&launchWindow, &SingleInstance::message, &launchWindow, [&](const QString& message) { launchMessage = message; });
    launchWindow.openInNewWindow({});
    launchWindow.openInNewWindow(project);
    launchSucceeded = false;
    launchWindow.openInNewWindow(project);
    const QJsonArray emptyArgs{"--instance-name", "launch-name-with-hyphens", "--new-window"};
    const QJsonArray projectArgs{"--instance-name", "launch-name-with-hyphens", project};
    const auto expectedLaunch = [&](const QJsonArray& args) {
        return QJsonObject{{"program", QCoreApplication::applicationFilePath()}, {"args", args}, {"cwd", project}};
    };
    require(launchRequests == QJsonArray{expectedLaunch(emptyArgs), expectedLaunch(projectArgs), expectedLaunch(projectArgs)} &&
        launchMessage == QStringLiteral("无法启动新窗口：%1").arg(project), ruleErrors,
        "newWindowLauncherReceivesSeparatedIdentityPathAndFailure");
    launchWindow.setProcessLauncher(std::move(originalLauncher));
    DWORD protection = 0;
    auto* import = &__imp_OpenProcessToken;
    const auto originalToken = *import;
    const bool patched = VirtualProtect(import, sizeof(*import), PAGE_READWRITE, &protection);
    if (patched)
        *import = deniedToken;
    const auto failedIdentity = SingleInstance::serverName("identity-failure");
    SingleInstance failedInstance(failedIdentity, directory + "/identity-locks");
    const auto identityMessage = failedInstance.errorString();
    if (patched) {
        *import = originalToken;
        DWORD unused = 0;
        VirtualProtect(import, sizeof(*import), protection, &unused);
    }
    require(patched && failedIdentity.isEmpty() && identityMessage.contains("OpenProcessToken") &&
                identityMessage.contains("Win32 5") &&
                !QFileInfo::exists(directory + "/identity-locks"),
            forwardingErrors, "identityFailureKeepsOperationAndWin32CodeWithoutStarting");
    const auto unicode = directory + QStringLiteral("/中文 目录");
    QDir().mkpath(unicode);
    const auto path = unicode + QStringLiteral("/文件 空格.txt");
    const auto text = (QStringLiteral("首行") + QChar(10) + QStringLiteral("中文😀") + QChar(10)).toUtf8();
    require(put(path, text), forwardingErrors, "fixtureWrite");
    const auto name = SingleInstance::serverName("probe-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    SingleInstance instance(name, directory + "/locks");
    require(instance.start(project, {}, project) == SingleInstance::StartResult::Primary, forwardingErrors, "primary");
    Environment env(directory + "/normal");
    env.workspace.switchTo(project, env.documents, nullptr, Workspace::SwitchSource::Folder);
    require(env.workspace.root() == project, forwardingErrors, "realProject");
    int activations = 0, requests = 0;
    QString lastCwd;
    QStringList lastArgs;
    QObject::connect(&instance, &SingleInstance::activationRequested, &instance, [&] { ++activations; });
    QObject::connect(
        &instance, &SingleInstance::openRequested, &instance, [&](const QString& cwd, const QStringList& args) {
            ++requests;
            lastCwd = cwd;
            lastArgs = args;
            applyExternalOpen(externalOpenPath(cwd, args), env.workspace, env.documents, nullptr);
        });
    // 先确认入队并让次进程退出，再将真正的首实例设为可接线状态。
    require(send(directory, name, unicode, {QStringLiteral("文件 空格.txt")}), forwardingErrors, "secondProcessExit");
    require(requests == 0 && activations == 0 && env.documents.all().isEmpty(), forwardingErrors, "queuedBeforeReady");
    instance.setReady();
    require(waitUntil([&] { return requests == 1; }), forwardingErrors, "dispatchAfterReady");
    auto* doc = env.documents.current();
    require(doc && doc->path() == path && doc->snapshotUtf8() == text && activations == 1 &&
                env.workspace.root() == project && QDir::currentPath() == project,
            forwardingErrors, "openedExactPathAndText");
    require(send(directory, name, unicode, {QStringLiteral("文件 空格.txt")}) &&
                waitUntil([&] { return requests == 2; }) && env.documents.all().size() == 1,
            forwardingErrors, "repeatReusesTab");
    require(send(directory, name, unicode, {}) && waitUntil([&] { return requests == 3; }) &&
                env.documents.current() == doc && activations == 3,
            forwardingErrors, "emptyArgsActivateOnly");

    // Qt 编码器提供独立帧字节，不调用生产的 frame/takeFrame。
    const auto raw = [&](const QByteArray& body, const QList<int>& chunks, bool expectedAccepted) {
        QLocalSocket socket;
        socket.connectToServer(instance.serviceName());
        QByteArray received;
        const auto complete = [&] {
            received += socket.readAll();
            if (received.size() < 4)
                return false;
            QDataStream header(received);
            quint32 length = 0;
            header >> length;
            return received.size() >= qsizetype(length) + 4;
        };
        if (!waitUntil(complete))
            return false;
        const auto hello = QJsonDocument::fromJson(received.mid(4)).object();
        if (hello.value("pid").toInteger() != QCoreApplication::applicationPid())
            return false;
        received.clear();
        QByteArray bytes;
        QDataStream writer(&bytes, QIODevice::WriteOnly);
        writer << quint32(body.size());
        bytes += body;
        qsizetype position = 0;
        for (const int length : chunks) {
            socket.write(bytes.mid(position, length));
            position += length;
            if (!waitUntil([&] { return socket.bytesToWrite() == 0; }))
                return false;
            QApplication::processEvents();
        }
        socket.write(bytes.mid(position));
        if (!waitUntil(complete))
            return false;
        const auto reply = QJsonDocument::fromJson(received.mid(4)).object();
        return reply.value("accepted").toBool() == expectedAccepted &&
               (expectedAccepted || !reply.value("error").toString().isEmpty());
    };
    const auto body =
        QJsonDocument(QJsonObject{{"type", "open"}, {"workspaceKey", BackupStore::workspaceKey(project)}, {"cwd", unicode}, {"args", QJsonArray{QStringLiteral("文件 空格.txt")}}})
            .toJson(QJsonDocument::Compact);
    for (const auto& row : QList<QList<int>>{{1, 1, 2}, {4, 3, 5}, {}}) {
        const int before = requests;
        require(raw(body, row, true) && waitUntil([&] { return requests == before + 1; }) && lastCwd == unicode &&
                    lastArgs == QStringList{QStringLiteral("文件 空格.txt")},
                frameErrors, QStringLiteral("chunks:%1").arg(row.size()));
    }
    const int beforeBad = requests;
    require(raw("{not json", {}, false) && requests == beforeBad && raw(body, {}, true) &&
                waitUntil([&] { return requests == beforeBad + 1; }),
            frameErrors, "badMessageDoesNotStopServer");
    // 已连通但只发半个长度头，接收端必须按与转发端相同的三秒期限释放连接。
    QLocalSocket incomplete;
    incomplete.connectToServer(instance.serviceName());
    const bool halfConnected = waitUntil([&] { return incomplete.bytesAvailable() > 0; });
    incomplete.readAll();
    incomplete.write(QByteArray(2, '\0'));
    const bool halfClosed = waitUntil([&] { return incomplete.state() == QLocalSocket::UnconnectedState; }, 4000);
    const int beforeTimeout = requests;
    require(halfConnected && halfClosed && raw(body, {}, true) &&
                waitUntil([&] { return requests == beforeTimeout + 1; }),
            frameErrors, "incompleteFrameExpiresAndServerRemainsUsable");
    incomplete.abort();
    QMessageBox modal(QMessageBox::Question, "fixture", "pending", QMessageBox::Cancel);
    modal.setWindowModality(Qt::ApplicationModal);
    modal.show();
    const int beforeModal = requests, activated = activations;
    require(send(directory, name, unicode, {}) && activations == activated + 1 && requests == beforeModal,
            forwardingErrors, "modalActivateBeforeDispatch");
    modal.reject();
    require(waitUntil([&] { return requests == beforeModal + 1; }), forwardingErrors, "modalReleased");

    // 从无工作区的临时标签切入真实项目，取消/确认都不打开合成项目。
    Environment rules(directory + "/rules");
    rules.documents.restoreSession();
    auto* dirty = rules.documents.open(path);
    if (dirty) {
        dirty->view()->sci(SCI_ADDTEXT, 1, sptr_t("x"));
        const auto other = unicode + "/other.txt";
        const auto otherWritten = put(other, "other");
        applyExternalOpen(other, rules.workspace, rules.documents, nullptr);
        require(otherWritten &&
                    dirty->isModified() && rules.documents.current()->path() == other,
                ruleErrors, "fileDoesNotDiscard");
        require(choose(QStringLiteral("取消"),
                       [&] { applyExternalOpen(project, rules.workspace, rules.documents, nullptr); }) &&
                    rules.workspace.root().isEmpty() && dirty->isModified(),
                ruleErrors, "folderCancelKeepsDirty");
        require(choose(QStringLiteral("不保存"),
                       [&] { applyExternalOpen(project, rules.workspace, rules.documents, nullptr); }) &&
                    rules.workspace.root() == project,
                ruleErrors, "folderConfirmOpensRealProject");
        auto* same = rules.documents.open(path);
        if (same)
            same->view()->sci(SCI_ADDTEXT, 1, sptr_t("y"));
        applyExternalOpen(project.toUpper(), rules.workspace, rules.documents, nullptr);
        require(same &&
                    same->isModified() && rules.documents.current() == same,
                ruleErrors, "sameRootCaseInsensitive");
    } else
        ruleErrors << "initialDocument";
    require(externalOpenPath(unicode, {"ignored", "other.txt"}) == unicode + "/other.txt" &&
                externalOpenPath(unicode, {"other.txt", "--option"}).isEmpty() &&
                externalOpenPath(unicode, {}).isEmpty(),
            ruleErrors, "lastArgumentOnly");

    // 模拟首实例已关闭管道、收尾仍持锁：次实例在同一次start内等待锁释放后接管。
    const auto closingDirectory = directory + "/closing-locks";
    QDir().mkpath(closingDirectory);
    const auto closingName = name + "-closing";
    QLockFile closingLock(closingDirectory + '/' + closingName + "-w" + BackupStore::workspaceKey({}) + ".lock");
    const bool locked = closingLock.tryLock(0);
    QTimer::singleShot(75, qApp, [&] { closingLock.unlock(); });
    SingleInstance successor(closingName, closingDirectory);
    require(locked && successor.start(project, {}) == SingleInstance::StartResult::Primary, lifecycleErrors,
            "closingPipeReleasedThenLockTakeover");

    QProcess first, second, replacement, separate;
    bool firstFinished = false, secondFinished = false;
    QObject::connect(&first, &QProcess::finished, &first, [&](int, QProcess::ExitStatus) { firstFinished = true; });
    QObject::connect(&second, &QProcess::finished, &second, [&](int, QProcess::ExitStatus) { secondFinished = true; });
    const auto cleanup = qScopeGuard([&] {
        for (auto* child : {&first, &second, &replacement, &separate})
            stop(*child);
    });
    const auto raceArgs = QStringList{"serve", directory + "/race", name + "-race", project};
    configure(first, raceArgs, project);
    configure(second, raceArgs, project);
    first.start();
    second.start();
    QByteArray firstOutput, secondOutput;
    require(waitUntil([&] {
                firstOutput += first.readAllStandardOutput();
                secondOutput += second.readAllStandardOutput();
                return (firstOutput.contains("primary") && secondFinished) ||
                       (secondOutput.contains("primary") && firstFinished);
            }),
            lifecycleErrors, "raceFinished");
    firstOutput += first.readAllStandardOutput();
    secondOutput += second.readAllStandardOutput();
    QProcess* primary = firstOutput.contains("primary") ? &first : &second;
    QProcess* secondary = primary == &first ? &second : &first;
    const auto secondaryOutput = primary == &first ? secondOutput : firstOutput;
    const auto secondaryError = QString::fromUtf8(secondary->readAllStandardError());
    const auto secondaryExit = secondary->exitCode();
    const auto secondaryStatus = int(secondary->exitStatus());
    require(primary->state() == QProcess::Running && secondary->exitCode() == 0 &&
                secondaryOutput.contains("forwarded"),
            lifecycleErrors, "exactlyOnePrimary");
    primary->kill();
    require(waitUntil([&] { return primary->state() == QProcess::NotRunning; }) &&
                primary->exitStatus() == QProcess::CrashExit,
            lifecycleErrors, "realKill");
    configure(replacement, raceArgs, project);
    replacement.start();
    QByteArray replacementOutput;
    require(waitUntil([&] {
                replacementOutput += replacement.readAllStandardOutput();
                return replacementOutput.contains("primary");
            }),
            lifecycleErrors, "staleLockRecovered");
    configure(separate, {"serve", directory + "/other-lock", name + "-other", project}, project);
    separate.start();
    QByteArray separateOutput;
    require(waitUntil([&] {
                separateOutput += separate.readAllStandardOutput();
                return separateOutput.contains("primary");
            }),
            lifecycleErrors, "independentName");
    lifecycleErrors.append(multiWindowChecks(directory, project));
    // 保存确认期间真正的次进程已获ACK；关闭窗口必须给出继续打开/明确退出的选择。
    // 明确退出会结束应用主循环，所以本组放最后，不在quit后再启动嵌套等待。
    {
        QWidget closingWindow;
        instance.watchWindow(&closingWindow);
        closingWindow.show();
        put(unicode + "/other.txt", "other");
        const auto resumed =
            QObject::connect(&instance, &SingleInstance::activationRequested, &closingWindow, &QWidget::show);
        QMessageBox saveConfirmation(QMessageBox::Question, "fixture", "save", QMessageBox::Cancel, &closingWindow);
        saveConfirmation.show();
        const int beforeExit = requests;
        const bool exitQueued = send(directory, name, unicode, {QStringLiteral("文件 空格.txt")});
        saveConfirmation.hide();
        bool sawFirst = false, sawAdded = false, continued = false;
        QTimer::singleShot(0, qApp, [&] {
            auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!dialog)
                return;
            sawFirst = dialog->detailedText().contains(path) && requests == beforeExit;
            const bool accepted = send(directory, name, unicode, {"other.txt"});
            sawAdded = accepted && dialog->detailedText().contains(unicode + "/other.txt") && requests == beforeExit;
            for (auto* button : dialog->buttons())
                if (dialog->buttonRole(button) == QMessageBox::ActionRole)
                    button->click();
            dialog->grab().save(directory + "/pending-open-dialog.png");
            for (auto* button : dialog->buttons())
                if (button->text() == QStringLiteral("继续打开")) {
                    continued = true;
                    button->click();
                }
        });
        QTimer deadline;
        deadline.setSingleShot(true);
        QObject::connect(&deadline, &QTimer::timeout, &closingWindow, [&] {
            if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                qWarning() << "退出队列提示超时" << dialog->text();
                dialog->reject();
            }
        });
        deadline.start(1000);
        closingWindow.close();
        deadline.stop();
        QApplication::processEvents();
        const bool openedAfterContinue = waitUntil([&] { return requests == beforeExit + 2; });
        const bool resumedVisible = closingWindow.isVisible();
        saveConfirmation.show();
        const int beforeExplicitQuit = requests;
        const bool quitQueued = send(directory, name, unicode, {QStringLiteral("文件 空格.txt")});
        saveConfirmation.hide();
        bool explicitlyQuit = false;
        QTimer::singleShot(0, qApp, [&] {
            auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!dialog)
                return;
            for (auto* button : dialog->buttons())
                if (button->text() == QStringLiteral("仍然退出")) {
                    explicitlyQuit = dialog->detailedText().contains(path);
                    button->click();
                }
        });
        deadline.start(1000);
        closingWindow.close();
        deadline.stop();
        QApplication::processEvents();
        qInfo() << "退出队列检查" << exitQueued << sawFirst << sawAdded << continued << resumedVisible
                << openedAfterContinue << quitQueued << explicitlyQuit << closingWindow.isVisible() << beforeExit
                << beforeExplicitQuit << requests;
        require(exitQueued && sawFirst && sawAdded && continued && resumedVisible && openedAfterContinue &&
                    quitQueued && explicitlyQuit && !closingWindow.isVisible() && requests == beforeExplicitQuit,
                forwardingErrors, "acknowledgedRequestsSurviveExitConfirmation");
        QObject::disconnect(resumed);
    }

    return {{"forwarding", forwardingErrors.isEmpty()},
            {"frames", frameErrors.isEmpty()},
            {"rules", ruleErrors.isEmpty()},
            {"lifecycle", lifecycleErrors.isEmpty()},
            {"forwardingErrors", QJsonArray::fromStringList(forwardingErrors)},
            {"frameErrors", QJsonArray::fromStringList(frameErrors)},
            {"ruleErrors", QJsonArray::fromStringList(ruleErrors)},
            {"lifecycleErrors", QJsonArray::fromStringList(lifecycleErrors)},
            {"seconds", elapsed.elapsed() / 1000.0},
            {"project", project},
            {"primaryPid", qint64(QCoreApplication::applicationPid())},
            {"raceOutput", QJsonArray{QString::fromUtf8(firstOutput), QString::fromUtf8(secondOutput)}},
            {"secondaryError", secondaryError},
            {"secondaryExit", secondaryExit},
            {"secondaryStatus", secondaryStatus}};
}
} // namespace
int main(int argc, char** argv)
{
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setApplicationName("Kestrel-single-instance-probe");
    app.setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);
    const auto args = app.arguments();
    Q_ASSERT(args.size() >= 4);
    const auto mode = args.at(1), directory = QDir::fromNativeSeparators(args.at(2));
    if (mode == "write-state") {
        Session session(directory + "/state.json");
        const auto key = args.at(3);
        put(directory + '/' + key + ".ready", "ready");
        if (!waitUntil([&] { return QFileInfo::exists(directory + "/go"); })) return 1;
        session.setValue(key, 1);
        session.setWorkspaceValue("workspace.tabs", key == "a" ? QDir::currentPath() : directory + "/fixture", QJsonObject{{"mark", key}});
        session.addToSet("lsp.installPromptDismissed", key);
        bool done = false;
        QString error;
        session.whenIdle([&](const QString& value) { error = value; done = true; });
        return waitUntil([&] { return done; }) && error.isEmpty() ? 0 : 1;
    }
    if (mode == "checks") {
        // lastWindowClosed只在应用主循环运行期间交付，检查也走真实的窗口生命周期。
        QTimer::singleShot(0, &app, [&] {
            const auto result = checks(directory, QDir::fromNativeSeparators(args.at(3)));
            output(result);
            app.exit(result.value("forwarding").toBool() && result.value("frames").toBool() &&
                             result.value("rules").toBool() && result.value("lifecycle").toBool()
                         ? 0
                         : 1);
        });
        return app.exec();
    }
    SingleInstance instance(args.at(3), directory + "/locks");
    const auto result = instance.start(QDir::currentPath(), mode == "send" ? args.mid(4) : QStringList{args.at(4)});
    if (result == SingleInstance::StartResult::Failed) {
        output({{"role", "failed"}, {"reason", instance.errorString()}});
        return 1;
    }
    if (result == SingleInstance::StartResult::Forwarded) {
        output({{"role", "forwarded"}});
        return 0;
    }
    Q_ASSERT(mode == "serve");
    Environment env(directory + "/serve");
    env.workspace.switchTo(args.at(4), env.documents, nullptr, Workspace::SwitchSource::Folder);
    if (env.workspace.root() != QDir::cleanPath(QDir::fromNativeSeparators(args.at(4)))) {
        output({{"role", "failed"}, {"reason", "workspaceOpen"}, {"path", args.at(4)}});
        return 1;
    }
    const auto backupPath = directory + "/backup-source-" + BackupStore::workspaceKey(instance.root()) + ".txt";
    Document* recovered = nullptr;
    for (auto* document : env.documents.all())
        if (document->path() == backupPath) recovered = document;
    if (recovered) env.documents.setCurrent(recovered);
    const auto expected = "backup:" + instance.root().toUtf8();
    const auto restoredDocuments = env.documents.all();
    // 路由检查可能已保存其他干净标签；只约束恢复的未保存内容，不排斥正常会话标签。
    const bool recoveredOwnBackup = recovered && recovered->isModified() && recovered->snapshotUtf8() == expected &&
        std::count_if(restoredDocuments.cbegin(), restoredDocuments.cend(), [](Document* document) { return document->isModified(); }) == 1;
    if (!recovered) {
        if (!QFileInfo::exists(backupPath)) put(backupPath, "base");
        auto* document = env.documents.open(backupPath);
        if (!document) return 1;
        document->view()->sci(SCI_SETTEXT, 0, sptr_t(expected.constData()));
        env.documents.keepMine(document);
        env.documents.findChild<BackupStore*>()->finish();
    }
    QObject::connect(&instance, &SingleInstance::openRequested, &instance,
                     [&](const QString& cwd, const QStringList& request) {
                         applyExternalOpen(externalOpenPath(cwd, request), env.workspace, env.documents, nullptr);
                         output({{"event", "received"}, {"root", instance.root()}});
                     });
    ProcessLogs logs(directory + "/logs");
    if (!logs.error().isEmpty() || !put(logs.directory() + "/app.log", "app:" + instance.root().toUtf8())) return 1;
    CoreBridge bridge(logs.directory(), env.settings, args.at(3));
    QFile coreLog(logs.directory() + "/core.log");
    if (!coreLog.open(QIODevice::Append) || coreLog.write("core:" + instance.root().toUtf8()) < 0) return 1;
    coreLog.close();
    logs.prune();
    if (args.size() >= 7) {
        auto config = env.settings.value("lsp").toObject();
        config.insert("instanceKey", bridge.instanceKey());
        config.insert("workspaceKey", BackupStore::workspaceKey(instance.root()));
        const auto marker = directory + "/java-" + BackupStore::workspaceKey(instance.root()) + ".json";
        config.insert("java", QJsonObject{{"command", QJsonArray{QStandardPaths::findExecutable("python.exe"), args.at(5), "${dataDir}", marker}},
            {"commandExplicit", true}, {"roots", QJsonArray{"Probe.java"}}});
        bool ready = false;
        const auto readyConnection = QObject::connect(&bridge, &CoreBridge::lspStatus, &bridge, [&](quint64, const QJsonObject& status) {
            if (status.value("language") == "java" && status.value("state") == "ready") ready = true;
        });
        bridge.core().lsp_configure(1, instance.root().toStdString(), QJsonDocument(config).toJson(QJsonDocument::Compact).toStdString(), false);
        const auto javaFile = args.at(6) + "/Probe.java";
        const QByteArray source("class Probe {}\n");
        bridge.core().text_seed(1, 1, {reinterpret_cast<const uint8_t*>(source.constData()), size_t(source.size())});
        bridge.core().lsp_open(1, 1, 1, javaFile.toStdString(), "java");
        const bool initialized = waitUntil([&] { return ready; });
        QObject::disconnect(readyConnection);
        if (!initialized) return 1;
        QObject::connect(&bridge, &CoreBridge::lspSessionClosed, &bridge, [&](quint64) { output({{"event", "javaClosed"}}); });
        QObject::disconnect(&instance, &SingleInstance::openRequested, &instance, nullptr);
        QObject::connect(&instance, &SingleInstance::openRequested, &instance,
            [&](const QString& cwd, const QStringList& request) {
                const auto path = externalOpenPath(cwd, request);
                if (path.endsWith("/__close_java_fixture__.txt")) bridge.core().lsp_close_session(1);
                else applyExternalOpen(path, env.workspace, env.documents, nullptr);
                output({{"event", "received"}, {"root", instance.root()}});
            });
    }
    instance.setReady();
    output({{"role", "primary"}, {"pid", qint64(QCoreApplication::applicationPid())}, {"logDirectory", logs.directory()},
        {"recoveredOwnBackup", recoveredOwnBackup}});
    QTimer::singleShot(15000, &app, &QCoreApplication::quit);
    return app.exec();
}
