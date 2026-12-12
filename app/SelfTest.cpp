#include "SelfTest.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QFocusEvent>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QGlyphRun>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSet>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTextCodec>
#include <QTextLayout>
#include <QTimer>
#include <QToolButton>
#include <QTreeView>
#include <QWheelEvent>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <qt_windows.h>
#include <source_location>
#include <thread>
#include <tlhelp32.h>
#include <tuple>

#include <ILexer.h>
#include <Lexilla.h>
#include <Scintilla.h>

#include "core/AppContext.h"
#include "core/BackupStore.h"
#include "core/Commands.h"
#include "core/CoreBridge.h"
#include "core/FileEvents.h"
#include "core/Git.h"
#include "core/Lsp.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Tasks.h"
#include "core/Workspace.h"
#include "editor/CompletionPopup.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "editor/HoverPopup.h"
#include "panels/FileTreePanel.h"
#include "panels/GitPanel.h"
#include "panels/ProblemsPanel.h"
#include "panels/SearchPanel.h"
#include "panels/TerminalLinks.h"
#include "panels/TerminalView.h"
#include "shell/Breadcrumb.h"
#include "shell/CommandPalette.h"
#include "shell/FindBar.h"
#include "shell/LspInstallToast.h"
#include "shell/MainWindow.h"
#include "shell/SettingsOverlay.h"
#include "shell/Sidebar.h"
#include "shell/StatusBar.h"
#include "shell/TabBar.h"
#include "shell/ThemeMenu.h"
#include "shell/TitleBar.h"
#include "shell/WelcomePage.h"
#include "theme/ThemeApplier.h"
#include "theme/ThemeManager.h"

namespace kestrel {

namespace {

constexpr quint64 kEventCount = 100'000;
constexpr int kTimeoutMs = 15'000;

// 一项检查对应一条验收标准；循环类检查合成一项，失败信息里列出具体对象。
struct State {
    int failures = 0;
    quint64 expected = 0;
    QElapsedTimer timer;
    QElapsedTimer checkTimer;
    QElapsedTimer totalTimer;
    QJsonArray results; // 子进程复用相同检查，父进程按原检查逐条汇总。

    State()
    {
        checkTimer.start();
        totalTimer.start();
    }

    void check(bool ok, const QString& what)
    {
        const auto elapsed = checkTimer.restart();
        qInfo().noquote() << (ok ? "[PASS]" : "[FAIL]") << what << QStringLiteral("[%1 ms]").arg(elapsed);
        failures += ok ? 0 : 1;
        results.append(QJsonObject{{"ok", ok}, {"what", what}, {"ms", elapsed}});
    }
};

// 轮询可观察结果直到满足或超时，不用固定 sleep；等待期间 Qt 照常绘制并接收 Hub 事件。
bool waitUntil(const std::function<bool()>& ready, int timeoutMs = 15000,
               const std::source_location& caller = std::source_location::current())
{
    QElapsedTimer t;
    t.start();
    while (!ready()) {
        if (t.elapsed() > timeoutMs) {
            qWarning() << "自检等待超时" << caller.file_name() << caller.line() << timeoutMs;
            return false;
        }
        QEventLoop loop;
        // 真实子进程/Hub 经常在数毫秒内完成；1 ms 精确轮询减少每个阶段尾部的空等。
        QTimer::singleShot(1, Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}

// 夹具也经统一入口切换，等完成信号再使用根和标签，不绕过异步回收。
Workspace::SwitchOutcome switchWorkspace(Workspace& workspace, Documents& documents, const QString& path,
                                        const std::source_location& caller = std::source_location::current())
{
    bool done = false;
    auto outcome = Workspace::SwitchOutcome::Failed;
    const auto connection = QObject::connect(&workspace, &Workspace::switchFinished, &workspace,
        [&](Workspace::SwitchOutcome result, const QString&) { outcome = result; done = true; });
    workspace.switchTo(path, documents, nullptr, Workspace::SwitchSource::Folder);
    const bool completed = waitUntil([&] { return done; }, kTimeoutMs, caller);
    QObject::disconnect(connection);
    return completed ? outcome : Workspace::SwitchOutcome::Failed;
}

// 会话值只在落盘后发布；夹具按真实提交完成继续，不依赖一次事件循环碰巧刷新。
bool sessionIdle(Session& session)
{
    bool done = false;
    QString error;
    session.whenIdle([&](const QString& value) {
        error = value;
        done = true;
    });
    const bool completed = waitUntil([&] { return done; });
    if (!completed || !error.isEmpty())
        qWarning().noquote() << "自检状态提交未完成：" << error;
    return completed && error.isEmpty();
}

void writeFile(QFile& f, const QByteArray& bytes)
{
    f.open(QIODevice::WriteOnly);
    f.write(bytes);
    f.close();
}

QByteArray readFile(const QString& path)
{
    QFile f(path);
    f.open(QIODevice::ReadOnly);
    return f.readAll();
}

// 与其他自检重叠等待真实后台 I/O；只共享只读项目，所有可写夹具均在独立临时目录。
struct RecoveryRun {
    QTemporaryDir directory;
    QProcess logic, writer, reader;
    bool committed = false, readerStarted = false;
    QByteArray writerOutput;

    RecoveryRun()
    {
        if (!directory.isValid())
            return;
        const auto logicDir = directory.filePath("logic"), crashDir = directory.filePath("crash");
        QDir().mkpath(logicDir);
        QDir().mkpath(crashDir);
        QFile original(crashDir + "/original.txt");
        writeFile(original, QByteArray::fromHex("fffe62006100730065000d000a00"));
        const auto executable = QCoreApplication::applicationDirPath() + "/kestrel-recovery-probe.exe";
        for (auto* process : {&logic, &writer, &reader}) {
            process->setProgram(executable);
            process->setCreateProcessArgumentsModifier(
                [](QProcess::CreateProcessArguments* args) { args->flags |= CREATE_NO_WINDOW; });
        }
        // 本组只验文档/存储，使用 Qt 标准离屏参数，避免子进程确认框干扰主窗口的焦点检查。
        logic.setArguments({"-platform", "offscreen", "checks", logicDir, QDir::currentPath()});
        writer.setArguments({"-platform", "offscreen", "write", crashDir, QDir::currentPath()});
        reader.setArguments({"-platform", "offscreen", "read", crashDir, QDir::currentPath()});
        QObject::connect(&writer, &QProcess::readyReadStandardOutput, &writer, [this] {
            writerOutput += writer.readAllStandardOutput();
            const auto frameEnd = writerOutput.indexOf('\n');
            if (!committed && frameEnd >= 0) {
                // 多次写入通知可能合并到一次readyRead；按首个完整JSON行确认，不能把整段流当一个文档。
                committed =
                    QJsonDocument::fromJson(writerOutput.left(frameEnd).trimmed()).object().value("stage") == "written";
                if (committed)
                    writer.kill(); // 真正结束进程，不运行产品的退出/析构路径。
            }
        });
        QObject::connect(&writer, &QProcess::finished, &writer, [this](int, QProcess::ExitStatus) {
            if (committed) {
                readerStarted = true;
                reader.start();
            }
        });
        logic.start();
        writer.start();
    }

    void check(State* st)
    {
        const bool ended = waitUntil([this] {
            return logic.state() == QProcess::NotRunning && writer.state() == QProcess::NotRunning &&
                   reader.state() == QProcess::NotRunning && (readerStarted || !committed);
        });
        if (!ended)
            qWarning() << "恢复子进程状态 logic/writer/reader/committed/readerStarted" << logic.state()
                       << writer.state() << reader.state() << committed << readerStarted << writerOutput
                       << logic.errorString() << writer.errorString() << reader.errorString();
        const auto report = QJsonDocument::fromJson(logic.readAllStandardOutput().trimmed()).object();
        for (const auto& row : {QPair{"table", "崩溃备份：元数据/原样UTF-8/空文本/10MiB边界及只读资格"},
                                QPair{"lifecycle", "崩溃备份：保存/重载/取消/放弃/关闭与有序清理"},
                                QPair{"external", "崩溃备份：基线变化提示一次、keepMine与删除文件恢复"}})
            st->check(ended && logic.exitCode() == 0 && report.value(row.first).toBool(),
                      QString::fromUtf8(row.second) +
                          QString::fromUtf8(QJsonDocument(report).toJson(QJsonDocument::Compact)));
        const auto restored = QJsonDocument::fromJson(reader.readAllStandardOutput().trimmed()).object();
        const bool restoredAfterKill = ended && committed && readerStarted && writer.exitStatus() == QProcess::CrashExit &&
                      reader.exitCode() == 0 && restored.value("ok").toBool();
        if (!restoredAfterKill)
            qWarning() << "恢复夹具提交/读取" << ended << committed << readerStarted << writer.exitStatus()
                       << writer.exitCode() << reader.exitStatus() << reader.exitCode() << writerOutput << restored;
        st->check(restoredAfterKill,
                  "崩溃恢复：真实子进程强杀后新进程恢复完整已提交快照，未提交尾部不冒充恢复");
        if (!ended)
            for (auto* process : {&logic, &writer, &reader})
                if (process->state() != QProcess::NotRunning) {
                    process->kill();
                    process->waitForFinished(15000);
                }
        if (logic.exitCode() || !report.value("table").toBool() || !restored.value("ok").toBool())
            qWarning().noquote() << "恢复夹具 stderr:" << logic.readAllStandardError() << writer.readAllStandardError()
                                 << reader.readAllStandardError();
    }
};

// 单实例夹具链接生产对象；与其他检查重叠等待，服务名和可写目录均为本轮独立实例。
struct SingleInstanceRun {
    QTemporaryDir directory;
    QProcess process;

    SingleInstanceRun()
    {
        if (!directory.isValid())
            return;
        process.setProgram(QCoreApplication::applicationDirPath() + "/kestrel-single-instance-probe.exe");
        process.setArguments({"-platform", "offscreen", "checks", directory.path(), QDir::currentPath()});
        process.setCreateProcessArgumentsModifier(
            [](QProcess::CreateProcessArguments* args) { args->flags |= CREATE_NO_WINDOW; });
        process.start();
    }

    void check(State* st)
    {
        const bool ended = waitUntil([this] { return process.state() == QProcess::NotRunning; });
        const auto report = QJsonDocument::fromJson(process.readAllStandardOutput().trimmed()).object();
        for (const auto& row :
             {QPair{"forwarding", "单实例：真实次进程转发/退出、就绪排队、中文相对路径及模态框串行交付"},
              QPair{"frames", "单实例：分段头/正文/整帧与坏消息不停止服务"},
              QPair{"rules", "外部打开：文件不丢修改、目录取消/确认、同根与末尾参数规则"},
              QPair{"lifecycle", "单实例：真实启动竞争、强杀后接管与隔离名称"}})
            st->check(directory.isValid() && ended && process.exitStatus() == QProcess::NormalExit &&
                          report.value(row.first).toBool(),
                      QString::fromUtf8(row.second) +
                          QString::fromUtf8(QJsonDocument(report).toJson(QJsonDocument::Compact)));
        if (!ended) {
            process.kill();
            process.waitForFinished(15000);
        }
        if (!ended || process.exitCode())
            qWarning().noquote() << "单实例夹具 stderr:" << process.readAllStandardError();
    }
};

// LSP拥有独立会话/设置/可写夹具，与主窗口检查只共享只读工作区和产品对象。
struct LspRun {
    QProcess process;

    LspRun()
    {
        process.setProgram(QCoreApplication::applicationDirPath() + "/kestrel-lsp-probe.exe");
        process.setArguments({"-platform", "offscreen", QDir::currentPath()});
        process.setCreateProcessArgumentsModifier(
            [](QProcess::CreateProcessArguments* args) { args->flags |= CREATE_NO_WINDOW; });
        process.start();
    }

    void check(State* st)
    {
        const bool ended = waitUntil([this] { return process.state() == QProcess::NotRunning; });
        const auto report = QJsonDocument::fromJson(process.readAllStandardOutput().trimmed()).object();
        const auto checks = report.value("checks").toArray();
        if (ended && process.exitStatus() == QProcess::NormalExit && checks.size() == 8 &&
            process.exitCode() == report.value("failures").toInt(-1)) {
            for (const auto& value : checks) {
                const auto row = value.toObject();
                st->check(row.value("ok").toBool(),
                          row.value("what").toString() +
                              QStringLiteral("（独立进程 %1 ms）").arg(row.value("ms").toInteger()));
            }
        } else {
            st->check(false, "后台功能子进程未完整执行八项检查：" + QString::fromUtf8(QJsonDocument(report).toJson()));
        }
        const auto logPath = QDir::currentPath() + "/.codex/lsp-selftest.log";
        QFile log(logPath);
        if (log.open(QIODevice::WriteOnly))
            log.write(process.readAllStandardError());
        qInfo() << "LSP子进程 exit/ms/log" << process.exitCode() << report.value("ms").toInteger() << logPath;
        if (!ended) {
            process.kill();
            process.waitForFinished(kTimeoutMs);
        }
    }
};

// 用真实产品入口补验参数解析与早退出；锁名称沿用 dev.ps1 的独立正常命名空间。
void checkExternalOpenEntry(State* st, const AppContext& context, MainWindow& window)
{
    const auto args = QCoreApplication::arguments();
    const int option = args.indexOf("--instance-name");
    QTemporaryDir directory;
    if (option < 0 || option + 1 == args.size() || !directory.isValid()) {
        st->check(false, "单实例产品入口：需要正常 --instance-name 和有效临时目录");
        return;
    }
    const auto cwd = QDir::currentPath();
    const auto logPath = context.bridge.logDirectory() + "/app.log";
    const auto originalLog = readFile(logPath);
    const auto normalGeometry = window.normalGeometry();
    const auto originalState = window.windowState();
    QStringList errors;
    const auto identity = SingleInstance::serverName(args.at(option + 1));
    const auto service = identity + "-w" + BackupStore::workspaceKey(QDir::currentPath());
    const auto testLock =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/instances/" + service + ".lock";
    const auto realLock = qEnvironmentVariable("LOCALAPPDATA") + "/Kestrel/instances/" + service + ".lock";
    if (!QFileInfo::exists(testLock) || QFileInfo::exists(realLock))
        errors << "instanceLockMustUseQtTestDirectory";
    const auto send = [&](const QStringList& paths) {
        QProcess process;
        process.setProgram(QCoreApplication::applicationFilePath());
        process.setArguments(QStringList{"--self-test", "--instance-name", args.at(option + 1)} + paths);
        process.setWorkingDirectory(directory.path());
        process.setCreateProcessArgumentsModifier(
            [](QProcess::CreateProcessArguments* native) { native->flags |= CREATE_NO_WINDOW; });
        process.start();
        const bool ended = waitUntil([&] { return process.state() == QProcess::NotRunning; }, 5000);
        if (!ended) {
            process.kill();
            process.waitForFinished(5000);
        }
        return ended && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    };
    QList<Document*> opened;
    for (const bool maximized : {false, true}) {
        const auto name = maximized ? QStringLiteral("最大化 文件.txt") : QStringLiteral("普通 中文.txt");
        QFile file(directory.filePath(name));
        const auto text = QStringLiteral("外部打开😀").toUtf8();
        writeFile(file, text);
        if (maximized)
            window.showMaximized();
        else
            window.showNormal();
        const bool initial = waitUntil([&] { return window.isMaximized() == maximized; }, 1000);
        window.showMinimized();
        const bool minimized = waitUntil([&] { return window.isMinimized(); }, 1000);
        const bool sent =
            send(maximized ? QStringList{"ignored.txt", name} : QStringList{"ignored.txt", name, "-style", "fusion"});
        const bool applied = waitUntil(
            [&] {
                auto* doc = context.documents.current();
                return doc && doc->path() == file.fileName() && doc->snapshotUtf8() == text && !window.isMinimized();
            },
            3000);
        if (!initial || !minimized || !sent || !applied || window.isMaximized() != maximized)
            errors << name;
        if (applied)
            opened.append(context.documents.current());
    }
    auto* before = context.documents.current();
    QMessageBox modal(QMessageBox::Question, "fixture", "pending", QMessageBox::Cancel, &window);
    modal.setWindowModality(Qt::ApplicationModal);
    modal.show();
    const bool modalReady = waitUntil([&] { return QApplication::activeModalWidget() == &modal; }, 1000);
    QFile queued(directory.filePath(QStringLiteral("模态之后.txt")));
    writeFile(queued, "queued");
    const bool queuedSent = send({QFileInfo(queued.fileName()).fileName()});
    const bool held = context.documents.current() == before && QApplication::activeModalWidget() == &modal;
    modal.reject();
    const bool drained = waitUntil(
        [&] {
            auto* doc = context.documents.current();
            return doc && doc->path() == queued.fileName() && doc->snapshotUtf8() == "queued";
        },
        3000);
    if (!modalReady || !queuedSent || !held || !drained)
        errors << "modalQueue";
    if (drained)
        opened.append(context.documents.current());
    const bool activateOnly = send({}) && context.documents.current() == (drained ? opened.last() : before);
    const bool logRetained = !originalLog.isEmpty() && readFile(logPath).startsWith(originalLog);
    if (!activateOnly || !logRetained || QDir::currentPath() != cwd)
        errors << "earlyExit/log/cwd";
    for (auto* doc : opened)
        context.documents.close(doc);
    window.setWindowState(originalState);
    if (!(originalState & Qt::WindowMaximized))
        window.setGeometry(normalGeometry);
    st->check(errors.isEmpty(),
              "单实例产品入口：真实kestrel转发/早退出、日志不覆盖、末尾路径、普通/最大化恢复及模态队列 " +
                  errors.join(','));
}

void checkThemes(State* st, ThemeManager& themes, Session& session)
{
    QStringList bad = themes.loadErrors();
    for (const Theme& t : themes.themes()) {
        QStringList unresolved;
        theme::buildStyleSheet(t, &unresolved);
        if (!unresolved.isEmpty())
            bad << t.name + ":" + unresolved.join(',');
    }
    st->check(themes.themes().size() == 10 && bad.isEmpty() && themes.current().id == "builtin:shadcn-zinc",
              QStringLiteral("10 套内置主题编译、样式表无残留令牌、首启默认 Everforest %1").arg(bad.join("; ")));

    QTemporaryDir tmp;
    QFile f(tmp.filePath("selftest-light.json"));
    writeFile(f, R"({
        // VS Code 主题允许注释和尾逗号
        "name": "Self Test Light",
        "type": "light",
        "colors": {"editor.background": "#fafafa", "editor.foreground": "#222222",},
        "tokenColors": [{"scope": "keyword", "settings": {"foreground": "#aa00aa"}}],
    })");
    const QString error = themes.importFile(f.fileName());
    const Theme& imported = themes.current();
    st->check(error.isEmpty() && imported.id == "user:selftest-light" && !imported.dark &&
                  imported.color("syn-keyword") == QColor("#aa00aa") &&
                  QFileInfo::exists(ThemeManager::userThemeDir() + "/selftest-light.json"),
              QStringLiteral("导入 JSONC 主题：复制到用户目录并切换 %1").arg(error));

    // 连续明暗切换与轮换不等待中间 Session 落盘，验证 ThemeManager 不从未提交快照猜测最近主题。
    themes.toggleLightDark();
    const QString dark = themes.current().id;
    themes.toggleLightDark();
    const QString light = themes.current().id;
    themes.cycle();
    const bool committed = sessionIdle(session);
    st->check(
        committed && dark == "builtin:shadcn-zinc" && light == "user:selftest-light" && themes.current().id != light &&
            session.value(QStringLiteral("theme.current")).toString() == themes.current().id &&
            session.value(QStringLiteral("theme.lastDark")).toString() == QStringLiteral("builtin:shadcn-zinc") &&
            session.value(themes.current().dark ? QStringLiteral("theme.lastDark") : QStringLiteral("theme.lastLight"))
                    .toString() == themes.current().id,
        QStringLiteral("明暗切换回到各自最近的主题、轮换：%1 → %2 → %3").arg(dark, light, themes.current().id));

    Session reread(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/state.json");
    ThemeManager restored(reread);
    restored.load();
    st->check(restored.current().id == themes.current().id,
              QStringLiteral("重启后从 state.json 恢复主题 %1").arg(restored.current().id));
}

QString frameText(const TermFrame& frame)
{
    QString text;
    for (size_t i = 0; i < frame.cells.size(); ++i) {
        const auto& cell = frame.cells[i];
        if (!(cell.flags & (64 | 1024))) { // 宽字符占位格
            const char32_t ch = cell.ch;
            text += QString::fromUcs4(&ch, 1);
        }
        if ((i + 1) % frame.cols == 0)
            text += '\n';
    }
    return text;
}

bool taskProbeProcessActive()
{
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return true;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool active = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ParentProcessID != GetCurrentProcessId())
                continue;
            const auto name = QString::fromWCharArray(entry.szExeFile).toCaseFolded();
            if (name == QStringLiteral("cargo.exe") || name == QStringLiteral("rustc.exe") ||
                name == QStringLiteral("cmake.exe") || name == QStringLiteral("ctest.exe") ||
                name == QStringLiteral("vswhere.exe") || name == QStringLiteral("python.exe") ||
                name == QStringLiteral("java.exe") || name == QStringLiteral("cmd.exe")) {
                active = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return active;
}

// R1只增加一项真实组合检查，配置文件和父子进程夹具均在临时目录。
void checkTasks(State* st, const AppContext& context)
{
    QElapsedTimer time;
    time.start();
    QStringList errors;
    const bool noStartupTaskProbe = !taskProbeProcessActive();
    QJsonArray projectItems;
    bool projectListed = false;
    const auto projectConnection =
        QObject::connect(&context.tasks, &Tasks::listChanged, &context.tasks, [&](quint64, const QJsonArray& items) {
            projectItems = items;
            projectListed = true;
        });
    context.tasks.setCurrentFile(QDir::current().filePath("core/src/lib.rs"));
    context.tasks.refresh();
    if (!waitUntil([&] { return projectListed; }))
        errors << "projectList";
    if (!noStartupTaskProbe || taskProbeProcessActive())
        errors << "startupOrIdleTaskProbe";
    const bool nestedCargo = std::any_of(projectItems.begin(), projectItems.end(), [&](const QJsonValue& value) {
        const auto task = value.toObject();
        return task.value("id").toString().startsWith("auto:rust:core:check:") &&
               task.value("command").toArray().contains(QDir::current().filePath("core/Cargo.toml"));
    });
    if (!nestedCargo)
        errors << "nestedCargo";
    // 本项目手写preset为两配置两构建；此检查也覆盖普通PATH下VsDevCmd的真实调用。
    const auto cmakeTasks = std::count_if(projectItems.begin(), projectItems.end(), [](const QJsonValue& value) {
        const auto task = value.toObject();
        return task.value("id").toString().startsWith("auto:cmake:") && task.value("enabled").toBool() &&
               !task.value("env").toObject().value("INCLUDE").toString().isEmpty();
    });
    if (cmakeTasks != 4)
        errors << "cmakePresets/MsvcEnvironment";
    QObject::disconnect(projectConnection);

    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        st->check(false, "R1任务：QTemporaryDir无效");
        return;
    }
    {
        const QString requeryRoot = tmp.filePath(QStringLiteral("requery"));
        const QString requeryBin = QDir(requeryRoot).filePath(QStringLiteral("bin"));
        QDir().mkpath(requeryBin);
        QDir().mkpath(QDir(requeryRoot).filePath(QStringLiteral(".kestrel")));
        const QString firstFile = QDir(requeryRoot).filePath(QStringLiteral("first.rs"));
        const QString secondFile = QDir(requeryRoot).filePath(QStringLiteral("second.rs"));
        const QString renamedFile = QDir(requeryRoot).filePath(QStringLiteral("renamed.rs"));
        const QString callFile = QDir(requeryRoot).filePath(QStringLiteral("cargo-calls.txt"));
        const auto metadata =
            QJsonDocument(QJsonObject{{QStringLiteral("workspace_root"), QDir::fromNativeSeparators(requeryRoot)},
                                      {QStringLiteral("workspace_members"), QJsonArray{}},
                                      {QStringLiteral("packages"), QJsonArray{}}})
                .toJson(QJsonDocument::Compact);
        QFile cargo(QDir(requeryBin).filePath(QStringLiteral("cargo.cmd")));
        writeFile(cargo, QByteArray("@echo off\r\n>>\"%KESTREL_TASK_DISCOVERY_MARKER%\" echo call\r\n"
                                    "echo ") +
                             metadata + "\r\n");
        QFile manifest(QDir(requeryRoot).filePath(QStringLiteral("Cargo.toml")));
        writeFile(manifest, "[package]\nname='requery-fixture'\nversion='0.1.0'\n");
        QFile firstSource(firstFile), secondSource(secondFile);
        writeFile(firstSource, "fn main() {}\n");
        writeFile(secondSource, "fn main() {}\n");
        QFile requeryTasksFile(QDir(requeryRoot).filePath(QStringLiteral(".kestrel/tasks.json")));
        writeFile(
            requeryTasksFile,
            QJsonDocument(QJsonArray{QJsonObject{{QStringLiteral("label"), QStringLiteral("current-file")},
                                                 {QStringLiteral("command"),
                                                  QJsonArray{QStringLiteral("cmd.exe"), QStringLiteral("/c"),
                                                             QStringLiteral("echo"), QStringLiteral("${file}")}}}})
                .toJson());
        const QByteArray originalPath = qgetenv("PATH");
        const QByteArray originalMarker = qgetenv("KESTREL_TASK_DISCOVERY_MARKER");
        const auto restoreEnvironment = qScopeGuard([&] {
            qputenv("PATH", originalPath);
            qputenv("KESTREL_TASK_DISCOVERY_MARKER", originalMarker);
        });
        qputenv(
            "PATH",
            (QDir(requeryBin).absolutePath() + QLatin1Char(';') + QString::fromLocal8Bit(originalPath)).toLocal8Bit());
        qputenv("KESTREL_TASK_DISCOVERY_MARKER", callFile.toLocal8Bit());

        Session requerySession(QDir(requeryRoot).filePath(QStringLiteral("state.json")));
        Workspace requeryWorkspace(requerySession, context.settings);
        CoreBridge requeryBridge(QDir(requeryRoot).filePath(QStringLiteral("logs")), context.settings);
        Documents requeryDocs(context.themes, context.settings, requeryWorkspace, requerySession,
                              QDir(requeryRoot).filePath(QStringLiteral("backup")));
        switchWorkspace(requeryWorkspace, requeryDocs, requeryRoot);
        Lsp requeryLsp(requeryBridge, requeryWorkspace, requeryDocs, context.settings);
        bool changedBeforeListDelivery = false;
        bool renamedBeforeListDelivery = false;
        // Rust已完成探测但门面尚未接收：切文件应重查上下文，不清掉刚建立的工具缓存。
        QObject::connect(&requeryBridge, &CoreBridge::tasksListed, &requeryDocs, [&](quint64, const QJsonObject& list) {
            if (!changedBeforeListDelivery && list.value("file").toString() == firstFile) {
                changedBeforeListDelivery = true;
                auto* doc = requeryDocs.open(secondFile);
                renamedBeforeListDelivery = doc && requeryDocs.saveAs(doc, renamedFile);
            }
        });
        Tasks requeryTasks(requeryBridge, requeryWorkspace, requeryDocs, context.settings, requerySession,
                           TaskResources{requeryTasksFile.fileName()});
        connectTaskRuntime(requeryDocs, requeryTasks, requeryLsp);
        bool listedForSecondFile = false;
        QObject::connect(&requeryTasks, &Tasks::listChanged, &requeryTasks, [&](quint64, const QJsonArray& items) {
            listedForSecondFile = std::any_of(items.cbegin(), items.cend(), [&](const QJsonValue& item) {
                const auto command = item.toObject().value(QStringLiteral("command")).toArray();
                return command.last().toString() == renamedFile;
            });
        });
        requeryDocs.open(firstFile);
        requeryTasks.refresh();
        const bool requeryPassed = waitUntil([&] { return listedForSecondFile; }, 3000) && changedBeforeListDelivery &&
                                   renamedBeforeListDelivery && readFile(callFile).count('\n') == 1;
        if (!requeryPassed) {
            errors << "actionNoneListRequeryWithoutRescan";
            qWarning() << "任务切文件列表回归 listed/changed/calls" << listedForSecondFile << changedBeforeListDelivery
                       << readFile(callFile);
        }
    }
    const auto pwsh = QStandardPaths::findExecutable("pwsh.exe");
    const auto python = QStandardPaths::findExecutable("python.exe");
    QFile batch(tmp.filePath("launch task.cmd"));
    writeFile(batch,
              ("@echo off\r\n\"" + QDir::toNativeSeparators(python) +
               "\" -S -c \"import sys,json; print('BATCH_'+json.dumps(sys.argv[1:],ensure_ascii=False))\" %*\r\n")
                  .toUtf8());
    const QString cmdDirectory = tmp.filePath(QStringLiteral("my dir"));
    const QString cmdExe = QDir::fromNativeSeparators(QStandardPaths::findExecutable(QStringLiteral("cmd.exe")));
    QFile child(tmp.filePath("tree.py"));
    writeFile(child, "import os,sys,json,subprocess,time\n"
                     "p=subprocess.Popen([sys.executable,'-S','-c','import time; time.sleep(60)'])\n"
                     "with open(sys.argv[1],'w',encoding='utf-8') as f: json.dump([os.getpid(),p.pid],f)\n"
                     "print('TASK_STOP_FRAME_MARKER', flush=True)\n"
                     "time.sleep(60)\n");
    const auto pidFile = tmp.filePath("pids.json");
    const QJsonArray definitions{
        QJsonObject{{"label", "fast"},
                    {"command", QJsonArray{pwsh, "-NoProfile", "-NonInteractive", "-Command",
                                           "Write-Output ('KESTREL_' + $env:KESTREL_TASK_TOKEN); exit 0"}},
                    {"cwd", tmp.path()},
                    {"env", QJsonObject{{"KESTREL_TASK_TOKEN", "TASK_ENV_OK"}}}},
        QJsonObject{
            {"label", "tree"}, {"command", QJsonArray{python, "-S", child.fileName(), pidFile}}, {"cwd", tmp.path()}},
        QJsonObject{{"label", "batch"},
                    {"command", QJsonArray{batch.fileName(), QStringLiteral("空 格"), "%PATH%", ""}},
                    {"cwd", tmp.path()},
                    {"env", QJsonObject{{"PYTHONIOENCODING", "utf-8"}}}},
        QJsonObject{{"label", "raw-cmd"},
                    {"command", QJsonArray{cmdExe, "/d", "/c", "mkdir", QDir::toNativeSeparators(cmdDirectory)}},
                    {"cwd", tmp.path()}}};
    QFile tasksFile(tmp.filePath("tasks.json"));
    writeFile(tasksFile, QJsonDocument(definitions).toJson());
    Session session(tmp.filePath("state.json"));
    Workspace workspace(session, context.settings);
    CoreBridge bridge(tmp.filePath("logs"), context.settings);
    Documents docs(context.themes, context.settings, workspace, session, tmp.filePath("backup"));
    switchWorkspace(workspace, docs, QDir::currentPath());
    Tasks tasks(bridge, workspace, docs, context.settings, session, TaskResources{tasksFile.fileName()});
    TerminalView view(bridge, context.themes.current());
    view.resize(900, 220);
    QHash<quint64, QJsonObject> states;
    QHash<quint64, QStringList> transitions;
    quint64 latest = 0, terminal = 0;
    bool listed = false;
    QObject::connect(&tasks, &Tasks::listChanged, &tasks, [&](quint64, const QJsonArray& items) {
        listed = std::count_if(items.begin(), items.end(),
                               [](const QJsonValue& value) { return value.toObject().value("source") == "user"; }) == 4;
    });
    QObject::connect(&tasks, &Tasks::message, &tasks, [&](const QString& message) { errors << message; });
    QObject::connect(&tasks, &Tasks::stateChanged, &tasks, [&](const QJsonObject& state) {
        const auto id = state.value("runId").toString().toULongLong();
        states.insert(id, state);
        transitions[id].append(state.value("state").toString());
        if (state.value("state").toString() == "running") {
            latest = id;
            terminal = state.value("terminalId").toString().toULongLong();
            view.attachTerminal(terminal, state.value("cwd").toString());
        }
    });
    tasks.refresh();
    if (!waitUntil([&] { return listed; }))
        errors << "fixtureList";
    tasks.run("user:fast", view.gridSize());
    const bool fast = waitUntil([&] { return latest && states.value(latest).value("state").toString() == "exited"; });
    if (!fast || states.value(latest).value("exitCode").toInt(-1) != 0 || view.terminalId() != terminal ||
        !frameText(bridge.core().term_frame(terminal)).contains("KESTREL_TASK_ENV_OK") ||
        transitions.value(latest) != QStringList{"starting", "running", "exited"})
        errors << "fast/argv/env/grid/exit/order";
    const auto fastRun = latest;
    tasks.run("user:batch", view.gridSize());
    if (!waitUntil([&] { return latest != fastRun && states.value(latest).value("state").toString() == "exited"; }) ||
        states.value(latest).value("exitCode").toInt(-1) != 0 ||
        !frameText(bridge.core().term_frame(terminal))
             .contains(QStringLiteral("BATCH_[\"空 格\", \"%PATH%\", \"\"]"))) {
        errors << "batchArgv";
        qWarning().noquote() << "任务批处理实际状态/输出"
                             << QJsonDocument(states.value(latest)).toJson(QJsonDocument::Compact)
                             << frameText(bridge.core().term_frame(terminal));
    }
    const auto batchRun = latest;
    tasks.run("user:raw-cmd", view.gridSize());
    const bool rawCmdArgv = cmdExe.contains('/') &&
                            waitUntil(
                                [&] {
                                    return latest != batchRun &&
                                           states.value(latest).value("state").toString() == "exited" &&
                                           states.value(latest).value("exitCode").toInt(-1) == 0 &&
                                           QFileInfo(cmdDirectory).isDir() && !QFileInfo(tmp.filePath("my")).exists();
                                },
                                5000);
    if (!rawCmdArgv) {
        errors << "rawCmdSlashArgv";
        qWarning().noquote() << "用户cmd.exe argv实际状态/输出" << cmdExe
                             << QJsonDocument(states.value(latest)).toJson(QJsonDocument::Compact)
                             << frameText(bridge.core().term_frame(terminal));
    }
    QList<HANDLE> handles;
    const auto cleanup = qScopeGuard([&] {
        for (auto handle : handles) {
            if (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT)
                TerminateProcess(handle, 1);
            CloseHandle(handle);
        }
    });
    auto capture = [&] {
        const bool ready = waitUntil([&] {
            return QFileInfo::exists(pidFile) && states.value(latest).value("taskId").toString() == "user:tree" &&
                   states.value(latest).value("state").toString() == "running" &&
                   QJsonDocument::fromJson(readFile(pidFile)).array().size() == 2;
        });
        if (!ready)
            return false;
        const auto pids = QJsonDocument::fromJson(readFile(pidFile)).array();
        for (const auto& pid : pids) {
            const auto handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE,
                                            DWORD(pid.toInteger()));
            if (!handle)
                return false;
            handles.append(handle);
        }
        QFile::remove(pidFile);
        return true;
    };
    tasks.run("user:tree", view.gridSize());
    if (!capture())
        errors << "firstTree";
    const auto firstRun = latest;
    const auto firstTerminal = terminal;
    tasks.runLast(view.gridSize());
    tasks.setCurrentFile(child.fileName());
    // 在 runLast 的列表回复投递前停止旧运行；停止不能废弃仍在进行的识别请求。
    tasks.stop(firstRun);
    if (!waitUntil([&] { return latest != firstRun; }) || !capture() ||
        states.value(firstRun).value("state").toString() != "stopped" || terminal == firstTerminal ||
        handles.size() < 4 || WaitForSingleObject(handles[0], 0) != WAIT_OBJECT_0 ||
        WaitForSingleObject(handles[1], 0) != WAIT_OBJECT_0)
        errors << "rerunTree";
    const auto stoppedRun = latest;
    const auto stoppedTerminal = terminal;
    const bool beforeStop = waitUntil(
        [&] { return frameText(bridge.core().term_frame(stoppedTerminal)).contains("TASK_STOP_FRAME_MARKER"); });
    std::atomic_bool sampleFrames = true, sampledFrame = false, emptyFrameDuringStop = false;
    std::jthread frameReader([&] {
        // 不依赖Qt出队时机，实际并发取帧才能覆盖terminate/join窗口。
        while (sampleFrames.load()) {
            const auto frame = bridge.core().term_frame(stoppedTerminal);
            if (frame.rows == 0 || frame.cols == 0)
                emptyFrameDuringStop.store(true);
            sampledFrame.store(true);
            std::this_thread::yield();
        }
    });
    const bool samplingStarted = waitUntil([&] { return sampledFrame.load(); }, 1000);
    tasks.stop(stoppedRun);
    const bool stopped = waitUntil([&] { return states.value(stoppedRun).value("state").toString() == "stopped"; });
    sampleFrames.store(false);
    frameReader.join();
    const auto stoppedFrame = bridge.core().term_frame(stoppedTerminal);
    if (!beforeStop || !samplingStarted || !stopped || emptyFrameDuringStop.load() || stoppedFrame.rows == 0 ||
        stoppedFrame.cols == 0 || !frameText(stoppedFrame).contains("TASK_STOP_FRAME_MARKER"))
        errors << "stopFrameAfter";
    tasks.run("user:tree", view.gridSize());
    if (!waitUntil([&] { return latest != stoppedRun; }) || !capture())
        errors << "closeTreeFixture";
    QElapsedTimer closing;
    closing.start();
    bridge.core().term_close(terminal);
    const auto closeMs = closing.elapsed();
    // Job活动数与每个进程对象的最终有信号状态不保证在同一指令出现；共同轮询实际结束。
    if (closeMs >= 500 || !waitUntil([&] {
            return states.value(latest).value("state").toString() == "stopped" &&
                   std::all_of(handles.begin(), handles.end(),
                               [](HANDLE h) { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; });
        }))
        errors << "closeTree/UiBlocked";
    qInfo().noquote() << "TASKS R1真实入口" << QJsonDocument(projectItems).toJson(QJsonDocument::Compact) << "ms"
                      << time.elapsed();
    st->check(errors.isEmpty(),
              "R1任务：真实项目core/Cargo.toml、资源入口、argv/env/终端退出码、运行上次重跑及停止无残留父子进程 " +
                  errors.join(','));
}

// 走主窗口真实入口：懒加载、主题联动、分隔条缩放都是 MainWindow 的连线。
// shell 不加载用户 profile、不写 PSReadLine 历史；Python 用 -S 不写 REPL 历史。
void checkTerminal(State* st, const AppContext& context, MainWindow& window)
{
    auto& themes = context.themes;
    auto& bridge = context.bridge;
    st->check(!window.findChild<TerminalView*>(), "启动时不创建终端");
    window.toggleTerminal(
        R"(-NoLogo -NoProfile -NoExit -Command "Set-PSReadLineOption -HistorySaveStyle SaveNothing")");
    auto* view = window.findChild<TerminalView*>();
    if (!view || !view->terminalId()) {
        st->check(false, "ConPTY 启动 pwsh");
        return;
    }
    const auto id = view->terminalId();
    auto text = [&] { return frameText(bridge.core().term_frame(id)); };
    auto atPrompt = [&] {
        const QString last = text().trimmed().section('\n', -1).trimmed();
        return last.startsWith("PS ") && last.endsWith('>');
    };
    auto send = [&](const QString& command) {
        const QByteArray bytes = command.toUtf8();
        bridge.core().term_input(id, {reinterpret_cast<const uint8_t*>(bytes.constData()), size_t(bytes.size())});
    };
    auto type = [&](const QString& line) {
        for (const QChar c : line) {
            QKeyEvent key(QEvent::KeyPress, c.unicode() < 0x80 ? c.toUpper().unicode() : 0, Qt::NoModifier, QString(c));
            QApplication::sendEvent(view, &key);
        }
        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
        QApplication::sendEvent(view, &enter);
    };
    auto mouse = [&](QEvent::Type kind, QPointF point, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(kind, point, view->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QApplication::sendEvent(view, &event);
    };

    // 标记由 shell 拼接，帧里出现拼接结果才说明命令真的执行了，而不是输入回显。
    type(QStringLiteral("echo ('KEY_' + '中文')"));
    st->check(waitUntil([&] { return text().contains(QStringLiteral("KEY_中文")); }),
              "ConPTY 启动 pwsh，键盘输入与中文输出");

    // 从终端收起、从编辑区展开，验证窗口快捷键没有被控件当作普通输入吞掉。
    auto toggleByKey = [](QWidget* target) {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_T, Qt::ControlModifier, QString(QChar(0x14)));
        QApplication::sendEvent(target, &press);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_T, Qt::ControlModifier);
        QApplication::sendEvent(target, &release);
    };
    toggleByKey(view);
    const bool hidden = view->isHidden();
    toggleByKey(window.editor());
    st->check(hidden && !view->isHidden() && view->terminalId() == id && view->hasFocus(),
              "Ctrl+T 从终端收起、编辑区展开，保留 shell 并恢复终端焦点");

    window.resize(1400, 900);
    QApplication::processEvents();
    const auto oldGrid = view->gridSize();
    const int oldSize = context.settings.value("editor.fontSize").toInt();
    const bool resizedFont = context.settings.setValue("editor.fontSize", oldSize + 2, context.documents);
    const QSize grid = view->gridSize();
    send("echo ('SIZE_' + $Host.UI.RawUI.WindowSize.Width + '_' + $Host.UI.RawUI.WindowSize.Height)\r");
    const QString sizeMarker = QStringLiteral("SIZE_%1_%2").arg(grid.width()).arg(grid.height());
    st->check(resizedFont && view->font().pixelSize() == oldSize + 2 && grid != oldGrid &&
                  waitUntil([&] { return text().contains(sizeMarker); }) && text().contains(QStringLiteral("KEY_中文")),
              "窗口/设置字号变化后PTY看到新行列、原输出保留 " + sizeMarker);
    context.settings.setValue("editor.fontSize", oldSize, context.documents);

    send("[Console]::Write(\"$([char]27)[31mANSI$([char]27)[0m\"); echo ('COLOR_' + 'READY')\r");
    waitUntil([&] { return text().contains("COLOR_READY"); });
    themes.setCurrent("builtin:shadcn-paper");
    const auto frame = bridge.core().term_frame(id);
    const Theme& paper = themes.current();
    const bool red = std::any_of(frame.cells.begin(), frame.cells.end(),
                                 [&](const TermCell& c) { return c.ch == 'A' && c.fg == paper.ansi[1].rgba(); });
    st->check(red && frame.cells.back().bg == paper.color("term-bg").rgba(), "切换主题后终端 ANSI 色与背景跟随");

    send("$env:GIT_PAGER='less -+F'; git --paginate log\r");
    const bool pager = waitUntil([&] {
        const QString t = text();
        return t.contains("commit ") && (t.contains("(END)") || t.trimmed().endsWith(':'));
    });
    if (pager)
        bridge.core().term_key(id, 'Q', 0, "q");
    st->check(pager && waitUntil(atPrompt), "git log 分页器打开，按 q 回到 shell");

    // Git for Windows 自带的 Vim：-Nu NONE 不读用户配置，-n -i NONE 不写交换文件和 viminfo
    const QString vim = QDir(QFileInfo(QStandardPaths::findExecutable("git.exe")).absolutePath())
                            .absoluteFilePath("../usr/bin/vim.exe");
    QTemporaryDir terminalFixture;
    const QString vimExit = terminalFixture.filePath("vim-exit.txt");
    const auto psLiteral = [](QString path) { return path.replace('\'', QStringLiteral("''")); };
    if (terminalFixture.isValid()) {
        send(QStringLiteral("& '%1' -Nu NONE -n -i NONE -c 'set nomore' -c 'call setline(1, range(1, 80))' "
                            "-c 'normal! 40G' -c 'file KESTREL_TUI'; "
                            "Set-Content -LiteralPath '%2' -Value $LASTEXITCODE -NoNewline\r")
                 .arg(psLiteral(vim), psLiteral(vimExit)));
    }
    const bool tui = terminalFixture.isValid() &&
                     waitUntil([&] { return text().contains("KESTREL_TUI") && !atPrompt(); });
    bool tuiInput = false;
    if (tui) {
        mouse(QEvent::MouseButtonPress, QPointF(30, 30), Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseMove, QPointF(30, -8), Qt::NoButton, Qt::LeftButton);
        QApplication::processEvents();
        int scrollEvents = 0;
        const auto scrolling = QObject::connect(&bridge, &CoreBridge::termDirty, view, [&](quint64 termId) {
            if (termId == id)
                ++scrollEvents;
        });
        const bool scrolled = waitUntil([&] { return scrollEvents >= 3; });
        mouse(QEvent::MouseButtonRelease, QPointF(30, -8), Qt::LeftButton, Qt::NoButton);
        QObject::disconnect(scrolling);
        // 用 Vim 的程序光标和按序执行的输出作屏障，不能只看终端格光标没变。
        const QRegularExpression dragged("F6_DRAG_([0-9]+)_DONE"), wheeled("F6_WHEEL_([0-9]+)_DONE");
        send(":echo 'F6_DRAG_' . line('.') . '_DONE'\r");
        const bool dragReady = waitUntil([&] { return dragged.match(text()).hasMatch(); });
        const auto dragLine = dragged.match(text()).captured(1);
        bridge.core().term_key(id, Qt::Key_Escape, 0, "");
        const QPointF point(30, 30);
        QWheelEvent wheel(point, view->mapToGlobal(point), {}, QPoint(0, 40), Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QApplication::sendEvent(view, &wheel);
        send(":echo 'F6_WHEEL_' . line('.') . '_DONE'\r");
        const bool wheelReady = waitUntil([&] { return wheeled.match(text()).hasMatch(); });
        tuiInput = scrolled && dragReady && wheelReady && dragLine == "40" && wheeled.match(text()).captured(1) == "39";
        if (!tuiInput)
            qWarning() << "F6 拖选/滚轮程序光标不符" << scrollEvents << dragLine << text();
        bridge.core().term_key(id, Qt::Key_Escape, 0, "");
        send(":q!\r");
    }
    // ConPTY 切回主屏幕时可能重画输出，用父 shell 写下的实际退出码确认 Vim 结束。
    const bool tuiExited = tui && waitUntil([&] { return QFileInfo(vimExit).size() > 0; }, 3000) &&
                           readFile(vimExit) == "0";
    st->check(tuiInput && tuiExited, "全屏 TUI（Vim）：边缘拖选不移程序光标、滚轮仍可操作并退出");

    // DSR 6n 由终端经 PtyWrite 应答，Python 从 stdin 读到应答才算写回成功
    send("python -q -S\r");
    waitUntil([&] { return text().contains(">>>"); });
    send("import sys, msvcrt; sys.stdout.write('\\x1b[6n'); sys.stdout.flush(); r=''.join(iter(msvcrt.getwch, "
         "'R')); print('DSR_' + repr(r), 'PY_' + '中文')\r");
    st->check(waitUntil([&] { return text().contains("DSR_'\\x1b[") && text().contains(QStringLiteral("PY_中文")); }),
              "Python 交互：中文输出、PtyWrite 光标位置应答");
    send("raise SystemExit\r"); // -S 不加载 site，没有 exit()
    waitUntil(atPrompt);

    // 真实鼠标格坐标选择中英文；按键复制后经 pwsh 执行粘贴，最后回看历史。
    auto savedClipboard = std::make_unique<QMimeData>();
    const auto* clipboardData = QApplication::clipboard()->mimeData();
    for (const auto& format : clipboardData->formats())
        savedClipboard->setData(format, clipboardData->data(format));
    const QString copiedCommand = QStringLiteral("echo ('PASTE_' + '中文')");
    send("[Console]::Write(\"$([char]27)[2J$([char]27)[H\"); echo \"echo ('PASTE_' + '中文')\"; echo ('SELECT_' + "
         "'DONE')\r");
    bool selectionOk = waitUntil([&] { return text().contains("SELECT_DONE") && atPrompt(); });
    auto selectedFrame = bridge.core().term_frame(id);
    int selectedRow = -1, selectedCol = -1;
    for (int row = 0; row < selectedFrame.rows; ++row) {
        QString line;
        for (int col = 0; col < selectedFrame.cols; ++col) {
            const char32_t c = selectedFrame.cells[size_t(row) * selectedFrame.cols + col].ch;
            line += QString::fromUcs4(&c, 1);
        }
        const int offset = line.indexOf("echo ('PASTE_'");
        if (offset >= 0) {
            selectedRow = row;
            selectedCol = offset;
            break;
        }
    }
    const QFontMetricsF fm(view->font());
    const qreal cw = fm.horizontalAdvance('M'), ch = std::ceil(fm.height()) + 3;
    bool copied = false;
    if (selectedRow >= 0) {
        const QPointF from(8 + selectedCol * cw, 8 + (selectedRow + 0.5) * ch),
            to(from.x() + (copiedCommand.size() + 2) * cw, from.y());
        mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        mouse(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        QString copyError;
        const auto copyMessage =
            QObject::connect(view, &TerminalView::message, view, [&](const QString& message) { copyError = message; });
        // 独立进程真实持锁：释放时机由事件循环控制，验证复制不会阻塞界面或丢失本次请求。
        QProcess holder;
        holder.setProgram(QStandardPaths::findExecutable("python.exe"));
        holder.setArguments({"-u", "-S", QDir::current().absoluteFilePath("tests/clipboard_holder.py")});
        holder.start();
        QString clipboardLockError;
        const auto exchange = [&](const QByteArray& command, const QByteArray& expected) {
            if (command == "lock") {
                holder.write(command + '\n');
                QByteArray response;
                return waitUntil(
                    [&] {
                        response += holder.readAllStandardOutput();
                        if (!response.contains('\n'))
                            return false;
                        if (response.trimmed() == expected)
                            return true;
                        clipboardLockError = QString::fromUtf8(response.trimmed());
                        response.clear();
                        // 只重试夹具的拿锁前提；复制、粘贴各执行一次，不重试产品动作。
                        holder.write(command + '\n');
                        return false;
                    },
                    1000);
            }
            holder.write(command + '\n');
            QByteArray response;
            return waitUntil(
                       [&] {
                           response += holder.readAllStandardOutput();
                           return response.contains('\n');
                       },
                       1500) &&
                   response.trimmed() == expected;
        };
        const auto reportClipboardLockFailure = [&](const char* stage) {
            DWORD ownerPid = 0;
            const auto ownerWindow = GetOpenClipboardWindow();
            if (ownerWindow)
                GetWindowThreadProcessId(ownerWindow, &ownerPid);
            qWarning() << "SELFTEST_CLIPBOARD_FIXTURE_FAILURE:" << stage << clipboardLockError << "ownerWindow"
                       << ownerWindow << "ownerPid" << ownerPid << "fixturePid" << holder.processId();
        };
        const auto copiedSelection = [&] {
            return view->hasSelection() && QApplication::clipboard()->ownsClipboard() &&
                   QApplication::clipboard()->text() == copiedCommand;
        };
        const bool clipboardLocked = exchange("lock", "locked");
        if (clipboardLocked) {
            QTimer release;
            release.setSingleShot(true);
            QObject::connect(&release, &QTimer::timeout, &holder, [&] { holder.write("release\n"); });
            release.start(50);
            QKeyEvent copy(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier, QString(QChar(3)));
            QApplication::sendEvent(view, &copy);
            const bool transientCopy = waitUntil(copiedSelection, 1500);
            QByteArray released;
            const bool unlocked = waitUntil([&] {
                                      released += holder.readAllStandardOutput();
                                      return released.contains('\n');
                                  }) &&
                                  released.trimmed() == "released";
            const bool transientOk = transientCopy && unlocked && copyError.isEmpty();
            selectionOk &= transientOk;
            if (!transientOk)
                qWarning() << "SELFTEST_CLIPBOARD_PRODUCT_FAILURE: 短时占用释放后复制未恢复" << transientCopy
                           << unlocked << copyError;
            copyError.clear();
            const bool lockedAgain = exchange("lock", "locked");
            if (lockedAgain) {
                view->copySelection();
                view->pasteClipboard();
                const bool pasteDeferred = !copyError.isEmpty() && view->hasSelection();
                copyError.clear();
                const bool reported = waitUntil([&] { return !copyError.isEmpty(); }, 1500);
                const bool releasedAgain = exchange("release", "released");
                const bool persistentOk = pasteDeferred && reported && releasedAgain && view->hasSelection();
                selectionOk &= persistentOk;
                qInfo() << "SELFTEST_CLIPBOARD 持锁两次/持续占用断言" << clipboardLocked << lockedAgain << persistentOk;
                if (!persistentOk)
                    qWarning() << "SELFTEST_CLIPBOARD_PRODUCT_FAILURE: 持续占用未延迟粘贴并报告后恢复" << pasteDeferred
                               << reported << releasedAgain << copyError;
            } else {
                selectionOk = false;
                reportClipboardLockFailure("持续占用夹具在1秒内未取得剪贴板锁");
            }
        } else {
            selectionOk = false;
            reportClipboardLockFailure("短时占用夹具在1秒内未取得剪贴板锁");
        }
        QObject::disconnect(copyMessage);
        holder.closeWriteChannel();
        if (!waitUntil([&] { return holder.state() == QProcess::NotRunning; }, 1000)) {
            holder.kill();
            holder.waitForFinished(1000);
            qWarning().noquote() << "SELFTEST_CLIPBOARD_FIXTURE_FAILURE: 持锁进程未退出，已终止";
        }
        if (clipboardLocked) {
            QKeyEvent copy(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier, QString(QChar(3)));
            QApplication::sendEvent(view, &copy);
            copied = copiedSelection();
            if (!copied) {
                DWORD owner = 0;
                const auto ownerWindow = GetOpenClipboardWindow();
                GetWindowThreadProcessId(ownerWindow, &owner);
                qWarning() << "SELFTEST_CLIPBOARD_PRODUCT_FAILURE: 普通复制失败；占用窗口/PID" << ownerWindow << owner
                           << "fixturePid" << holder.processId() << "selfPid" << QCoreApplication::applicationPid();
            }
            selectionOk &= copied;
        }
        int redundantSelections = 0;
        const auto selectionConnection =
            QObject::connect(view, &TerminalView::selectionChanged, view, [&](bool) { ++redundantSelections; });
        bridge.termDirty(id);
        bridge.termDirty(id);
        selectionOk &= redundantSelections == 0;
        QObject::disconnect(selectionConnection);
        const auto f = bridge.core().term_frame(id);
        selectionOk &= std::any_of(f.cells.begin(), f.cells.end(), [](const TermCell& c) { return c.selected; });
    } else
        selectionOk = false;
    if (copied) {
        QApplication::processEvents();
        QKeyEvent paste(QEvent::KeyPress, Qt::Key_V, Qt::ControlModifier, QString(QChar(22)));
        QApplication::sendEvent(view, &paste);
        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
        QApplication::sendEvent(view, &enter);
        selectionOk &= waitUntil([&] { return text().contains(QStringLiteral("PASTE_中文")) && atPrompt(); }) &&
                       !view->hasSelection();
    }
    // 复制失败已让本项失败；不执行旧剪贴板内容，也不等不可能出现的粘贴结果。
    // 真正由 PTY 自动折行，选择跨可见行后不能凭空插入换行。
    const int wrapColumns = bridge.core().term_frame(id).cols;
    const QString wrapped = QString(wrapColumns + 7, 'w') + QStringLiteral("中文");
    send(QStringLiteral(
             "[Console]::Write(\"$([char]27)[2J$([char]27)[H\"); echo (('w' * %1) + '中文'); echo ('WRAP_'+'READY')\r")
             .arg(wrapColumns + 7));
    selectionOk &= waitUntil([&] { return text().contains("WRAP_READY") && atPrompt(); });
    mouse(QEvent::MouseButtonPress, QPointF(8, 8 + 0.5 * ch), Qt::LeftButton, Qt::LeftButton);
    mouse(QEvent::MouseMove, QPointF(8 + 11 * cw, 8 + 1.5 * ch), Qt::NoButton, Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, QPointF(8 + 11 * cw, 8 + 1.5 * ch), Qt::LeftButton, Qt::NoButton);
    const auto wrappedSelection = bridge.core().term_selection_text(id);
    selectionOk &= QString::fromUtf8(wrappedSelection.data(), qsizetype(wrappedSelection.size())) == wrapped;
    send("1..80 | ForEach-Object {echo ('HISTORY_' + $_)}; echo ('HISTORY_' + 'DONE')\r");
    selectionOk &= waitUntil([&] { return text().contains("HISTORY_DONE") && atPrompt(); });
    const QPointF wheelPoint(30, 30);
    for (int i = 0; i < 3; ++i) {
        QWheelEvent precise(wheelPoint, view->mapToGlobal(wheelPoint), {}, QPoint(0, 40), Qt::NoButton, Qt::NoModifier,
                            Qt::NoScrollPhase, false);
        QApplication::sendEvent(view, &precise);
    }
    selectionOk &= bridge.core().term_frame(id).display_offset == 3;
    QWheelEvent wheel(wheelPoint, view->mapToGlobal(wheelPoint), {}, QPoint(0, 1200), Qt::NoButton, Qt::NoModifier,
                      Qt::NoScrollPhase, false);
    QApplication::sendEvent(view, &wheel);
    selectionOk &= bridge.core().term_frame(id).display_offset > 0 && !text().contains("HISTORY_DONE");
    send("echo ('BOTTOM_' + 'READY')\r");
    selectionOk &=
        waitUntil([&] { return text().contains("BOTTOM_READY") && bridge.core().term_frame(id).display_offset == 0; });
    // Python 原始读取实际送达 PTY 的字符，分别验证括号粘贴与普通换行编码。
    QFile captureScript(terminalFixture.filePath("capture-paste.py"));
    const QByteArray captureSource = R"py(import ctypes, msvcrt, sys, time
k = ctypes.windll.kernel32
h = k.GetStdHandle(-10)
old = ctypes.c_ulong()
k.GetConsoleMode(h, ctypes.byref(old))
k.SetConsoleMode(h, 512)
on = sys.argv[1] == "on"
try:
    print("\x1b[?2004" + ("h" if on else "l"), end="")
    print("RAW_" + sys.argv[1].upper() + "_READY", flush=True)
    result = []
    deadline = time.monotonic() + 3
    while len(result) < (15 if on else 3) and time.monotonic() < deadline:
        if msvcrt.kbhit():
            result.append(ord(msvcrt.getwch()))
        else:
            time.sleep(0.005)
finally:
    k.SetConsoleMode(h, old.value)
    print("\x1b[?2004l", end="")
print("CAPTURE_" + str(result))
)py";
    // 通过短命令启动同一个真实夹具，不让长脚本的逐键回显拖慢 PTY 检查。
    const bool readyScript = terminalFixture.isValid() && captureScript.open(QIODevice::WriteOnly) &&
                             captureScript.write(captureSource) == captureSource.size();
    captureScript.close();
    selectionOk &= readyScript;
    for (const bool bracketed : {false, true}) {
        if (!readyScript)
            break;
        const QString ready = bracketed ? "RAW_ON_READY" : "RAW_OFF_READY";
        send(QStringLiteral("python -u -S '%1' %2\r")
                 .arg(psLiteral(captureScript.fileName()), bracketed ? QStringLiteral("on") : QStringLiteral("off")));
        const bool rawReady = waitUntil([&] { return text().contains(ready) && !atPrompt(); });
        selectionOk &= rawReady;
        if (!rawReady)
            break;
        // 剪贴板入口已在上方实际运行；这里直接验证模式编码送达 PTY 后的字符。
        bridge.core().term_paste(id, "A\r\nB");
        const QString expected = bracketed ? "CAPTURE_[27, 91, 50, 48, 48, 126, 65, 10, 66, 27, 91, 50, 48, 49, 126]"
                                           : "CAPTURE_[65, 13, 66]";
        const bool captured = waitUntil([&] { return text().contains(expected) && atPrompt(); });
        if (!captured)
            qWarning() << "粘贴模式捕获失败" << bracketed << text();
        selectionOk &= captured;
        if (!captured)
            break;
    }
    // 连续两次真实输出，链接命中必须跟随新帧，不能沿用缓存中的旧文件。
    view->setWorkspaceRoot(QDir::currentPath());
    QString activated;
    // 前一个同步接收方可能切走焦点并清空悬停；后一个接收方仍须收到原链接。
    const auto blurConnection = QObject::connect(view, &TerminalView::fileLinkActivated, view, [&] {
        QFocusEvent blur(QEvent::FocusOut);
        QApplication::sendEvent(view, &blur);
    });
    const auto linkConnection = QObject::connect(view, &TerminalView::fileLinkActivated, view,
                                                 [&](const QString& path, int, int, bool) { activated = path; });
    for (const QString& path : {QStringLiteral("app/main.cpp"), QStringLiteral("core/src/git.rs")}) {
        send(QStringLiteral("[Console]::Write(\"$([char]27)[2J$([char]27)[H\"); echo '%1:5:1'; "
                            "echo ('LINK_'+'READY')\r")
                 .arg(path));
        selectionOk &= waitUntil([&] { return text().contains(path + ":5:1") && atPrompt(); });
        QApplication::processEvents();
        const QPointF point(8 + 2 * cw, 8 + 0.5 * ch);
        QMouseEvent hover(QEvent::MouseMove, point, view->mapToGlobal(point), Qt::NoButton, Qt::NoButton,
                          Qt::ControlModifier);
        QApplication::sendEvent(view, &hover);
        QMouseEvent click(QEvent::MouseButtonPress, point, view->mapToGlobal(point), Qt::LeftButton, Qt::LeftButton,
                          Qt::ControlModifier);
        QApplication::sendEvent(view, &click);
        selectionOk &= activated == QDir::current().absoluteFilePath(path);
    }
    QObject::disconnect(linkConnection);
    QObject::disconnect(blurConnection);
    QApplication::clipboard()->setMimeData(savedClipboard.release());
    st->check(selectionOk, "终端鼠标中英选择/复制、Ctrl+V 执行、滚轮回看及输入回到底部");

    QJsonValue exitCode;
    const auto connection =
        QObject::connect(&bridge, &CoreBridge::termExit, view, [&](quint64 termId, const QJsonValue& code) {
            if (termId == id)
                exitCode = code;
        });
    send("exit 7\r");
    st->check(waitUntil([&] { return exitCode.toInt(-1) == 7; }), "shell 退出码 7 经 TermExit 送达");
    QObject::disconnect(connection);
}

// 期望字节由 Qt 编码器或手工构造，不用被测的 Rust 编码器生成。
void checkTextFiles(State* st, const AppContext& context)
{
    auto& docs = context.documents;
    QTemporaryDir temp;
    const QString content = QStringLiteral("中文编码往返测试：你好，世界！\r\n第二行 CRLF 保持不变。\r\n");
    const QByteArray utf8 = content.toUtf8();
    QByteArray utf16le = QByteArray::fromHex("fffe");
    for (const QChar ch : content)
        utf16le.append(char(ch.unicode() & 255)).append(char(ch.unicode() >> 8));
    const QList<QPair<QString, QByteArray>> cases = {
        {"UTF-8", utf8},
        {"UTF-8-BOM", QByteArray::fromHex("efbbbf") + utf8},
        {"GBK", QTextCodec::codecForName("GBK")->fromUnicode(content)},
        {"UTF-16LE", utf16le},
    };
    QStringList failed;
    for (const auto& [name, bytes] : cases) {
        QFile f(temp.filePath(name + ".txt"));
        writeFile(f, bytes);
        auto* doc = docs.open(f.fileName());
        if (!doc) {
            failed << name;
            continue;
        }
        auto& editor = *doc->view();
        const QByteArray loaded(reinterpret_cast<const char*>(editor.sci(SCI_GETCHARACTERPOINTER)),
                                qsizetype(editor.sci(SCI_GETLENGTH)));
        if (loaded != utf8 || editor.sci(SCI_GETEOLMODE) != SC_EOL_CRLF || !docs.save(doc) ||
            readFile(f.fileName()) != bytes)
            failed << name;
    }
    st->check(failed.isEmpty(), "四种编码经 EditorView 打开再保存字节一致、CRLF 保持 " + failed.join(','));

    // 最后打开的是 UTF-16LE：编辑后走 Ctrl+S 动作，确认仍按原编码和 BOM 写回
    auto& editor = *docs.current()->view();
    const QByteArray suffix = "extra\r\n";
    editor.sci(SCI_APPENDTEXT, uptr_t(suffix.size()), sptr_t(suffix.constData()));
    editor.sci(SCI_UNDO);
    const bool editableAfterLoad =
        !editor.sci(SCI_GETMODIFY) && QByteArray(reinterpret_cast<const char*>(editor.sci(SCI_GETCHARACTERPOINTER)),
                                                 qsizetype(editor.sci(SCI_GETLENGTH))) == utf8;
    editor.sci(SCI_REDO);
    context.commands.run("file.save");
    QByteArray suffix16;
    for (char c : suffix)
        suffix16.append(c).append('\0');
    bool saveOk = editableAfterLoad && readFile(temp.filePath("UTF-16LE.txt")) == utf16le + suffix16 &&
                  !editor.sci(SCI_GETMODIFY);
    QStringList saveFailures;
    QString saveError;
    const auto errorConnection =
        QObject::connect(&docs, &Documents::message, &docs, [&](const QString& text) { saveError = text; });
    // 禁止删除共享但允许写：旧的原地覆盖会错误成功，新替换必须失败并清理临时文件。
    const auto entries = [&] { return QDir(temp.path()).entryList(QDir::Files | QDir::Hidden, QDir::Name); };
    const QString lockedPath = temp.filePath("locked.txt");
    QFile lockedFile(lockedPath);
    writeFile(lockedFile, "protected original\n");
    auto* lockedDoc = docs.open(lockedPath);
    lockedDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t("mine"));
    const auto beforeLock = entries();
    const HANDLE locked =
        CreateFileW(reinterpret_cast<LPCWSTR>(lockedPath.utf16()), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool rejected = !docs.save(lockedDoc);
    if (locked != INVALID_HANDLE_VALUE)
        CloseHandle(locked);
    if (!(locked != INVALID_HANDLE_VALUE && rejected && saveError.contains("os error 32") && lockedDoc->isModified() &&
          readFile(lockedPath) == "protected original\n" && entries() == beforeLock))
        saveFailures << "sharing-conflict";

    QFile hardFile(temp.filePath("hard-original.txt"));
    writeFile(hardFile, "hard original\n");
    const QString hardAlias = temp.filePath("hard-alias.txt");
    const bool hardCreated = CreateHardLinkW(reinterpret_cast<LPCWSTR>(hardAlias.utf16()),
                                             reinterpret_cast<LPCWSTR>(hardFile.fileName().utf16()), nullptr);
    if (hardCreated) {
        auto* hardDoc = docs.open(hardAlias);
        hardDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t("mine"));
        saveError.clear();
        if (docs.save(hardDoc) || !hardDoc->isModified() ||
            !saveError.contains(QStringLiteral("该文件有多个硬链接，安全保存会断开链接，已取消保存")) ||
            readFile(hardAlias) != "hard original\n" || readFile(hardFile.fileName()) != "hard original\n")
            saveFailures << "hard-links";
        docs.close(hardDoc);
    } else {
        qWarning() << "CreateHardLinkW" << GetLastError();
        saveFailures << "create-hard-link";
    }
    // 开发者模式允许无特权创建；1314 只记此子项未验证，不修改用户权限。
    const QString symbolic = temp.filePath("symbolic.txt");
    if (CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(symbolic.utf16()), reinterpret_cast<LPCWSTR>(lockedPath.utf16()),
                            2)) {
        auto* symbolicDoc = docs.open(symbolic);
        symbolicDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t("link"));
        const bool saved = docs.save(symbolicDoc);
        const auto attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(symbolic.utf16()));
        if (!(saved && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
              readFile(lockedPath) == "protected original\nlink" && readFile(symbolic) == readFile(lockedPath)))
            saveFailures << "symbolic-link";
        docs.close(symbolicDoc);
    } else {
        const auto error = GetLastError();
        if (error == ERROR_PRIVILEGE_NOT_HELD)
            qInfo() << "[UNVERIFIED] 符号链接保存：CreateSymbolicLinkW Win32 1314，需开发者模式人工补测";
        else {
            qWarning() << "CreateSymbolicLinkW" << error;
            saveFailures << "create-symbolic-link";
        }
    }
    QObject::disconnect(errorConnection);
    docs.close(lockedDoc);
    saveOk &= saveFailures.isEmpty();
    st->check(saveOk, "Ctrl+S 原编码保存；共享冲突原文件完整并清理临时文件、硬链接拒绝、可用时符号链接保持 " +
                          saveFailures.join(','));

    QFile lossy(temp.filePath("lossy.txt"));
    const QByteArray lossyBytes = QByteArray::fromHex("efbbbfff");
    writeFile(lossy, lossyBytes);
    auto* lossyDoc = docs.open(lossy.fileName());
    st->check(lossyDoc && lossyDoc->isReadOnly() && !docs.save(lossyDoc) && readFile(lossy.fileName()) == lossyBytes,
              "有损解码只读打开，不能保存覆盖");

    QFile mixed(temp.filePath("mixed.txt"));
    writeFile(mixed, "a\nb\r\nc\r");
    auto* mixedDoc = docs.open(mixed.fileName());
    st->check(mixedDoc && docs.save(mixedDoc) && readFile(mixed.fileName()) == "a\nb\r\nc\r", "混合换行原样保存");
    for (auto* doc : docs.all())
        docs.close(doc);
}

QByteArray buffer(EditorView* editor)
{
    return {reinterpret_cast<const char*>(editor->sci(SCI_GETCHARACTERPOINTER)), qsizetype(editor->sci(SCI_GETLENGTH))};
}

void checkPhaseOne(State* st, const AppContext& context, FileEvents& events)
{
    auto& docs = context.documents;
    QTemporaryDir temp;
    switchWorkspace(context.workspace, context.documents, temp.path());
    QFile first(temp.filePath("one.py")), second(temp.filePath("two.go"));
    writeFile(first, "if True:\n");
    writeFile(second, "package main\n");
    auto* a = docs.open(first.fileName());
    auto* b = docs.open(second.fileName());
    docs.move(1, 0);
    const bool same = docs.open(first.fileName()) == a && docs.all().first() == b;
    const QString savedAs = temp.filePath("renamed.py");
    const bool renamed = docs.saveAs(a, savedAs) && a->path() == savedAs && readFile(savedAs) == "if True:\n";
    docs.close(b);
    auto* e = a->view();
    // 手工字节覆盖跨 gap 的中文、NUL、emoji；后续编辑不能改变已取得的拥有权快照。
    const auto sampled = QByteArray::fromHex("41e4b8ad00f09f98800a42");
    e->sci(SCI_CLEARALL);
    e->sci(SCI_APPENDTEXT, uptr_t(sampled.size()), sptr_t(sampled.constData()));
    e->sci(SCI_INSERTTEXT, 1, sptr_t("z"));
    const auto ownedSnapshot = a->snapshotUtf8();
    e->sci(SCI_SETTARGETSTART, 1);
    e->sci(SCI_SETTARGETEND, 2);
    e->sci(SCI_REPLACETARGET, 0, sptr_t(""));
    st->check(same && renamed && docs.all().size() == 1 && docs.current() == a &&
                  ownedSnapshot == QByteArray::fromHex("417ae4b8ad00f09f98800a42") && a->snapshotUtf8() == sampled,
              "Documents 生命周期及跨 gap 全文快照保持 UTF-8/NUL 和独立拥有权");

    e->sci(SCI_SETTEXT, 0, sptr_t("cat Cat scatter cat\n"));
    e->sci(SCI_SETSEL, 0, 0);
    const int highlighted = e->highlightAll("cat", {false, true, false});
    const int next = e->findNext("cat", {true, true, false}, false);
    const bool highlights = highlighted == 3 && e->sci(SCI_INDICATORVALUEAT, 0, 1) != 0 && next == 1;
    const bool replaced = e->replaceCurrent("cat", "dog", {true, true, false});
    const auto before = buffer(e);
    const int count = e->replaceAll("(c|C)at", "\\1ow", {true, true, true});
    const bool allReplaced = count == 2 && buffer(e) == "dog Cow scatter cow\n";
    e->sci(SCI_UNDO);
    const int zeroWidth = e->highlightAll("(?=a)", {false, false, true});
    const bool undone = buffer(e) == before;
    e->sci(SCI_SETTEXT, 0, sptr_t("aba"));
    const bool lookahead = e->replaceAll("(?=a)", "x", {false, false, true}) == 2 && buffer(e) == "xabxa";
    e->sci(SCI_SETTEXT, 0, sptr_t("a b"));
    const bool shifted = e->replaceAll("a |\\bb", "x", {true, false, true}) == 1 && buffer(e) == "xb";
    st->check(highlights && replaced && allReplaced && undone && zeroWidth == 3 && lookahead && shifted,
              "文件查找支持大小写、全词、正则、零宽；全部替换可一次撤销");
    if (!(highlights && replaced && allReplaced && undone && zeroWidth == 3 && lookahead && shifted))
        qInfo() << "查找检查分项" << highlighted << next << highlights << replaced << count << allReplaced << undone
                << zeroWidth << lookahead << shifted;

    e->sci(SCI_SETTEXT, 0, sptr_t("if True:"));
    e->sci(SCI_GOTOPOS, e->sci(SCI_GETLENGTH));
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
    QApplication::sendEvent(e, &enter);
    const bool indent = buffer(e) == "if True:\n    ";
    e->sci(SCI_SETSEL, 0, 8);
    context.commands.run("editor.toggleComment");
    const bool comment = buffer(e).startsWith("# if True:");
    context.commands.run("editor.toggleComment");
    context.commands.run("editor.eolToCrlf");
    bool editing = indent && comment && buffer(e) == "if True:\r\n    " && a->eol() == "CRLF";
    for (const QString& suffix : {QString("java"), QString("go")}) {
        QFile languageFile(temp.filePath("indent." + suffix));
        writeFile(languageFile, "if (true) {");
        auto* languageDoc = docs.open(languageFile.fileName());
        auto* view = languageDoc->view();
        view->sci(SCI_GOTOPOS, view->sci(SCI_GETLENGTH));
        QApplication::sendEvent(view, &enter);
        editing &= buffer(view) == "if (true) {\n    ";
        docs.close(languageDoc);
    }
    docs.setCurrent(a);
    e->sci(SCI_SETTEXT, 0, sptr_t("cat cat\n"));
    e->sci(SCI_SETSEL, 0, 3);
    context.commands.run("editor.addNextOccurrence");
    const bool multi = e->sci(SCI_GETSELECTIONS) == 2;
    context.commands.run("editor.toggleWordWrap");
    st->check(editing && multi && e->sci(SCI_GETWRAPMODE) == SC_WRAP_WORD,
              "Python/Java/Go 自动缩进、注释、EOL、Ctrl+D 多选及 Alt+Z 命令");

    context.commands.run("settings.openJson");
    auto* settingsDoc = docs.current();
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t(R"({
        // JSONC 保存后应用到已有文档与快捷键
        "editor.tabSize": 2, "editor.fontSize": 16, "editor.wordWrap": true,
        "editor.fontFamily": "JetBrains Mono",
        "editor.insertSpaces": true, "keybindings": {"file.save": "Ctrl+Alt+S"},
        "files.exclude": ["/cache/"],
    })"));
    int changes = 0;
    const auto changed = QObject::connect(&context.settings, &Settings::changed, &docs, [&] { ++changes; });
    const bool settingsSaved = docs.save(settingsDoc);
    const auto action = context.commands.findChild<QAction*>("file.save");
    const bool applied =
        settingsSaved && changes == 1 && e->sci(SCI_GETTABWIDTH) == 2 && e->sci(SCI_GETWRAPMODE) == SC_WRAP_WORD &&
        QFontDatabase::families().contains("JetBrains Mono") &&
        e->sci(SCI_STYLEGETSIZEFRACTIONAL, STYLE_DEFAULT) == 1200 && action->shortcut() == QKeySequence("Ctrl+Alt+S") &&
        context.workspace.isExcluded("cache", true) && !context.workspace.isExcluded("nested/cache", true);
    const QString settingsPath = settingsDoc->path();
    int settingsBatches = 0, settingsConflicts = 0;
    bool settingsWatchReady = false;
    QString writeMessage;
    const auto settingsBatchConnection =
        QObject::connect(&events, &FileEvents::changed, &docs, [&](const QJsonObject& batch) {
            settingsWatchReady |= batch.value("rescan").toBool();
            for (const auto& item : batch.value("changes").toArray()) {
                if (item.toObject().value("path").toString().compare(settingsPath, Qt::CaseInsensitive) == 0) {
                    ++settingsBatches;
                    break;
                }
            }
        });
    const auto settingsConflictConnection =
        QObject::connect(settingsDoc, &Document::externalChange, &docs, [&] { ++settingsConflicts; });
    const auto settingsMessageConnection =
        QObject::connect(&docs, &Documents::message, &docs, [&](const QString& message) { writeMessage = message; });
    // 监听线程完成新增目录订阅后会发rescan；等真实就绪再写，不能只轮一遍Qt事件。
    const bool watchReady = waitUntil([&] { return settingsWatchReady; });
    settingsDoc->view()->sci(SCI_GOTOPOS, 9);
    const int beforeWriteChanges = changes;
    const bool written = context.settings.setValue("editor.tabSize", 3, docs);
    const bool cleanSettingsReload = written && !settingsDoc->isModified() &&
                                     settingsDoc->view()->sci(SCI_GETCURRENTPOS) == 9 && e->sci(SCI_GETTABWIDTH) == 3;
    const auto writtenSettings = readFile(settingsPath);
    settingsDoc->view()->sci(SCI_APPENDTEXT, 9, sptr_t(" // mine\n"));
    const bool blockedDirty = !context.settings.setValue("editor.tabSize", 5, docs) &&
                              writeMessage.contains(QStringLiteral("请先保存或放弃修改")) &&
                              readFile(settingsPath) == writtenSettings;
    const bool selfEcho = waitUntil([&] { return settingsBatches > 0; }) && settingsDoc->isModified() &&
                          settingsDoc->path() == settingsPath && buffer(settingsDoc->view()).endsWith(" // mine\n") &&
                          settingsConflicts == 0;
    docs.reload(settingsDoc);
    const bool rejectedRange = !context.settings.setValue("ui.scale", 151, docs) && writeMessage.contains("ui.scale") &&
                               readFile(settingsPath) == writtenSettings;
    const bool removed = context.settings.setValue("editor.tabSize", QJsonValue(QJsonValue::Undefined), docs) &&
                         context.settings.value("editor.tabSize").toInt() == 4 &&
                         !readFile(settingsPath).contains("\"editor.tabSize\"");
    const bool singleKeyChanges = changes == beforeWriteChanges + 2;
    // 普通文档的设置联动已验证；后续连续写回只需要保留打开的设置标签。
    docs.close(a);
    QStringList scalarFailures;
    // 使用现有JSON夹具，逐项经正式写回入口验证新增图形项，不自写第二套文件解析。
    for (const auto& item : QList<QPair<QString, QJsonValue>>{
             {"editor.fontFamily", "IBM Plex Sans"}, {"terminal.shell", "cmd.exe"}, {"files.largeFileMB", 32}}) {
        const bool accepted = context.settings.setValue(item.first, item.second, docs) &&
                              context.settings.value(item.first) == item.second &&
                              context.settings.isOverridden(item.first) && !settingsDoc->isModified();
        const auto original =
            item.first == "editor.fontFamily" ? QJsonValue("JetBrains Mono") : QJsonValue(QJsonValue::Undefined);
        const bool restored = context.settings.setValue(item.first, original, docs) &&
                              context.settings.isOverridden(item.first) == !original.isUndefined();
        if (!accepted || !restored)
            scalarFailures.append(item.first);
    }
    const bool jsonCommand =
        std::any_of(context.commands.all().begin(), context.commands.all().end(),
                    [](const Command& command) { return command.id == "settings.openJson" && command.key.isEmpty(); });
    QJsonArray markerWrites;
    const auto writeMarker = [&](const QString& step, const QJsonValue& value) {
        writeMessage.clear();
        const bool accepted = context.settings.setValue("editor.tabSize", value, docs);
        const bool overridden = context.settings.isOverridden("editor.tabSize");
        markerWrites.append(QJsonObject{{"step", step},
                                        {"accepted", accepted},
                                        {"message", writeMessage},
                                        {"modified", settingsDoc->isModified()},
                                        {"overridden", overridden}});
        return accepted && overridden == !value.isUndefined();
    };
    const bool explicitDefault = writeMarker("explicit-default", 4);
    const bool deletedDefault = writeMarker("delete-default", QJsonValue(QJsonValue::Undefined));
    // 同一已打开标签连续写回，模拟按住微调框；失败不重试，每一步保留原始返回及消息。
    int markerFailures = 0;
    for (int i = 0; i < 60; ++i) {
        if (!writeMarker(QStringLiteral("rapid-%1").arg(i + 1),
                         i % 2 == 0 ? QJsonValue(4) : QJsonValue(QJsonValue::Undefined)))
            ++markerFailures;
    }
    qInfo().noquote() << "SETTINGS_RAPID_WRITES"
                      << "attempts=62 failures=" << markerFailures + !explicitDefault + !deletedDefault;
    const bool defaultMarkers = context.settings.defaultValue("editor.fontFamily") == QJsonValue("NSimSun") &&
                                context.settings.defaultValue("editor.fontSize") == QJsonValue(14) &&
                                context.settings.defaultValue("terminal.shell") == QJsonValue("pwsh.exe") &&
                                context.settings.defaultValue("files.largeFileMB") == QJsonValue(50) &&
                                context.settings.defaultValue("unknown.setting").isUndefined() && explicitDefault &&
                                deletedDefault && markerFailures == 0;
    if (!defaultMarkers)
        qWarning().noquote() << "defaultMarkers逐步写回" << QJsonDocument(markerWrites).toJson(QJsonDocument::Compact);
    // 错误须来自真正保存的坏JSON；修复经同一JSON入口重载，不手动伪造changed。
    const auto validSettings = buffer(settingsDoc->view());
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("{\n  \"editor.tabSize\":\n}"));
    const int beforeBadJson = changes;
    const bool badJsonSaved = docs.save(settingsDoc);
    const auto parseError = context.settings.lastError();
    const bool badJsonState = badJsonSaved && !parseError.isEmpty() && parseError == writeMessage &&
                              parseError.contains("line 3") &&
                              context.settings.value("editor.fontFamily") == QJsonValue("JetBrains Mono") &&
                              context.settings.value("editor.tabSize") == QJsonValue(4) && changes == beforeBadJson + 1;
    Settings damagedStartup;
    const bool badStartup = damagedStartup.lastError() == parseError;
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t(validSettings.constData()));
    const bool errorCleared = docs.save(settingsDoc) && context.settings.lastError().isEmpty() &&
                              changes == beforeBadJson + 2 && !settingsDoc->isModified();
    // 正常大文件阈值制造标签重载受限：磁盘/内存仍更新，旧标签保留并单独报告。
    const bool smallLimit = context.settings.setValue("files.largeFileMB", 1, docs);
    // 用正常行宽制造超限 JSONC，避免单行 1 MiB 让编辑器排版拖慢用例。
    const QByteArray largeSettings =
        buffer(settingsDoc->view()) + "\n/*\n" + (QByteArray(127, 'x') + '\n').repeated(8192) + "*/\n";
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t(largeSettings.constData()));
    const bool largeSaved = docs.save(settingsDoc);
    writeMessage.clear();
    const int beforeLimitedReload = changes;
    QTimer dismissSettingsReload;
    dismissSettingsReload.setInterval(1);
    QObject::connect(&dismissSettingsReload, &QTimer::timeout, &docs, [] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
            box->reject();
    });
    dismissSettingsReload.start();
    const bool limitedWrite = context.settings.setValue("editor.tabSize", 6, docs);
    dismissSettingsReload.stop();
    const bool limitedReload =
        smallLimit && largeSaved && !limitedWrite && context.settings.value("editor.tabSize") == QJsonValue(6) &&
        changes == beforeLimitedReload + 1 && readFile(settingsPath).contains("\"editor.tabSize\": 6") &&
        buffer(settingsDoc->view()) == largeSettings && writeMessage.contains(QStringLiteral("设置已写入并生效")) &&
        writeMessage.contains(QStringLiteral("标签重新加载失败"));
    if (!limitedReload)
        qWarning() << "设置标签受限重载" << smallLimit << largeSaved << limitedWrite << writeMessage;
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t(validSettings.constData()));
    const bool restoredAfterLimit = docs.save(settingsDoc);
    // 重开设置页不能依赖changed或缓存的上次错误：真实标签放弃/关闭与未重载的磁盘修复均须即时可见。
    QStringList preflightFailures;
    const auto preflightBytes = readFile(settingsPath);
    int preflightMessages = 0;
    const auto preflightMessageConnection =
        QObject::connect(&docs, &Documents::message, &docs, [&](const QString&) { ++preflightMessages; });
    const auto preflight = [&](const QString& step, const QString& expected) {
        const int beforeChanges = changes, beforeMessages = preflightMessages;
        const auto beforeError = context.settings.lastError();
        const auto beforeValue = context.settings.value("editor.tabSize");
        const bool beforeOverride = context.settings.isOverridden("editor.tabSize");
        const auto beforeDisk = readFile(settingsPath);
        const auto beforeBuffer = settingsDoc ? buffer(settingsDoc->view()) : QByteArray{};
        const bool beforeModified = settingsDoc && settingsDoc->isModified();
        const auto error = context.settings.writeError(docs);
        if (error != expected || changes != beforeChanges || preflightMessages != beforeMessages ||
            context.settings.lastError() != beforeError || context.settings.value("editor.tabSize") != beforeValue ||
            context.settings.isOverridden("editor.tabSize") != beforeOverride || readFile(settingsPath) != beforeDisk ||
            (settingsDoc &&
             (buffer(settingsDoc->view()) != beforeBuffer || settingsDoc->isModified() != beforeModified)))
            preflightFailures.append(step + ": " + error);
    };
    const int beforePreflightChanges = changes;
    settingsDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t(" //x"));
    preflight("dirty", QStringLiteral("settings.json 有未保存修改或待处理的外部修改，请先保存或放弃修改"));
    docs.reload(settingsDoc); // 与“不保存”使用相同的丢弃修改入口，不触发Settings::changed。
    preflight("discarded", {});
    settingsDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t(" //x"));
    docs.close(settingsDoc);
    settingsDoc = nullptr;
    preflight("closed", {});
    QFile preflightFile(settingsPath);
    writeFile(preflightFile, "{\n  \"editor.tabSize\":\n}");
    preflight("unloaded-bad-disk",
              QStringLiteral("解析设置失败：JSON 格式错误: Unexpected close brace on line 3 column 1"));
    writeFile(preflightFile, preflightBytes);
    preflight("repaired-disk", {});
    // 历史加载错误仍可查询，但不能让已修复磁盘的实时预检继续阻塞。
    if (!damagedStartup.writeError(docs).isEmpty() || damagedStartup.lastError() != parseError)
        preflightFailures.append("stale-load-error");
    const bool preflightState = preflightFailures.isEmpty() && changes == beforePreflightChanges;
    QObject::disconnect(preflightMessageConnection);
    st->check(watchReady && cleanSettingsReload && blockedDirty && selfEcho && rejectedRange && removed &&
                  singleKeyChanges && scalarFailures.isEmpty() && jsonCommand && defaultMarkers && badJsonState &&
                  badStartup && errorCleared && limitedReload && restoredAfterLimit && preflightState,
              "单键设置写回/恢复默认、九键图形项与JSON命令、只读预检及坏JSON修复；真实回声不丢修改");
    if (!(watchReady && cleanSettingsReload && blockedDirty && selfEcho && rejectedRange && removed &&
          singleKeyChanges && scalarFailures.isEmpty() && jsonCommand && defaultMarkers && badJsonState && badStartup &&
          errorCleared && limitedReload && restoredAfterLimit && preflightState))
        qWarning() << "设置写回分项" << watchReady << cleanSettingsReload << blockedDirty << selfEcho << rejectedRange
                   << removed << singleKeyChanges << scalarFailures << jsonCommand << defaultMarkers << badJsonState
                   << badStartup << errorCleared << parseError << writeMessage << preflightFailures;
    QObject::disconnect(settingsBatchConnection);
    QObject::disconnect(settingsConflictConnection);
    QObject::disconnect(settingsMessageConnection);
    for (auto* doc : docs.all())
        docs.close(doc);
    QTemporaryDir nextRoot;
    switchWorkspace(context.workspace, context.documents, nextRoot.path());
    const bool rootRules = context.workspace.root() == nextRoot.path() && context.workspace.isExcluded("cache", true) &&
                           !context.workspace.isExcluded("nested/cache", true);
    settingsDoc = docs.open(settingsPath);
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t(R"({"editor.fontFamily":"IBM Plex Sans"})"));
    const bool optionalFonts = docs.save(settingsDoc) && QFontDatabase::families().contains("IBM Plex Sans");
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("{}"));
    const bool reset = docs.save(settingsDoc) && !context.workspace.isExcluded("cache", true);
    st->check(applied && rootRules && reset && optionalFonts,
              "保存 JSONC 更新编辑器/快捷键/文件排除缓存，旧内置字体按需可用，根目录和删除设置同步");
    QObject::disconnect(changed);
    docs.close(settingsDoc);
    QFile::remove(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/settings.json");
    for (auto* doc : docs.all())
        docs.close(doc);

    // 功能门面走真实清单线程/Hub；界面迁移后的选择与绘制另在checkWorkbench验收。
    auto& bridge = context.bridge;
    const QString project = QDir::currentPath();
    quint64 session = 0, generation = 0, listingGen = 0, pageRequest = 0, locateRequest = 0;
    bool stale = false, fuzzyDone = false, listed = false, pageReceived = false, located = false;
    FuzzySnapshotData snapshot{};
    FuzzyPageData page{};
    FuzzyLocationData location{};
    QStringList listedPaths;
    const auto fuzzyConnection =
        QObject::connect(&bridge, &CoreBridge::fuzzySnapshot, &bridge, [&](const FuzzySnapshotData& value) {
            if (value.session != session || value.gen != generation) {
                stale = true;
                return;
            }
            if (snapshot.session == session && value.snapshot <= snapshot.snapshot)
                stale = true;
            snapshot = value;
            fuzzyDone = value.done;
        });
    const auto rowsConnection =
        QObject::connect(&bridge, &CoreBridge::fuzzyRows, &bridge, [&](const FuzzyPageData& value) {
            if (value.session != session || value.gen != generation) {
                stale = true;
                return;
            }
            if (value.request == pageRequest) {
                page = value;
                pageReceived = true;
            }
        });
    const auto locateConnection =
        QObject::connect(&bridge, &CoreBridge::fuzzyLocated, &bridge, [&](const FuzzyLocationData& value) {
            if (value.session != session || value.gen != generation) {
                stale = true;
                return;
            }
            if (value.request == locateRequest) {
                location = value;
                located = true;
            }
        });
    const auto listConnection = QObject::connect(&bridge, &CoreBridge::fileList, &bridge,
                                                 [&](quint64 gen, const QStringList& paths, bool done) {
                                                     if (gen == listingGen) {
                                                         listedPaths.append(paths);
                                                         listed |= done;
                                                     }
                                                 });
    const auto fetch = [&](quint64 version, quint32 start, quint32 count = 128) {
        pageReceived = false;
        pageRequest = bridge.requestFuzzyRows(session, generation, version, start, count);
        return waitUntil([&] { return pageReceived; });
    };
    const auto locate = [&](quint64 version, const QString& id) {
        located = false;
        locateRequest = bridge.locateFuzzyItem(session, generation, version, id);
        return waitUntil([&] { return located; });
    };
    const QJsonArray entries{
        QJsonObject{{"id", "cmd:test"}, {"kind", "command"}, {"title", "palette-contract command"}},
        QJsonObject{{"id", "theme:test"}, {"kind", "theme"}, {"title", "palette-contract theme"}}};
    session = bridge.openFuzzy(project);
    generation = bridge.queryFuzzy(session, "palette-contract", entries);
    generation = bridge.queryFuzzy(session, "", entries);
    listingGen = bridge.listFiles(project);
    const bool received = waitUntil([&] { return fuzzyDone && listed; });
    QStringList matchedFiles;
    QList<FuzzyRowData> rows;
    bool pagesValid = received;
    for (quint32 start = 0; pagesValid && start < snapshot.total; start += 128) {
        pagesValid &= fetch(snapshot.snapshot, start, 1000) && !page.stale && page.total == snapshot.total &&
                      page.start == start && page.rows.size() <= 128;
        rows.append(page.rows);
    }
    bool command = false, theme = false;
    for (const auto& item : rows) {
        command |= item.id == "cmd:test" && item.kind == FuzzyKind::Command;
        theme |= item.id == "theme:test" && item.kind == FuzzyKind::Theme;
        if (item.kind == FuzzyKind::File)
            matchedFiles.append(item.title);
    }
    matchedFiles.sort();
    listedPaths.sort();
    const bool threeSources = pagesValid && rows.size() == snapshot.total && command && theme &&
                              matchedFiles == listedPaths && matchedFiles.contains("app/editor/EditorView.cpp") &&
                              snapshot.error.isEmpty();
    const bool indexed = !rows.isEmpty() && locate(snapshot.snapshot, rows.last().id) && !location.stale &&
                         location.found && location.row == snapshot.total - 1;
    const auto oldVersion = snapshot.snapshot;
    fuzzyDone = false;
    generation = bridge.queryFuzzy(session, "palette-contract", entries);
    const bool newQuery = waitUntil([&] { return fuzzyDone; });
    const bool expired = newQuery && fetch(oldVersion, 0) && page.stale && page.rows.isEmpty() &&
                         locate(oldVersion, "cmd:test") && location.stale && !location.found &&
                         locate(snapshot.snapshot, "missing-id") && !location.stale && !location.found;
    bridge.closeFuzzy(session);
    session = bridge.openFuzzy({});
    fuzzyDone = false;
    generation = bridge.queryFuzzy(session, "palette-contract", entries);
    const bool reopened = waitUntil([&] { return fuzzyDone; }) && snapshot.total == 2;
    fuzzyDone = false;
    generation = bridge.queryFuzzy(session, "palette-contract", QJsonArray{entries.first()});
    const bool sourceUpdated = waitUntil([&] { return fuzzyDone; }) && snapshot.total == 1;
    bridge.closeFuzzy(session);
    session = bridge.openFuzzy(project + "/CMakeLists.txt");
    fuzzyDone = false;
    generation = bridge.queryFuzzy(session, "palette-contract", entries);
    const bool scanError = waitUntil([&] { return fuzzyDone; }) && !snapshot.error.isEmpty() && snapshot.total == 2;
    bridge.closeFuzzy(session);
    session = bridge.openFuzzy({});
    generation = bridge.queryFuzzy(session, "palette-contract", entries);
    bridge.closeFuzzy(session);
    session = bridge.openFuzzy({});
    fuzzyDone = false;
    generation = bridge.queryFuzzy(session, "nothing-matches", entries);
    const bool closed = waitUntil([&] { return fuzzyDone; }) && snapshot.total == 0;
    bridge.closeFuzzy(session);
    QObject::disconnect(fuzzyConnection);
    QObject::disconnect(rowsConnection);
    QObject::disconnect(locateConnection);
    QObject::disconnect(listConnection);
    st->check(threeSources && indexed && expired && reopened && sourceUpdated && scanError && closed && !stale,
              "后台三源完整快照按128行交付与id定位，清单共存，过期页/定位及换代关闭隔离");
}

void checkFileLifecycle(State* st, const AppContext& context, MainWindow& window)
{
    auto& events = *window.fileEvents();
    auto& docs = context.documents;
    int nativeBatches = 0;
    const auto nativeConnection =
        QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject&) { ++nativeBatches; });
    const auto disconnectNative = qScopeGuard([&] { QObject::disconnect(nativeConnection); });
    QTemporaryDir temp;
    switchWorkspace(context.workspace, context.documents, temp.path());
    QFile file(temp.filePath("watch.py"));
    writeFile(file, "first\nsecond\n");
    auto* doc = docs.open(file.fileName());
    auto* e = doc->view();
    e->sci(SCI_GOTOPOS, 3);
    writeFile(file, "external\nsecond\n");
    const bool clean = waitUntil([&] { return buffer(e) == "external\nsecond\n"; }) && e->sci(SCI_GETCURRENTPOS) == 3;
    e->sci(SCI_APPENDTEXT, 4, sptr_t("mine"));
    int conflicts = 0;
    const auto connection = QObject::connect(doc, &Document::externalChange, &docs, [&] { ++conflicts; });
    // 确认经过真实 notify 批次，不能另加 Qt 监听替产品完成通知。
    const int beforeConflict = nativeBatches;
    QSaveFile external(file.fileName());
    external.open(QIODevice::WriteOnly);
    external.write("disk version\n");
    const bool externalCommitted = external.commit();
    if (!externalCommitted) {
        const auto error = GetLastError();
        qWarning() << "外改原子替换未成功" << external.errorString() << "Win32" << error;
    }
    // 写入没发生就立即判此阶段失败；仍运行后面的独立会话和大文件检查。
    const bool dirty = externalCommitted &&
                       waitUntil([&] { return conflicts > 0 && nativeBatches > beforeConflict; }) &&
                       buffer(e).endsWith("mine");
    if (!dirty)
        qWarning() << "外改诊断：等待后" << doc->isModified() << buffer(e) << readFile(file.fileName())
                   << externalCommitted;
    QApplication::processEvents();
    const bool once = conflicts == 1;
    docs.keepMine(doc);
    const bool kept = doc->isModified() && buffer(e).endsWith("mine") && readFile(file.fileName()) == "disk version\n";
    docs.reload(doc);
    const bool reloaded = !doc->isModified() && buffer(e) == "disk version\n";
    QFile::remove(file.fileName());
    const bool deleted = waitUntil([&] { return doc->isDeleted(); });
    writeFile(file, "recreated\n");
    const bool recreated = waitUntil([&] { return !doc->isDeleted() && buffer(e) == "recreated\n"; });
    e->sci(SCI_APPENDTEXT, 4, sptr_t("mine"));
    QFile::remove(file.fileName());
    const bool dirtyDeleted = waitUntil([&] { return doc->isDeleted(); });
    const int conflictsBeforeRestore = conflicts;
    writeFile(file, "restored disk version\n");
    // 未保存文件恢复到磁盘时仍有冲突，提示一次但不能覆盖本地缓冲。
    const bool dirtyRestored = dirtyDeleted && waitUntil([&] { return !doc->isDeleted(); }) &&
                               conflicts == conflictsBeforeRestore + 1 && doc->isModified() &&
                               buffer(e) == "recreated\nmine";
    docs.reload(doc);
    QSaveFile replaced(file.fileName());
    replaced.open(QIODevice::WriteOnly);
    replaced.write("atomic replacement\n");
    const bool atomicCommitted = replaced.commit();
    if (!atomicCommitted) {
        const auto error = GetLastError();
        qWarning() << "外改第二次原子替换未成功" << replaced.errorString() << "Win32" << error;
    }
    const bool atomic = atomicCommitted && waitUntil([&] { return buffer(e) == "atomic replacement\n"; });
    writeFile(file, "watched again\n");
    const bool watchedAgain = waitUntil([&] { return buffer(e) == "watched again\n"; });
    // 成功保存后立刻继续编辑；等目标 rename 真正到达，不能用“尚无通知”证明无冲突。
    bool savedEcho = false;
    const auto saveEchoConnection =
        QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject& batch) {
            for (const auto& value : batch.value("changes").toArray()) {
                const auto change = value.toObject();
                savedEcho |= change.value("kind") == "rename" && change.value("oldPath") == file.fileName();
            }
        });
    const QFileInfo beforeSave(file.fileName());
    const auto oldMtime = beforeSave.lastModified();
    const auto oldSize = beforeSave.size();
    const int beforeSaveConflicts = conflicts;
    e->sci(SCI_APPENDTEXT, 6, sptr_t("saved\n"));
    const QByteArray savedBytes = buffer(e);
    const bool saved = docs.save(doc);
    const QFileInfo afterSave(file.fileName());
    const bool baselineChanged = afterSave.size() != oldSize && afterSave.lastModified() != oldMtime;
    e->sci(SCI_APPENDTEXT, 7, sptr_t("pending"));
    const bool echoIgnored = saved && waitUntil([&] { return savedEcho; }) && baselineChanged &&
                             doc->path() == file.fileName() && !doc->isDeleted() && doc->isModified() &&
                             conflicts == beforeSaveConflicts && buffer(e) == savedBytes + "pending" &&
                             readFile(file.fileName()) == savedBytes;
    e->sci(SCI_UNDO);
    const bool noReload = buffer(e) == savedBytes && e->sci(SCI_CANUNDO);
    QObject::disconnect(saveEchoConnection);
    docs.reload(doc);
    // Windows 大小写改名旧拼写仍能查询到，必须优先迁移而不是当作自保存回声。
    const QString casePath = temp.filePath("WATCH.py");
    const bool caseForward = MoveFileExW(reinterpret_cast<LPCWSTR>(file.fileName().utf16()),
                                         reinterpret_cast<LPCWSTR>(casePath.utf16()), 0) &&
                             waitUntil([&] { return doc->path() == casePath; });
    const bool caseRenamed = caseForward &&
                             MoveFileExW(reinterpret_cast<LPCWSTR>(casePath.utf16()),
                                         reinterpret_cast<LPCWSTR>(file.fileName().utf16()), 0) &&
                             waitUntil([&] { return doc->path() == file.fileName(); });
    if (!echoIgnored || !noReload || !caseRenamed)
        qWarning() << "安全保存 echo/baseline/noReload/caseRename" << echoIgnored << baselineChanged << noReload
                   << caseRenamed << doc->path() << conflicts << beforeSaveConflicts;
    const QString oldDir = temp.filePath(QStringLiteral("中文 old")),
                  newDir = temp.filePath(QStringLiteral("中文 new"));
    QDir().mkpath(oldDir + "/nested");
    QFile movedFile(oldDir + "/nested/move.py");
    writeFile(movedFile, "rename buffer\n");
    auto* treePanel = window.sidebar()->fileTree();
    QSet<const QFileSystemModel*> observedModels, loadedModels;
    QList<QMetaObject::Connection> loadingConnections;
    auto observeModels = [&] {
        for (auto* model : treePanel->findChildren<QFileSystemModel*>()) {
            if (observedModels.contains(model))
                continue;
            observedModels.insert(model);
            loadingConnections.append(
                QObject::connect(model, &QFileSystemModel::directoryLoaded, treePanel, [&, model](const QString& path) {
                    if (QDir::cleanPath(path) == oldDir + "/nested")
                        loadedModels.insert(model);
                }));
        }
    };
    observeModels();
    auto* movedDoc = docs.open(movedFile.fileName());
    int renameConflicts = 0;
    const auto renameConflict =
        QObject::connect(movedDoc, &Document::externalChange, movedDoc, [&] { ++renameConflicts; });
    const auto movedId = movedDoc->id();
    movedDoc->view()->sci(SCI_APPENDTEXT, 4, sptr_t("mine"));
    movedDoc->view()->sci(SCI_GOTOPOS, 3);
    // 打开标签会让 Qt 异步枚举子目录；先等夹具装载完成，再制造真正的外部改名。
    // 枚举尚未结束时 Windows 可拒绝移动父目录，这不是文档路径映射的验收输入。
    const bool treePrepared = waitUntil([&] {
        observeModels();
        return loadedModels.contains(treePanel->fileSystemModel());
    });
    for (const auto& connection : loadingConnections)
        QObject::disconnect(connection);
    const bool renamed = treePrepared && QDir().rename(oldDir, newDir) &&
                         waitUntil([&] { return movedDoc->path() == newDir + "/nested/move.py"; }) &&
                         movedDoc->id() == movedId && movedDoc->isModified() &&
                         buffer(movedDoc->view()) == "rename buffer\nmine" &&
                         movedDoc->view()->sci(SCI_GETCURRENTPOS) == 3;
    const bool savedNewPath = renamed && docs.save(movedDoc) &&
                              readFile(newDir + "/nested/move.py") == "rename buffer\nmine" &&
                              !QFileInfo::exists(movedFile.fileName());
    // 不先手工展开：验证打开文档自动展开的目录也会被真实 rename 通知重建，不能残留旧节点。
    auto* tree = window.sidebar()->fileTree()->findChild<QTreeView*>("FileTree");
    const bool treeRenamed =
        renamed && waitUntil([&] {
            const auto* model = window.sidebar()->fileTree()->fileSystemModel();
            const auto rootIndex = model->index(temp.path());
            QStringList names;
            for (int row = 0; row < model->rowCount(rootIndex); ++row)
                names.append(model->fileName(model->index(row, 0, rootIndex)));
            const auto current = tree->currentIndex();
            return names.contains(QStringLiteral("中文 new")) && !names.contains(QStringLiteral("中文 old")) &&
                   current.data() == "move.py" && current.parent().parent().data() == QStringLiteral("中文 new") &&
                   tree->isExpanded(current.parent()) && tree->isExpanded(current.parent().parent());
        });
    if (!treeRenamed) {
        const auto current = tree->currentIndex();
        qWarning() << "树 rename 当前路径/父/祖父/展开" << current.data() << current.parent().data()
                   << current.parent().parent().data() << tree->isExpanded(current.parent())
                   << tree->isExpanded(current.parent().parent()) << movedDoc->path();
    }
    if (!renamed || !savedNewPath)
        qWarning() << "rename path/id/modified/cursor/content/save" << renamed << savedNewPath << movedDoc->path()
                   << movedDoc->id() << movedDoc->isModified() << movedDoc->view()->sci(SCI_GETCURRENTPOS)
                   << buffer(movedDoc->view()) << "externalConflicts" << renameConflicts
                   << window.statusBar()->message();
    QObject::disconnect(renameConflict);
    docs.close(movedDoc);
    docs.setCurrent(doc);
    const bool lifecycle = externalCommitted && clean && dirty && once && kept && reloaded && deleted && recreated &&
                           dirtyRestored && atomic && watchedAgain && echoIgnored && noReload && caseRenamed &&
                           renamed && savedNewPath && treeRenamed;
    if (!lifecycle)
        qWarning() << "外改各阶段 clean/dirty/once/kept/reloaded/deleted/recreated/atomic/rewatch" << clean << dirty
                   << once << kept << reloaded << deleted << recreated << atomic << watchedAgain << "notifications"
                   << conflicts << nativeBatches;
    const bool nativeDelivered = waitUntil([&] { return nativeBatches > 0; });
    st->check(lifecycle && nativeDelivered,
              "外部修改：干净重载保光标、一次写入只提示一次、冲突选择、删除重建及原子替换重监听");
    QObject::disconnect(connection);

    QFile lazy(temp.filePath("lazy.py"));
    writeFile(lazy, "lazy old\n");
    auto* lazyDoc = docs.open(lazy.fileName());
    docs.setCurrent(doc);
    e->sci(SCI_SETTEXT, 0, sptr_t(QByteArray("line\n").repeated(100).constData()));
    docs.save(doc);
    e->sci(SCI_GOTOPOS, 50);
    e->sci(SCI_SETFIRSTVISIBLELINE, 6);
    const int visible = int(e->sci(SCI_GETFIRSTVISIBLELINE));
    docs.move(1, 0);
    const bool persisted = waitUntil([&] {
        const auto saved =
            context.session.value("workspace.tabs").toObject().value(temp.path().toCaseFolded()).toObject();
        const auto tabs = saved.value("tabs").toArray();
        return saved.value("active").toInt(-1) == 1 && tabs.size() == 2 &&
               tabs[1].toObject().value("path") == file.fileName() &&
               tabs[1].toObject().value("cursor").toInt() == 50 &&
               tabs[1].toObject().value("firstLine").toInt() == visible;
    });
    docs.restoreSession();
    doc = docs.current();
    lazyDoc = docs.all().first();
    const bool restored = doc && doc->path() == file.fileName() && doc->view()->sci(SCI_GETCURRENTPOS) == 50 &&
                          doc->view()->sci(SCI_GETFIRSTVISIBLELINE) == visible &&
                          lazyDoc->view()->sci(SCI_GETLENGTH) == 0;
    writeFile(lazy, "changed before activation\n");
    docs.setCurrent(lazyDoc);
    const bool lazyLoaded = buffer(lazyDoc->view()) == "changed before activation\n";
    QTemporaryDir another;
    switchWorkspace(context.workspace, context.documents, another.path());
    const bool oldSessionCommitted = sessionIdle(context.session);
    switchWorkspace(context.workspace, context.documents, temp.path());
    const bool reopened = oldSessionCommitted && docs.current() && docs.current()->path() == lazy.fileName();
    for (int index = 0; index < 11; ++index) {
        const QString dir = another.filePath(QString::number(index));
        QDir().mkdir(dir);
        switchWorkspace(context.workspace, context.documents, dir);
    }
    const bool recentBounded =
        sessionIdle(context.session) && context.session.value("workspace.recent").toArray().size() == 10;
    switchWorkspace(context.workspace, context.documents, temp.path());

    // 无效的最近目录不触发切换；调用方仍能恢复无工作区会话中的真实文件。
    Session fallbackSession(temp.filePath("fallback-state.json"));
    const QJsonObject fallbackTab{{"path", file.fileName()}, {"cursor", 3}, {"firstLine", 0}};
    fallbackSession.setValue("workspace.tabs",
                             QJsonObject{{"", QJsonObject{{"tabs", QJsonArray{fallbackTab}}, {"active", 0}}}});
    const bool fallbackPrepared = sessionIdle(fallbackSession);
    Workspace fallbackWorkspace(fallbackSession, context.settings);
    Documents fallbackDocuments(context.themes, context.settings, fallbackWorkspace, fallbackSession);
    int rootChanges = 0;
    QObject::connect(&fallbackWorkspace, &Workspace::rootChanged, &fallbackDocuments, [&] { ++rootChanges; });
    const bool openedMissing = switchWorkspace(fallbackWorkspace, fallbackDocuments, temp.filePath("missing-workspace")) != Workspace::SwitchOutcome::Failed;
    if (!openedMissing)
        fallbackDocuments.restoreSession();
    const auto* recovered = fallbackDocuments.current();
    const bool fallback = fallbackPrepared && !openedMissing && rootChanges == 0 &&
                          fallbackWorkspace.root().isEmpty() && recovered && recovered->path() == file.fileName() &&
                          buffer(recovered->view()).startsWith("line\n") &&
                          recovered->view()->sci(SCI_GETCURRENTPOS) == 3;
    const bool openedRoot = switchWorkspace(fallbackWorkspace, fallbackDocuments, temp.path()) == Workspace::SwitchOutcome::Switched;
    const bool sameRoot = switchWorkspace(fallbackWorkspace, fallbackDocuments, temp.path()) == Workspace::SwitchOutcome::Unchanged;
    const bool rejectedFile = switchWorkspace(fallbackWorkspace, fallbackDocuments, file.fileName()) == Workspace::SwitchOutcome::Failed;
    const bool openResult =
        openedRoot && sameRoot && rejectedFile && rootChanges == 1 && fallbackWorkspace.root() == temp.path();
    const bool recentFirst = sessionIdle(context.session) &&
                             context.session.value("workspace.recent").toArray().first().toString() == temp.path();
    if (!(persisted && restored && lazyLoaded && reopened && recentBounded && fallback && openResult))
        qWarning() << "会话 persisted/restored/lazy/reopened/recent/fallback/openResult" << persisted << restored
                   << lazyLoaded << reopened << recentBounded << fallback << openResult;
    for (auto* opened : docs.all())
        docs.close(opened);

    QFile large(temp.filePath("large.py"));
    // 本项验证字节阈值，不用密集换行混入行索引的压力测试。
    constexpr auto miB = 1024 * 1024;
    constexpr auto confirmedSize = 50LL * miB + 1;
    const QByteArray block = (QByteArray(1023, 'a') + '\n').repeated(1024);
    large.open(QIODevice::WriteOnly);
    for (int i = 0; i < 10; ++i)
        large.write(block);
    large.putChar('a');
    large.close();
    auto* medium = docs.open(large.fileName());
    const bool plain = medium && medium->languageName() == "纯文本" && !medium->isReadOnly();
    if (medium)
        docs.close(medium);
    large.open(QIODevice::Append);
    for (int i = 0; i < 40; ++i)
        large.write(block);
    large.close();
    qint64 reported = 0;
    const auto notice = QObject::connect(&docs, &Documents::largeFile, &docs, [&](const QString& path, qint64 bytes) {
        if (path == large.fileName())
            reported = bytes;
    });
    // 接线后 MainWindow 会响应 largeFile 弹出模态确认框，自检中自动点击“取消”以走完真实弹窗路径。
    QTimer dismissLarge;
    dismissLarge.setInterval(10);
    QObject::connect(&dismissLarge, &QTimer::timeout, &dismissLarge, [&] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            dismissLarge.stop();
            box->reject();
        }
    });
    dismissLarge.start();
    const bool asked = !docs.open(large.fileName()) && reported == confirmedSize;
    dismissLarge.stop();
    auto* readonly = docs.open(large.fileName(), Documents::Mode::ForceReadOnly);
    bool largeReadOnly = false;
    if (readonly) {
        const auto initial = readonly->view()->sci(SCI_GETLENGTH);
        // 已验证完整打开；缩短重载夹具，只保留证明换行查找和只读模式所需的正文。
        const QByteArray reloaded = "a\nb\n";
        writeFile(large, reloaded);
        docs.reload(readonly);
        auto* view = readonly->view();
        view->sci(SCI_SETTARGETRANGE, 0, reloaded.size());
        const auto match = view->sci(SCI_SEARCHINTARGET, 2, sptr_t("a\n"));
        view->sci(SCI_SETSEL, 0, 2);
        largeReadOnly = readonly->isReadOnly() && readonly->languageName() == "纯文本" &&
                        view->sci(SCI_GETDOCUMENTOPTIONS) == SC_DOCUMENTOPTION_STYLES_NONE &&
                        initial == confirmedSize && view->sci(SCI_GETLENGTH) == reloaded.size() &&
                        match == 0 && view->sci(SCI_GETSELECTIONEND) == 2;
    }
    st->check(plain && asked && largeReadOnly,
              "超过 50 MiB 确认后保留只读、查找与选择，且重载不分配样式缓冲");
    QObject::disconnect(notice);
    if (readonly)
        docs.close(readonly);
    // 最近项目只补这一段真实切换；放在原夹具清理后，最后保留真实项目根。
    const QString project = QDir::currentPath();
    const QString missingRecent = another.filePath("missing-recent");
    const auto selectRecent = [&](const QString& path) {
        bool done = false;
        QString error;
        const auto connection = QObject::connect(&context.workspace, &Workspace::switchFinished, &window,
                                                 [&](Workspace::SwitchOutcome, const QString& message) { error = message; done = true; });
        context.workspace.switchTo(path, docs, &window, Workspace::SwitchSource::Recent);
        const bool finished = waitUntil([&] { return done; });
        QObject::disconnect(connection);
        if (!finished)
            return QStringLiteral("切换未完成：") + path;
        if (!sessionIdle(context.session))
            return QStringLiteral("会话提交失败：") + path;
        return error;
    };
    const bool recentPrepared = QStandardPaths::isTestModeEnabled();
    context.session.setValue("workspace.recent", QJsonArray{project, another.path(), missingRecent});
    const bool recentSwitched = sessionIdle(context.session) && selectRecent(another.path()).isEmpty() &&
                                context.workspace.root() == another.path() &&
                                context.workspace.recent() == QStringList{another.path(), project, missingRecent};
    const auto missingError = selectRecent(missingRecent);
    const bool recentRemoved = missingError == QStringLiteral("工作区不存在：") + missingRecent &&
                               context.workspace.root() == another.path() &&
                               window.statusBar()->message() == missingError &&
                               context.workspace.recent() == QStringList{another.path(), project};
    const bool recentReturned = selectRecent(project).isEmpty() && context.workspace.root() == project;
    st->check(persisted && restored && lazyLoaded && reopened && recentBounded && fallback && openResult &&
                  recentFirst && recentPrepared && recentSwitched && recentRemoved && recentReturned,
              "工作区会话/懒加载恢复、近期上限与启动回退；最近项目切换/失效提示删除/返回真实项目");
    if (!(recentPrepared && recentSwitched && recentRemoved && recentReturned))
        qWarning() << "最近项目 prepared/switched/removed/returned" << recentPrepared << recentSwitched << recentRemoved
                   << recentReturned << missingError << window.statusBar()->message();
}

void checkProjectSearch(State* st, const AppContext& context)
{
    QTemporaryDir temp;
    switchWorkspace(context.workspace, context.documents, temp.path());
    QFile file(temp.filePath("result.py"));
    writeFile(file, QStringLiteral("前言\n😀 猫 needle\n").toUtf8());
    QFile hidden(temp.filePath("cached.pyc"));
    writeFile(hidden, "cache\n");
    context.commands.run("settings.openJson");
    auto* settingsDoc = context.documents.current();
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("{\"files.exclude\":[\"*.pyc\"]}"));
    context.documents.save(settingsDoc);
    bool done = false, listed = false;
    QJsonArray results;
    QStringList paths;
    const auto hits = QObject::connect(&context.bridge, &CoreBridge::searchHits, &context.bridge,
                                       [&](quint64, const QJsonArray& files) {
                                           for (const auto& f : files)
                                               results.append(f);
                                       });
    const auto ended = QObject::connect(&context.bridge, &CoreBridge::searchDone, &context.bridge,
                                        [&](quint64, const QJsonObject&) { done = true; });
    const auto listing = QObject::connect(&context.bridge, &CoreBridge::fileList, &context.bridge,
                                          [&](quint64, const QStringList& batch, bool complete) {
                                              paths.append(batch);
                                              listed |= complete;
                                          });
    context.bridge.startSearch(temp.path(), "needle", {});
    context.bridge.listFiles(temp.path());
    const bool received = waitUntil([&] { return done && listed; });
    bool jumped = false;
    if (!results.isEmpty()) {
        const auto result = results.first().toObject();
        const auto hit = result.value("hits").toArray().first().toObject();
        auto* doc = context.documents.openAt(result.value("path").toString(), hit.value("line").toInt(),
                                             hit.value("col").toInt(), 6);
        const auto range = hit.value("ranges").toArray().first().toArray();
        jumped = doc && doc->view()->sci(SCI_GETSELECTIONSTART) == 16 && range.at(0).toInt() == 5 &&
                 range.at(1).toInt() == 11;
    }
    st->check(received && results.size() == 1 && paths == QStringList{"result.py"} && jumped,
              "真实工作区搜索/文件清单经 Hub 到 Qt；UTF-8 列跳转与 UTF-16 高亮一致");
    QObject::disconnect(hits);
    QObject::disconnect(ended);
    QObject::disconnect(listing);
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("{}"));
    context.documents.save(settingsDoc);
    QFile::remove(settingsDoc->path());
    for (auto* doc : context.documents.all())
        context.documents.close(doc);
}

void checkModifiedConfirmation(State* st, const AppContext& context, MainWindow& window)
{
    auto& docs = context.documents;
    QTemporaryDir temp;
    switchWorkspace(context.workspace, context.documents, temp.path());
    QFile first(temp.filePath("first.py")), second(temp.filePath("second.py"));
    writeFile(first, "first\n");
    writeFile(second, "second\n");
    auto* a = docs.open(first.fileName());
    auto* b = docs.open(second.fileName());
    bool ok = docs.confirmModified(nullptr);
    auto changeBoth = [&] {
        a->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
        b->view()->sci(SCI_APPENDTEXT, 1, sptr_t("y"));
    };
    auto choose = [&](const QString& label) {
        bool displayed = false;
        QTimer click;
        click.setInterval(10);
        QElapsedTimer elapsed;
        elapsed.start();
        QObject::connect(&click, &QTimer::timeout, &click, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!box)
                return;
            displayed = box->text().contains(first.fileName()) && box->text().contains(second.fileName());
            for (auto* button : box->buttons()) {
                if (button->text() == label) {
                    click.stop();
                    button->click();
                    return;
                }
            }
            if (elapsed.elapsed() > 1000)
                box->reject();
        });
        click.start();
        const bool accepted = docs.confirmModified(nullptr);
        ok &= displayed;
        return accepted;
    };
    changeBoth();
    // 真实写共享冲突经保存命令到状态栏，原字节和未保存缓冲都保留。
    const auto original = readFile(second.fileName());
    const HANDLE locked = CreateFileW(reinterpret_cast<LPCWSTR>(second.fileName().utf16()), GENERIC_READ,
                                      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    context.commands.run("file.save");
    ok &= locked != INVALID_HANDLE_VALUE && b->isModified() && readFile(second.fileName()) == original &&
          window.statusBar()->message().startsWith(QStringLiteral("保存失败：")) &&
          window.statusBar()->message().contains("os error 32");
    if (locked != INVALID_HANDLE_VALUE)
        CloseHandle(locked);
    ok &= !choose("取消") && a->isModified() && b->isModified();
    ok &= choose("全部保存") && !a->isModified() && !b->isModified() && readFile(first.fileName()) == "first\nx" &&
          readFile(second.fileName()) == "second\ny";
    changeBoth();
    // 目录占用原文件路径，使真实保存失败；失败后两个缓冲区仍可继续编辑。
    QFile::remove(first.fileName());
    QDir().mkdir(first.fileName());
    ok &= !choose("全部保存") && a->isModified() && b->isModified();
    ok &= !choose("不保存") && a->isModified() && b->isModified();
    const int cursor = int(b->view()->sci(SCI_GETCURRENTPOS));
    // 还原可读取的磁盘文件，确认“不保存”返回时即已恢复内容，而不是留空等待切换。
    QDir().rmdir(first.fileName());
    writeFile(first, "first\nx");
    QFile deletedFile(temp.filePath("deleted.py"));
    writeFile(deletedFile, "deleted\n");
    auto* deletedDoc = docs.open(deletedFile.fileName());
    deletedDoc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("z"));
    QFile::remove(deletedFile.fileName());
    docs.setCurrent(b);
    ok &= choose("不保存") && docs.all().size() == 2 && !a->isModified() && !b->isModified() &&
          buffer(a->view()) == "first\nx" && buffer(b->view()) == "second\ny" &&
          readFile(second.fileName()) == "second\ny";
    QTemporaryDir other;
    switchWorkspace(context.workspace, context.documents, other.path());
    ok &= sessionIdle(context.session);
    switchWorkspace(context.workspace, context.documents, temp.path());
    const auto restored = docs.all();
    ok &= restored.size() == 2 && restored.first()->path() == first.fileName() && docs.current() == restored.last() &&
          docs.current()->path() == second.fileName() && buffer(docs.current()->view()) == "second\ny" &&
          docs.current()->view()->sci(SCI_GETCURRENTPOS) == cursor;
    st->check(ok, "未保存统一确认：取消/保存/失败阻止；不保存立即重载且保留会话，仅关闭已删除文档");
    for (auto* doc : docs.all())
        docs.close(doc);
}

void checkPhaseTwoCore(State* st, const AppContext& context, FileEvents& events)
{
    const QString workspace = QDir::currentPath();
    struct LinkCase {
        QString text, needle, path;
        int line, column;
        bool java;
        TerminalColumnUnit unit = TerminalColumnUnit::UnicodeCharacter;
    };
    const QList<LinkCase> links = {
        {"src/main.go:12:5", "main.go", workspace + "/src/main.go", 12, 5, false, TerminalColumnUnit::Utf8Byte},
        {"manual-2a/go-chinese.go:4:19: undefined: missing", "go-chinese.go", workspace + "/manual-2a/go-chinese.go", 4,
         19, false, TerminalColumnUnit::Utf8Byte},
        {R"(C:\目录\main.py:4)", "main.py", "C:/目录/main.py", 4, 1, false},
        {R"(File "src/中文 文件.py", line 7)", "中文", workspace + "/src/中文 文件.py", 7, 1, false},
        {R"("C:\some dir\file.go":9:3)", "some dir", "C:/some dir/file.go", 9, 3, false, TerminalColumnUnit::Utf8Byte},
        {R"(at app.Main.run(Foo.java:42))", "Foo.java", "Foo.java", 42, 1, true},
        {"src/file.go(8, 2)", "file.go", workspace + "/src/file.go", 8, 2, false, TerminalColumnUnit::Utf8Byte},
        // 使用 Maven 和 Gradle 的真实输出格式，保留带空格的中文路径。
        {"[ERROR] /C:/fixtures/maven/src/main/java/中文 "
         "目录/Foo.java:[2,41] 找不到符号",
         "Foo.java",
         "C:/fixtures/maven/src/main/java/中文 "
         "目录/Foo.java",
         2, 41, false, TerminalColumnUnit::JavacVisualUtf16},
        {"prefix / stray text C:/src/Foo.java:[12,5]", "Foo.java", "C:/src/Foo.java", 12, 5, false,
         TerminalColumnUnit::JavacVisualUtf16},
        {"e: "
         "file:///C:/fixtures/gradle/"
         "build.gradle.kts:2:1: Unresolved reference: missingKestrelSymbol",
         "build.gradle.kts",
         "C:/fixtures/gradle/build.gradle.kts", 2, 1,
         false},
        {"file:///D:/含%20空格/Foo.java:[12,5]", "Foo.java", "D:/含 空格/Foo.java", 12, 5, false,
         TerminalColumnUnit::JavacVisualUtf16},
        {"file:///D:/%E4%B8%AD%E6%96%87.go:4:19", "%E4", "D:/中文.go", 4, 19, false, TerminalColumnUnit::Utf8Byte},
        {"file:///D:/Foo.java?view=1#part", "Foo.java", "D:/Foo.java", 1, 1, false}};
    bool linkOk = true;
    for (const auto& c : links) {
        const auto result = terminalLinkAt(c.text, c.text.indexOf(c.needle), workspace);
        if (result.path != c.path || result.line != c.line || result.column != c.column ||
            result.fileNameOnly != c.java || result.columnUnit != c.unit) {
            linkOk = false;
            qWarning() << "路径解析不符" << c.text << result.path << result.line << result.column
                       << int(result.columnUnit);
        }
    }
    linkOk &= terminalLinkAt("hello world", 2, workspace).path.isEmpty() &&
              terminalLinkAt("file:///D:/bad%ZZ.java:3:1", 19, workspace).path.isEmpty();
    // 同一行移动命中不同链接；工作区改变后相对路径不能沿用旧缓存。
    const QString pair = "src/a.py:3 src/b.py:7";
    linkOk &= terminalLinkAt(pair, 2, workspace).path == workspace + "/src/a.py" &&
              terminalLinkAt(pair, 15, workspace).path == workspace + "/src/b.py" &&
              terminalLinkAt(pair, 2, workspace + "/other").path == workspace + "/other/src/a.py" &&
              terminalLinkAt(pair, 2, {}).path.isEmpty();
    st->check(linkOk, "终端 Go/Windows/Python/Java 路径、空格/中文及行列解析");

    QTemporaryDir temp;
    const QString root = temp.filePath("repo");
    // Git 自检只继承临时配置；退出该检查时恢复原来的值及未设置状态。
    const QByteArray oldSystem = qgetenv("GIT_CONFIG_NOSYSTEM"), oldGlobal = qgetenv("GIT_CONFIG_GLOBAL"),
                     oldTrace = qgetenv("GIT_TRACE2_EVENT");
    const bool hadSystem = qEnvironmentVariableIsSet("GIT_CONFIG_NOSYSTEM"),
               hadGlobal = qEnvironmentVariableIsSet("GIT_CONFIG_GLOBAL"),
               hadTrace = qEnvironmentVariableIsSet("GIT_TRACE2_EVENT");
    const auto restoreConfig = qScopeGuard([&] {
        if (hadSystem)
            qputenv("GIT_CONFIG_NOSYSTEM", oldSystem);
        else
            qunsetenv("GIT_CONFIG_NOSYSTEM");
        if (hadGlobal)
            qputenv("GIT_CONFIG_GLOBAL", oldGlobal);
        else
            qunsetenv("GIT_CONFIG_GLOBAL");
        if (hadTrace)
            qputenv("GIT_TRACE2_EVENT", oldTrace);
        else
            qunsetenv("GIT_TRACE2_EVENT");
    });
    QFile config(temp.filePath("empty-gitconfig"));
    writeFile(config, {});
    qputenv("GIT_CONFIG_NOSYSTEM", "1");
    qputenv("GIT_CONFIG_GLOBAL", config.fileName().toUtf8());
    QFile trace(temp.filePath("git-trace.jsonl"));
    writeFile(trace, {});
    qputenv("GIT_TRACE2_EVENT", trace.fileName().toUtf8());
    QDir().mkpath(root);
    // 和 worker 一样只解析一次；后续 CLI 保留当前 trace/config 环境，仅补 Git 的工具路径。
    QProcess locateGit;
    locateGit.setProgram("git");
    locateGit.setArguments({"--exec-path"});
    locateGit.start();
    const bool located = locateGit.waitForFinished(10000) && locateGit.exitCode() == 0;
    const QString execPath = QString::fromUtf8(locateGit.readAllStandardOutput()).trimmed();
    const QString gitProgram = execPath + "/git.exe";
    if (!located || !QFileInfo::exists(gitProgram)) {
        qWarning() << "定位 Git 失败" << locateGit.errorString() << locateGit.readAllStandardError() << execPath;
        st->check(false, "真实 Git 仓库状态/净行数/磁盘边栏、文件暂存/取消/中文提交与失败反馈");
        return;
    }
    const QDir platform(QDir::cleanPath(execPath + "/../.."));
    QString gitHome = qEnvironmentVariable("HOME");
    if (gitHome.isEmpty()) {
        const QString roamingHome = qEnvironmentVariable("HOMEDRIVE") + qEnvironmentVariable("HOMEPATH");
        gitHome = QFileInfo(roamingHome).isDir() &&
                          QDir::cleanPath(roamingHome)
                                  .compare(QDir::cleanPath(qEnvironmentVariable("SystemRoot") + "/System32"),
                                           Qt::CaseInsensitive) != 0
                      ? roamingHome
                      : qEnvironmentVariable("USERPROFILE");
    }
    const QString gitPath = platform.filePath("bin") + ';' + platform.filePath("../usr/bin") + ';' +
                            (!gitHome.isEmpty() ? gitHome + "/bin;" : "");
    auto cli = [&](const QStringList& args, QByteArray* output = nullptr) {
        QProcess p;
        p.setProgram(gitProgram);
        auto environment = QProcessEnvironment::systemEnvironment();
        // 夹具命令不进入产品 trace；整个产品 Git 场景持续采集，而非只截取热编辑。
        environment.remove("GIT_TRACE2_EVENT");
        environment.insert("PATH", gitPath + environment.value("PATH"));
        environment.insert("MSYSTEM", "MINGW64");
        p.setProcessEnvironment(environment);
        p.setArguments(QStringList{"-C", root, "-c", "core.quotepath=false"} + args);
        p.start();
        const bool ok = waitUntil([&] { return p.state() == QProcess::NotRunning; }, 10000) &&
                        p.error() != QProcess::FailedToStart && p.exitStatus() == QProcess::NormalExit &&
                        p.exitCode() == 0;
        if (output)
            *output = p.readAllStandardOutput();
        if (!ok)
            qWarning() << "临时 Git 命令失败" << args << p.readAllStandardError();
        return ok;
    };
    bool gitOk = cli({"init", "-q", "-b", "main"});
    // 配置是夹具输入，直接附到刚创建的临时仓库，省去四次不验证产品行为的 git config 子进程。
    QFile localConfig(root + "/.git/config");
    gitOk &= localConfig.open(QIODevice::Append);
    localConfig.write("\n[user]\n name = Kestrel Test\n email = kestrel@example.invalid\n"
                      "[maintenance]\n auto = false\n[gc]\n auto = 0\n"
                      "[core]\n autocrlf = false\n hooksPath = " +
                      temp.filePath("hooks").toUtf8() + "\n");
    localConfig.close();
    QDir().mkpath(temp.filePath("hooks"));
    QFile hook(temp.filePath("hooks/pre-commit"));
    writeFile(hook, "#!/bin/sh\nprintf hooked > .git/kestrel-hook-marker\n");
    QFile file(root + "/中文 file.py");
    writeFile(file, "one\ntwo\nthree\n");
    QFile ignore(root + "/.gitignore"), ignored(root + "/ignored.txt");
    const QString burstDir = root + "/ignored-burst";
    QDir().mkpath(burstDir);
    writeFile(ignore, "ignored.txt\nignored-burst\n");
    writeFile(ignored, "must not be marked\n");
    auto& docs = context.documents;
    auto& git = context.git;
    for (auto* doc : docs.all())
        docs.close(doc);
    switchWorkspace(context.workspace, context.documents, root);
    gitOk &= waitUntil([&] { return git.root() == root && git.status().value("state") == "ready"; });
    QJsonObject operation;
    quint64 done = 0;
    const auto connection =
        QObject::connect(&git, &Git::operationFinished, &git, [&](quint64 id, const QJsonObject& result) {
            done = id;
            operation = result;
        });
    auto stage = [&](const QStringList& paths, bool value) {
        const auto id = git.stage(paths, value);
        return id && waitUntil([&] { return done == id; }) && operation.value("ok").toBool();
    };
    // 夹具准备不是防抖验收：等原生通知送达后，用公开刷新冲刷该次 pending timer。
    // 自动刷新仍由下方后台保存、ignored/visible 和 linked worktree 场景验证。
    auto prepareFixture = [&](const QString& path, const std::function<bool()>& action) {
        bool delivered = false;
        const auto observed = QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject& batch) {
            for (const auto& value : batch.value("changes").toArray())
                delivered |= value.toObject().value("path") == path;
        });
        const bool ready = action() && waitUntil([&] { return delivered; });
        QObject::disconnect(observed);
        if (ready)
            git.refresh();
        return ready;
    };
    // 以 Git 自己的进程 trace 计数；等真实回声及操作后状态，再跨过 200 ms 防抖窗口。
    auto oneStatus = [&](const std::function<bool()>& action, const QString& metadata) {
        const auto offset = QFileInfo(trace).size();
        qputenv("GIT_TRACE2_EVENT", trace.fileName().toUtf8());
        bool echo = false, ready = false, operationDone = false;
        QElapsedTimer echoElapsed;
        const auto finish = QObject::connect(&git, &Git::operationFinished, &git,
                                             [&](quint64, const QJsonObject&) { operationDone = true; });
        const auto change = QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject& batch) {
            for (const auto& value : batch.value("changes").toArray()) {
                if (value.toObject().value("path").toString() == root + "/.git/" + metadata) {
                    echo = true;
                    echoElapsed.start();
                }
            }
        });
        const auto status = QObject::connect(&git, &Git::statusChanged, &git, [&](quint64, const QJsonObject& value) {
            ready |= operationDone && value.value("root") == root && value.value("state") == "ready";
        });
        const bool completed = action() && waitUntil([&] { return echo && ready; });
        // 从最后一批真实回声起跨过防抖窗口；status 返回等待与这段观察可重叠，无需再串行等250ms。
        if (completed)
            waitUntil([&] { return echoElapsed.elapsed() >= 210; });
        QObject::disconnect(change);
        QObject::disconnect(status);
        QObject::disconnect(finish);
        int count = 0;
        bool operationStarted = false;
        if (trace.open(QIODevice::ReadOnly)) {
            trace.seek(offset);
            while (!trace.atEnd()) {
                const auto value = QJsonDocument::fromJson(trace.readLine()).object();
                const auto argv = value.value("argv").toArray();
                if (value.value("event") != "start" || !argv.contains(root))
                    continue;
                operationStarted |= argv.contains("add") || argv.contains("commit");
                count += operationStarted && argv.contains("status");
            }
            trace.close();
        }
        qInfo() << "Git 操作 trace status 次数" << metadata << count;
        return completed && operationStarted && count == 1;
    };
    gitOk &= git.status().value("unborn").toBool() && git.status().value("added").isNull();
    auto* doc = docs.open(file.fileName());
    gitOk &= doc && waitUntil([&] { return (doc->view()->sci(SCI_MARKERGET, 0) & (1 << 20)) != 0; });
    // 同一新增文档覆盖untracked→staged→untracked，HEAD无此文件时标记始终保留。
    gitOk &= stage({"中文 file.py"}, true) && stage({"中文 file.py"}, false) && QFileInfo::exists(file.fileName());
    gitOk &= (doc->view()->sci(SCI_MARKERGET, 0) & (1 << 20)) != 0;
    docs.close(doc);
    gitOk &= waitUntil([&] {
        const auto files = git.status().value("files").toArray();
        return std::any_of(files.begin(), files.end(), [](const QJsonValue& value) {
            const auto f = value.toObject();
            return f.value("path") == "中文 file.py" && f.value("x") == "?";
        });
    });
    gitOk &= cli({"add", "."}) && cli({"commit", "-qm", "initial"});
    // 未跟踪文件不参与 HEAD 净行数；有暂存/未暂存但互相抵消时仍须取净值。
    QFile untracked(root + "/untracked.txt");
    writeFile(file, "staged\n");
    gitOk &= cli({"add", "--", "中文 file.py"});
    gitOk &= prepareFixture(file.fileName(), [&] {
        writeFile(file, "one\ntwo\nthree\n");
        return true;
    });
    gitOk &= waitUntil([&] {
        const auto files = git.status().value("files").toArray();
        return files.size() == 1 && files[0].toObject().value("x") == "M" && files[0].toObject().value("y") == "M" &&
               git.status().value("added").toInt(-1) == 0 && git.status().value("deleted").toInt(-1) == 0;
    });
    gitOk &= cli({"restore", "--staged", "--", "中文 file.py"});
    quint64 previewGeneration = 0, completeGeneration = 0;
    const auto previewStatus = QObject::connect(&git, &Git::statusPreview, &git,
        [&](quint64 gen, const QJsonObject& value) {
            if (value.value("countsPending").toBool() && !value.contains("added") &&
                !value.value("files").toArray().isEmpty())
                previewGeneration = gen;
        });
    const auto completeStatus = QObject::connect(&git, &Git::statusChanged, &git,
        [&](quint64 gen, const QJsonObject& value) {
            if (value.value("added").toInt(-1) == 2 && value.value("deleted").toInt(-1) == 1)
                completeGeneration = gen;
        });
    gitOk &= prepareFixture(file.fileName(), [&] {
        writeFile(file, "one\nchanged\nthree\nextra\n");
        return true;
    });
    doc = docs.open(file.fileName());
    gitOk &= doc && waitUntil([&] {
                 return (doc->view()->sci(SCI_MARKERGET, 1) & (1 << 21)) != 0 &&
                        git.status().value("added").toInt() == 2 && git.status().value("deleted").toInt() == 1;
             });
    gitOk &= completeGeneration != 0 && completeGeneration == previewGeneration;
    QObject::disconnect(previewStatus);
    QObject::disconnect(completeStatus);
    // 首次非空 HEAD 基准只读一次；随后的同键 status 不能再次启动 cat-file。
    int coldBaseReads = 0;
    if (trace.open(QIODevice::ReadOnly)) {
        while (!trace.atEnd()) {
            const auto event = QJsonDocument::fromJson(trace.readLine()).object();
            coldBaseReads += event.value("event") == "start" && event.value("argv").toArray().contains("cat-file");
        }
        trace.close();
    }
    qInfo() << "Git 冷基准 trace2 cat-file" << coldBaseReads;
    gitOk &= coldBaseReads == 1;
    // 同一次暂存同时证明命令结果、HEAD 标记保留和操作回声去重。
    gitOk &= oneStatus([&] { return stage({"中文 file.py"}, true); }, "index");
    gitOk &= (doc->view()->sci(SCI_MARKERGET, 1) & (1 << 21)) != 0;
    gitOk &= waitUntil([&] {
        const auto files = git.status().value("files").toArray();
        return !files.isEmpty() && files[0].toObject().value("x") == "M";
    });
    QFile::remove(root + "/.git/kestrel-hook-marker");
    QJsonObject liveDiff;
    const auto live =
        QObject::connect(&git, &Git::diffChanged, &git, [&](quint64, const QJsonObject& value) { liveDiff = value; });
    // 提交后的同一status同时验证：只剩untracked时净行数为0，不再另起准备/刷新循环。
    writeFile(untracked, "not counted\n");
    // 先确认夹具写入的监听批次已消费，再计提交回声；不能把另一用户写入的刷新算成重复。
    gitOk &= waitUntil([&] {
        for (const auto& value : git.status().value("files").toArray())
            if (value.toObject().value("path") == "untracked.txt")
                return true;
        return false;
    });
    gitOk &= oneStatus(
        [&] {
            const auto commit = git.commit(QStringLiteral("验收提交\n\n中文正文"));
            return commit && waitUntil([&] { return done == commit; }) && operation.value("ok").toBool();
        },
        "refs/heads/main");
    gitOk &= readFile(root + "/.git/kestrel-hook-marker") == "hooked";
    // 同一次查询核对提交正文并取得后续 linked worktree 的公共 ref 内容。
    QByteArray message;
    const bool logged = cli({"log", "-1", "--format=%H%n%B"}, &message);
    const QByteArray head = message.left(message.indexOf('\n') + 1);
    gitOk &= logged && message.contains(QStringLiteral("验收提交").toUtf8());
    gitOk &= waitUntil([&] {
        const auto files = git.status().value("files").toArray();
        return files.size() == 1 && files[0].toObject().value("path") == "untracked.txt" &&
               files[0].toObject().value("x") == "?" && git.status().value("added").toInt(-1) == 0 &&
               git.status().value("deleted").toInt(-1) == 0;
    });
    // 提交已得到相同文档的新HEAD基准，直接复用热编辑，不另造磁盘改动及重开夹具。
    gitOk &= waitUntil([&] {
        return liveDiff.value("doc").toInteger() == qint64(doc->id()) &&
               liveDiff.value("headOid") == git.status().value("headOid") &&
               liveDiff.value("hunks").toArray().isEmpty();
    });
    if (doc) {
        // 最新status和对应diff已到达；不用第二次refresh重复读取同一冷基准。
        const auto offset = QFileInfo(trace).size();
        qputenv("GIT_TRACE2_EVENT", trace.fileName().toUtf8());
        doc->view()->sci(SCI_SETTARGETSTART, 4);
        doc->view()->sci(SCI_SETTARGETEND, 12);
        doc->view()->sci(SCI_REPLACETARGET, 0, sptr_t(""));
        doc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
        gitOk &= waitUntil([&] {
            return liveDiff.value("version").toInt() == doc->textVersion() &&
                   (doc->view()->sci(SCI_MARKERGET, 3) & (1 << 20)) != 0 &&
                   (doc->view()->sci(SCI_MARKERGET, 0) & (1 << 22)) != 0;
        });
        // 第二次 dirty 编辑同时覆盖请求前冲刷，第一次仍由真实150ms防抖触发。
        doc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("y"));
        doc->flushTextSync();
        gitOk &= waitUntil([&] { return liveDiff.value("version").toInt() == doc->textVersion(); });
        doc->view()->sci(SCI_UNDO);
        doc->flushTextSync();
        gitOk &= waitUntil([&] { return liveDiff.value("version").toInt() == doc->textVersion(); });
        doc->view()->sci(SCI_REDO);
        doc->flushTextSync();
        gitOk &= waitUntil([&] { return liveDiff.value("version").toInt() == doc->textVersion(); });
        gitOk &= readFile(file.fileName()) == "one\nchanged\nthree\nextra\n";
        int starts = 0;
        if (trace.open(QIODevice::ReadOnly)) {
            trace.seek(offset);
            while (!trace.atEnd()) {
                const auto event = QJsonDocument::fromJson(trace.readLine()).object();
                if (event.value("event") == "start") {
                    ++starts;
                    qInfo() << "热编辑意外进程" << event.value("argv");
                }
            }
            trace.close();
        }
        qInfo() << "Git 热编辑 trace2 start" << starts;
        gitOk &= starts == 0;
        docs.reload(doc);
    }
    QObject::disconnect(live);
    untracked.remove();
    // Git 给出的重命名旧路径必须一并取消暂存，不能留下半个重命名。
    docs.close(doc);
    const QString renamed = root + "/renamed.py";
    // 重命名取消暂存仍经真实入口；准备 index 的步骤不重复测试已覆盖的 stage。
    gitOk &= prepareFixture(renamed, [&] { return cli({"mv", "--", "中文 file.py", "renamed.py"}); });
    gitOk &= waitUntil([&] {
        const auto files = git.status().value("files").toArray();
        return files.size() == 1 && files[0].toObject().value("x") == "R";
    });
    gitOk &= stage({"renamed.py"}, false) && waitUntil([&] {
                 for (const auto& value : git.status().value("files").toArray()) {
                     const auto f = value.toObject();
                     if (f.value("x") != "." && f.value("x") != "?")
                         return false;
                 }
                 return true;
             });
    gitOk &= QFile::rename(renamed, file.fileName());
    doc = docs.open(file.fileName());
    // 保存非活动标签也要刷新净行数，不依赖用户切回该标签。
    QJsonObject ignoredDiff;
    const auto ignoredConnection =
        QObject::connect(&git, &Git::diffChanged, &git, [&](quint64, const QJsonObject& value) {
            if (value.value("path") == "ignored.txt")
                ignoredDiff = value;
        });
    auto* ignoredDoc = docs.open(ignored.fileName());
    gitOk &= ignoredDoc && waitUntil([&] { return !ignoredDiff.isEmpty(); }) && ignoredDiff.value("state") == "ready" &&
             ignoredDoc->view()->sci(SCI_MARKERNEXT, 0, (1 << 20) | (1 << 21) | (1 << 22)) == -1;
    // 同一ignored文档充当非活动标签：保存前一个文档仍必须自动更新磁盘净行数。
    if (doc && ignoredDoc) {
        doc->view()->sci(SCI_APPENDTEXT, 11, sptr_t("background\n"));
        gitOk &= docs.save(doc) && docs.current() == ignoredDoc && waitUntil([&] {
                     return git.status().value("added").toInt() == 1 && git.status().value("deleted").toInt() == 0;
                 });
    }
    // 只修改忽略规则，不改 index；下次 diff 必须重新识别为未跟踪文件。
    ignoredDiff = {};
    gitOk &= prepareFixture(ignore.fileName(), [&] {
        writeFile(ignore, "ignored-burst\n");
        return true;
    });
    docs.setCurrent(nullptr);
    docs.setCurrent(ignoredDoc);
    const bool ignoreReloaded = ignoredDoc && waitUntil([&] {
                                    return ignoredDiff.value("state") == "ready" &&
                                           (ignoredDoc->view()->sci(SCI_MARKERGET, 0) & (1 << 20)) != 0;
                                });
    if (!ignoreReloaded)
        qWarning() << ".gitignore 修改后未跟踪文件标记未更新" << ignoredDiff;
    gitOk &= ignoreReloaded;
    QObject::disconnect(ignoredConnection);
    docs.close(ignoredDoc);
    // 已存在的忽略目录：观察原生批次到达后再跨过 Git 防抖窗口，不能靠没等通知来证明过滤。
    int refreshes = 0;
    bool burstDelivered = false, visibleDelivered = false;
    QStringList refreshCauses;
    const auto batchConnection =
        QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject& batch) {
            for (const auto& value : batch.value("changes").toArray()) {
                const auto change = value.toObject();
                const auto path = change.value("path").toString();
                if (!change.value("ignored").toBool())
                    refreshCauses.append(change.value("kind").toString() + ':' + path);
                if (path == burstDir + "/999.txt")
                    burstDelivered = change.value("ignored").toBool();
                if (path == root + "/visible-refresh.txt")
                    visibleDelivered = true;
            }
        });
    const auto refreshConnection =
        QObject::connect(&git, &Git::statusChanged, &git, [&](quint64, const QJsonObject&) { ++refreshes; });
    // 上一段已等规则刷新后的实际新增标记；沿用该完成状态，不再制造第三次规则修改。
    refreshes = 0;
    refreshCauses.clear();
    for (int i = 0; i < 1000; ++i) {
        QFile burst(burstDir + '/' + QString::number(i) + ".txt");
        writeFile(burst, "ignored\n");
    }
    const bool ignoredBatch = waitUntil([&] { return burstDelivered; });
    // 与操作回声检查一致：跨过产品200ms窗口即可，不再额外多等100ms。
    QElapsedTimer ignoredQuietTimer;
    ignoredQuietTimer.start();
    waitUntil([&] { return ignoredQuietTimer.elapsed() >= 210; });
    const bool ignoredQuiet = ignoredBatch && refreshes == 0;
    QFile visible(root + "/visible-refresh.txt");
    writeFile(visible, "visible\n");
    const bool visibleRefresh = waitUntil([&] { return visibleDelivered && refreshes > 0; }) && refreshes == 1;
    gitOk &= ignoredQuiet && visibleRefresh;
    if (!ignoredQuiet || !visibleRefresh)
        qWarning() << "监听过滤：1000 ignored/no refresh/visible once" << ignoredBatch << ignoredQuiet << refreshes
                   << refreshCauses;
    QObject::disconnect(batchConnection);
    QObject::disconnect(refreshConnection);
    // 真实锁冲突必须返回失败，释放后才由用户发起新的操作。
    QFile lock(root + "/.git/index.lock");
    writeFile(lock, "test");
    const auto failed = git.stage({"中文 file.py"}, true);
    gitOk &= failed && waitUntil([&] { return done == failed; }) && !operation.value("ok").toBool() && !git.busy();
    lock.remove();
    QObject::disconnect(connection);
    int sidebarDiffs = 0, baselines = 0, trees = 0, members = 0, stats = 0;
    if (trace.open(QIODevice::ReadOnly)) {
        while (!trace.atEnd()) {
            const auto event = QJsonDocument::fromJson(trace.readLine()).object();
            const auto argv = event.value("argv").toArray();
            if (event.value("event") == "start" && argv.contains("diff") && !argv.contains("--numstat"))
                ++sidebarDiffs;
            if (event.value("event") == "start") {
                baselines += argv.contains("cat-file");
                trees += argv.contains("ls-tree");
                members += argv.contains("ls-files");
                stats += argv.contains("--numstat");
            }
        }
        trace.close();
    }
    qInfo() << "Git 边栏 trace2 diff" << sidebarDiffs;
    qInfo() << "Git trace2 cat-file/ls-tree/ls-files/numstat" << baselines << trees << members << stats;
    st->check(gitOk && sidebarDiffs == 0, "真实 Git HEAD/缓冲区边栏、热编辑零进程、净行数及暂存/提交/失败反馈");

    // 夹具先准备好，让刷新和 diff 与切出相邻；切出同时覆盖 linked worktree 监听。
    const QString linked = temp.filePath("linked");
    bool linkedOk = cli({"worktree", "add", "-q", "--detach", linked, "HEAD"});
    // 请求旧仓库刷新和 diff 后立刻切换，观察门面而非测试代码过滤 gen。
    bool stale = false;
    const auto statusConnection =
        QObject::connect(&git, &Git::statusChanged, &git, [&](quint64, const QJsonObject& status) {
            if (!status.isEmpty() && !status.value("root").toString().isEmpty() &&
                status.value("root").toString() != context.workspace.root())
                stale = true;
        });
    const auto diffConnection = QObject::connect(&git, &Git::diffChanged, &git, [&](quint64, const QJsonObject& diff) {
        if (diff.value("root").toString() != context.workspace.root())
            stale = true;
    });
    git.refresh();
    // 请求尚在途时切回同一文档，旧有效标记不因激活而清空；随后切仓拒收旧结果。
    docs.setCurrent(nullptr);
    docs.setCurrent(doc);
    // linked worktree 有独立 HEAD/index 和公共 refs；仅由自检使用该工作区例外。
    for (auto* opened : docs.all())
        docs.close(opened);
    switchWorkspace(context.workspace, context.documents, linked);
    const bool linkedReady = waitUntil([&] { return git.root() == linked; });
    int linkedRefreshes = 0;
    bool linkedWatching = false, ownDelivered = false, commonDelivered = false;
    QString ownHeadPath, commonRefPath;
    const auto linkedBatch = QObject::connect(&events, &FileEvents::changed, &events, [&](const QJsonObject& batch) {
        linkedWatching |= batch.value("rescan").toBool();
        for (const auto& value : batch.value("changes").toArray()) {
            const auto path = value.toObject().value("path").toString();
            ownDelivered |= !ownHeadPath.isEmpty() && path == ownHeadPath;
            commonDelivered |= !commonRefPath.isEmpty() && path == commonRefPath;
        }
    });
    const auto linkedStatus =
        QObject::connect(&git, &Git::statusChanged, &git, [&](quint64, const QJsonObject&) { ++linkedRefreshes; });
    // Git ready后更新的监听集合才包含独立gitDir/commonDir；首个root rescan不能代替它。
    const bool registered = linkedReady && waitUntil([&] { return linkedWatching; });
    linkedRefreshes = 0;
    ownHeadPath = git.status().value("gitDir").toString() + "/HEAD";
    QFile linkedHead(ownHeadPath);
    writeFile(linkedHead, "ref: refs/heads/main\n");
    const bool ownHead = registered && waitUntil([&] {
                             return ownDelivered && linkedRefreshes > 0 && git.status().value("branch") == "main";
                         });
    linkedRefreshes = 0;
    commonRefPath = git.status().value("gitCommonDir").toString() + "/refs/heads/watch-check";
    QFile commonRef(commonRefPath);
    writeFile(commonRef, head);
    const bool commonRefs = ownHead && waitUntil([&] { return commonDelivered && linkedRefreshes > 0; });
    linkedOk &= registered && ownHead && commonRefs;
    if (!registered || !ownHead || !commonRefs)
        qWarning() << "linked worktree registered/own HEAD/common refs" << registered << ownHead << commonRefs
                   << git.status();
    QObject::disconnect(linkedBatch);
    QObject::disconnect(linkedStatus);
    // 在上一次切入linked时已验证旧请求拒收；不重复制造一轮相同冷加载。
    for (auto* opened : docs.all())
        docs.close(opened);
    const QString other = temp.filePath("not-repo");
    QDir().mkpath(other);
    switchWorkspace(context.workspace, context.documents, other);
    const bool switched = waitUntil([&] { return git.status().value("state") == "notRepository"; });
    st->check(linkedOk && switched && git.root().isEmpty() && !stale,
              "Git 门面切换工作区后不应用旧仓库状态与 diff，linked worktree 独立 HEAD/公共 refs 刷新");
    QObject::disconnect(statusConnection);
    QObject::disconnect(diffConnection);
    if (hadTrace)
        qputenv("GIT_TRACE2_EVENT", oldTrace);
    else
        qunsetenv("GIT_TRACE2_EVENT");
    switchWorkspace(context.workspace, context.documents, QDir::currentPath());
}

void checkLspInstall(State* st, const AppContext& context)
{
    QTemporaryDir temp;
    if (!temp.isValid()) {
        st->check(false, "LSP 安装临时目录无效：" + temp.errorString());
        return;
    }
    const auto python = QStandardPaths::findExecutable("python");
    // 同一Go夹具分别验证前提探测和安装环境，不联网、不运行真实go install。
    QFile goProbe(temp.filePath("go.cmd"));
    writeFile(goProbe, "@echo off\r\nif not \"%GOTOOLCHAIN%\"==\"local\" exit /b 1\r\n"
                       "if \"%1\"==\"version\" (\r\necho go version go1.99.0 windows/amd64\r\nexit /b 0\r\n)\r\n"
                       "if defined GOFLAGS (\r\necho inherited GOFLAGS 1>&2\r\nexit /b 2\r\n)\r\n"
                       "if defined GOWORK (\r\necho inherited GOWORK 1>&2\r\nexit /b 3\r\n)\r\n"
                       "if not \"%GOSUMDB%\"==\"sum.golang.org\" exit /b 4\r\n"
                       "if not \"%GOPROXY%\"==\"https://kestrel-selftest.invalid\" exit /b 5\r\n"
                       "copy /y \"%~dp0fixture.py\" \"%GOBIN%\\fixture.py\" >nul\r\n");
    QFile goFixture(temp.filePath("fixture.py"));
    writeFile(goFixture, readFile(QDir::current().filePath("core/testdata/lsp_install.py")));
    const auto previousEnvironment = QProcessEnvironment::systemEnvironment();
    const auto restoreEnvironment = qScopeGuard([&] {
        for (const auto* name : {"PATH", "GOFLAGS", "GOWORK", "GOPROXY"}) {
            const auto key = QString::fromLatin1(name);
            if (previousEnvironment.contains(key))
                qputenv(name, previousEnvironment.value(key).toLocal8Bit());
            else
                qunsetenv(name);
        }
    });
    const QByteArray userFlags("-kestrel-invalid-flag"), userWork = temp.filePath("missing.go.work").toLocal8Bit();
    qputenv("PATH", QDir::toNativeSeparators(temp.path()).toLocal8Bit() + ';' + qgetenv("PATH"));
    qputenv("GOFLAGS", userFlags);
    qputenv("GOWORK", userWork);
    qputenv("GOPROXY", "https://kestrel-selftest.invalid");
    const auto archive = temp.filePath("fixture.zip");
    QProcess pack;
    pack.start(python, {"-S", "-c",
                        "import sys,zipfile; z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED); "
                        "z.write(sys.argv[2],'fixture.py'); z.write(sys.argv[2],'clangd_1/bin/fixture.py'); "
                        "z.writestr('clangd_1/lib/clang/1/include/fixture.h','// resource'); z.close()",
                        archive, QDir::current().filePath("core/testdata/lsp_install.py")});
    const bool packaged = pack.waitForFinished(kTimeoutMs) && pack.exitCode() == 0;
    const auto digest = QCryptographicHash::hash(readFile(archive), QCryptographicHash::Sha256).toHex();
    const auto resources = [&](bool bad, bool viaGo) {
        const QJsonObject download{{"localFile", archive},
                                   {"bytes", QFileInfo(archive).size()},
                                   {"archive", "zip"},
                                   {"sha256", QString::fromLatin1(bad ? QByteArray(64, '0') : digest)}};
        QJsonObject entry{{"name", viaGo ? "fixture-go"
                                   : bad ? "fixture-java"
                                         : "fixture-clangd"},
                          {"language", viaGo ? "go"
                                       : bad ? "java"
                                             : "cpp"},
                          {"version", "1"},
                          {"method", viaGo ? "goInstall" : "zip"},
                          {"prerequisite", QJsonObject{{"tool", "go"}, {"major", 1}, {"minor", 99}}},
                          {"command", QJsonArray{python, "-S", "${installDir}/fixture.py"}},
                          {"downloads", viaGo ? QJsonArray{} : QJsonArray{download}}};
        if (viaGo)
            entry["module"] = "kestrel.test/install-fixture@v1.0.0";
        if (!bad && !viaGo) {
            entry["languageAliases"] = QJsonArray{"c"};
            entry["command"] = QJsonArray{python, "-S", "${installDir}/clangd_1/bin/fixture.py"};
        }
        return LspInstallResources{temp.filePath(viaGo ? "go"
                                                 : bad ? "bad"
                                                       : "good"),
                                   QJsonDocument(QJsonArray{entry}).toJson(QJsonDocument::Compact)};
    };
    QStringList failed;
    if (!packaged)
        failed << "打包夹具";
    for (const QString& scenario : {QStringLiteral("good"), QStringLiteral("bad"), QStringLiteral("go")}) {
        const bool bad = scenario == "bad", viaGo = scenario == "go";
        const QString language = viaGo ? "go" : bad ? "java" : "cpp";
        Settings settings;
        const auto res = resources(bad, viaGo);
        CoreBridge bridge(temp.filePath("logs"), settings, res);
        Session session(temp.filePath(scenario + "-state.json"));
        Workspace taskWorkspace(session, settings);
        Documents docs(context.themes, settings, context.workspace, session);
        quint64 installSession = 0;
        QObject::connect(&bridge, &CoreBridge::lspServers, &bridge,
                         [&](quint64 sessionId, const QJsonObject&) { installSession = sessionId; });
        Lsp lsp(bridge, context.workspace, docs, settings);
        Tasks taskContexts(bridge, taskWorkspace, docs, settings, session);
        Git taskGit(bridge, taskWorkspace, docs);
        FileEvents taskFileEvents(bridge, taskWorkspace, settings, docs, taskGit);
        connectTaskRuntime(docs, taskContexts, lsp);
        connectTaskRuntime(taskFileEvents, taskContexts);
        // 经正常configure参数注入“缺省命令”；用户显式无效命令按契约禁止安装，不能用它冒充缺省。
        const bool sessionKnown = waitUntil([&] { return installSession != 0; }, 1000);
        auto options = settings.value("lsp").toObject();
        auto service = options.value(language).toObject();
        service["command"] = QJsonArray{"kestrel-selftest-missing-" + language + "-command"};
        service["commandExplicit"] = false;
        options[language] = service;
        if (!bad && !viaGo)
            options["c"] = service;
        if (sessionKnown)
            bridge.core().lsp_configure(installSession, context.workspace.root().toStdString(),
                                        QJsonDocument(options).toJson(QJsonDocument::Compact).toStdString(), false);
        else
            failed << "安装会话未就绪";
        bool missing = false, ready = false, opened = false, aliasReady = false;
        int earlyCppStatuses = 0;
        bool contextsDelivered = bad || viaGo;
        QJsonObject terminal;
        QObject::connect(&lsp, &Lsp::statusChanged, &lsp, [&](const QJsonObject& value) {
            if (!contextsDelivered && (value.value("language") == "cpp" || value.value("language") == "c"))
                ++earlyCppStatuses;
            if (value.value("language") == "c" && value.value("state") == "ready")
                aliasReady = true;
            if (value.value("language") != language)
                return;
            missing |= value.value("state") == "missing" && value.value("installable").toBool();
            ready |= value.value("state") == "ready";
        });
        QObject::connect(&lsp, &Lsp::diagnosticsChanged, &lsp,
                         [&](const QString&, Document*, const QJsonArray& items) { opened |= !items.isEmpty(); });
        QObject::connect(&lsp, &Lsp::installProgress, &lsp, [&](const QJsonObject& value) {
            if (value.value("phase") == "completed" || value.value("phase") == "failed")
                terminal = value;
        });
        QFile source(temp.filePath(viaGo ? "Fixture.go" : bad ? "Bad.java" : "Good.cpp"));
        writeFile(source, viaGo ? "package fixture\n" : "class Example {}\n");
        auto* doc = docs.open(source.fileName());
        Document* alias = nullptr;
        if (!bad && !viaGo) {
            QFile cFile(temp.filePath("shared.c"));
            writeFile(cFile, "int value;\n");
            alias = docs.open(cFile.fileName());
            // 门面会合并相同清单；用真实Hub回复而不是serversChanged作为处理完成屏障。
            bool serversReplied = false;
            const auto barrier =
                QObject::connect(&bridge, &CoreBridge::lspServers, &bridge, [&](quint64 session, const QJsonObject&) {
                    serversReplied |= session == installSession;
                });
            lsp.refreshServers();
            const bool held = waitUntil([&] { return serversReplied; }, 1000) && earlyCppStatuses == 0;
            QObject::disconnect(barrier);
            contextsDelivered = true;
            // 与main相同的Tasks→Lsp连线；工作区重新打开时先交付记住的上下文。
            switchWorkspace(taskWorkspace, docs, QDir::currentPath());
            if (!held)
                failed << "C/C++上下文到达前提前启动";
        }
        const bool wasMissing = doc && waitUntil([&] { return missing; }, 1000);
        if (wasMissing) {
            lsp.install(language);
            if (alias)
                lsp.install("c");
        }
        const bool finished = wasMissing && waitUntil([&] { return !terminal.isEmpty(); }, 2000);
        const QDir destination(res.serversDir);
        const bool noStaging =
            destination.entryList({".staging-*"}, QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty();
        if (bad) {
            if (!finished || terminal.value("error").toObject().value("kind") != "checksum" || !noStaging ||
                QFileInfo::exists(destination.filePath("fixture-java/1")))
                failed << "坏摘要/残留";
        } else if (!finished || terminal.value("phase") != "completed" ||
                   !waitUntil([&] { return ready && opened && (!alias || aliasReady); }, 2000) || !noStaging ||
                   (alias && (terminal.value("languages").toArray() != QJsonArray{"c", "cpp"} ||
                              !QFileInfo::exists(
                                  destination.filePath("fixture-clangd/1/clangd_1/lib/clang/1/include/fixture.h"))))) {
            failed << (viaGo ? "Go安装隔离GOFLAGS/GOWORK并保留代理：" : "missing→安装→ready/didOpen：") +
                          QString::fromUtf8(QJsonDocument(terminal).toJson(QJsonDocument::Compact));
        }
        if (doc)
            docs.close(doc);
        if (alias)
            docs.close(alias);
    }
    if (qgetenv("GOFLAGS") != userFlags || qgetenv("GOWORK") != userWork)
        failed << "Go安装改动父进程环境";
    st->check(failed.isEmpty(),
              "LSP 离线正常安装入口：缺失后接回文档；坏摘要无半成品；Go安装隔离用户工作区环境 " + failed.join(','));
}

void checkLsp(State* st, const AppContext& context)
{
    QTemporaryDir temp;
    if (!temp.isValid()) {
        st->check(false, QStringLiteral("LSP 临时目录创建失败：%1").arg(temp.errorString()));
        return;
    }
    const QString root = QDir::cleanPath(temp.path());
    QFile module(root + "/go.mod"), source(root + "/main.go");
    writeFile(module, "module kestrel.test/selftest\n\ngo 1.27\n");
    const QByteArray original("package main\n// 中文😀\nfunc answer() int {return 42}\nfunc main(){_=answer()}\n");
    writeFile(source, original);
    auto& docs = context.documents;
    auto& lsp = context.lsp;
    for (auto* doc : docs.all())
        docs.close(doc);
    // 使用普通settings入口传入短闲置时长；不在产品分支中识别自检或环境变量。
    const QString settingsPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/settings.json";
    const bool hadSettings = QFileInfo::exists(settingsPath);
    const QByteArray previous = hadSettings ? readFile(settingsPath) : QByteArray("{}");
    QDir().mkpath(QFileInfo(settingsPath).absolutePath());
    QFile settingsFile(settingsPath);
    // 服务端盘符大小写可不同；用独立 stdio 夹具固定这一输入，随后仍跑真实 gopls 场景。
    // npm风格同名POSIX脚本与CMD并存；省略扩展名时必须实际启动CMD完整路径。
    const auto launcher = root + QStringLiteral("/语言 service");
    QFile posixLauncher(launcher), batchLauncher(launcher + ".cmd");
    writeFile(posixLauncher, "#!/bin/sh\nexit 1\n");
    writeFile(batchLauncher,
              (QStringLiteral("@echo off\r\n\"%1\" -S \"%2\" %*\r\n")
                   .arg(QDir::toNativeSeparators(QStandardPaths::findExecutable("python")),
                        QDir::toNativeSeparators(QDir::current().filePath("core/testdata/lsp_path_case.py"))))
                  .toUtf8());
    const auto fixtureCommand = QJsonArray{launcher};
    writeFile(
        settingsFile,
        QJsonDocument(QJsonObject{{"lsp", QJsonObject{{"go", QJsonObject{{"command", fixtureCommand}}}}}}).toJson());
    auto* fixtureSettings = docs.open(settingsPath);
    bool configured = fixtureSettings && docs.save(fixtureSettings);
    if (fixtureSettings)
        docs.close(fixtureSettings);
    QFile driver(root + "/case-driver.go"), cached(root + "/case-cache.go");
    writeFile(driver, "package main");
    writeFile(cached, "package main");
    // 记录门面每条路径最后一次诊断，覆盖未打开文件旧拼写的撤回。
    QHash<QString, QJsonArray> latestDiagnostics;
    const auto pathDiagnostics = QObject::connect(
        &lsp, &Lsp::diagnosticsChanged, &lsp,
        [&](const QString& path, Document*, const QJsonArray& items) { latestDiagnostics.insert(path, items); });
    bool cacheDelivered = false;
    const auto fixtureDiagnostics =
        QObject::connect(&context.bridge, &CoreBridge::diagnostics, &lsp, [&](quint64, const QJsonObject& value) {
            cacheDelivered |= value.value("path").toString().compare(cached.fileName(), Qt::CaseInsensitive) == 0;
        });
    auto* driverDoc = docs.open(driver.fileName());
    const bool driverMarked =
        driverDoc && waitUntil([&] {
            return cacheDelivered && driverDoc->view()->sci(SCI_INDICATORVALUEAT, INDICATOR_CONTAINER, 0) != 0;
        });
    auto* cachedDoc = docs.open(cached.fileName());
    const bool cachedMarked =
        cachedDoc &&
        waitUntil([&] { return cachedDoc->view()->sci(SCI_INDICATORVALUEAT, INDICATOR_CONTAINER, 0) != 0; }, 1000);
    int nonemptyCachePaths = 0;
    for (auto it = latestDiagnostics.cbegin(); it != latestDiagnostics.cend(); ++it)
        nonemptyCachePaths += it.key().compare(cached.fileName(), Qt::CaseInsensitive) == 0 && !it.value().isEmpty();
    qInfo() << "LSP case-cache 非空诊断路径数" << nonemptyCachePaths;
    QObject::disconnect(pathDiagnostics);
    if (driverDoc)
        driverDoc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
    const bool driverCleared = driverDoc && driverDoc->view()->sci(SCI_INDICATORVALUEAT, INDICATOR_CONTAINER, 0) == 0;
    qInfo() << "LSP 小写盘符诊断：已有文档/缓存补发/编辑清除" << driverMarked << cachedMarked << driverCleared;
    configured &= driverMarked && cachedMarked && driverCleared && nonemptyCachePaths == 1;
    QObject::disconnect(fixtureDiagnostics);
    if (cachedDoc)
        docs.close(cachedDoc);
    if (driverDoc)
        docs.close(driverDoc);
    // 改对应语言 command 后，新的 missing 必须能再次提示；只增加这一条回归断言。
    int missingStatuses = 0, missingMessages = 0;
    const auto missingStatus = QObject::connect(&lsp, &Lsp::statusChanged, &lsp, [&](const QJsonObject& value) {
        missingStatuses += value.value("language") == "go" && value.value("state") == "missing";
    });
    const auto missingMessage = QObject::connect(&lsp, &Lsp::message, &lsp, [&](const QString& value) {
        missingMessages += value.contains(root + "/missing-");
    });
    for (const auto& name : {QStringLiteral("a"), QStringLiteral("b")}) {
        const QJsonArray command{root + "/missing-" + name + ".exe"};
        writeFile(settingsFile,
                  QJsonDocument(QJsonObject{{"lsp", QJsonObject{{"go", QJsonObject{{"command", command}}}}}}).toJson());
        fixtureSettings = docs.open(settingsPath);
        if (fixtureSettings) {
            docs.save(fixtureSettings);
            docs.close(fixtureSettings);
        }
        driverDoc = docs.open(driver.fileName());
        const int expected = name == "a" ? 1 : 2;
        waitUntil([&] { return missingStatuses >= expected; }, 1000);
        if (driverDoc)
            docs.close(driverDoc);
    }
    qInfo() << "LSP missing 状态/提示次数" << missingStatuses << missingMessages;
    configured &= missingStatuses == 2 && missingMessages == 2;
    QObject::disconnect(missingStatus);
    QObject::disconnect(missingMessage);
    writeFile(settingsFile, "{\"editor.formatOnSave\":true,\"lsp\":{\"idleShutdownMinutes\":0.001}}");
    auto* settingsDoc = docs.open(settingsPath);
    configured &= settingsDoc && docs.save(settingsDoc);
    docs.close(settingsDoc);
    // formatOnSave不能拦住未同步给LSP的普通文档或设置文件。
    QFile plain(root + "/plain.txt");
    writeFile(plain, "before");
    auto* plainDoc = docs.open(plain.fileName());
    if (plainDoc)
        plainDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("after"));
    configured &= plainDoc && docs.save(plainDoc) && readFile(plain.fileName()) == "after";
    if (plainDoc)
        docs.close(plainDoc);
    QJsonObject currentStatus, receivedDiagnostic;
    quint64 readyGeneration = 0;
    const auto status = QObject::connect(&lsp, &Lsp::statusChanged, &lsp, [&](const QJsonObject& value) {
        if (value.value("root").toString().compare(root, Qt::CaseInsensitive) == 0) {
            currentStatus = value;
            if (value.value("state") == "ready")
                readyGeneration = quint64(value.value("serverGen").toInteger());
        }
    });
    const auto diagnostics =
        QObject::connect(&context.bridge, &CoreBridge::diagnostics, &lsp, [&](quint64, const QJsonObject& value) {
            if (value.value("path").toString() == source.fileName())
                receivedDiagnostic = value;
        });
    auto* doc = docs.open(source.fileName());
    bool functional = configured && doc;
    if (doc) {
        doc->view()->sci(SCI_SETTEXT, 0, sptr_t("package main\nfunc main(){_=missingName}\n"));
        // 词法器保留号1预填标记；LSP诊断增删不能占用或清掉它。
        doc->view()->sci(SCI_SETINDICATORCURRENT, 1);
        doc->view()->sci(SCI_INDICATORFILLRANGE, 27, 1);
    }
    // 第三方包只装到临时 .venv；离线复用已准备的 wheel，不让普通自检下载依赖。
    QElapsedTimer fixtureTimer, pythonTimer;
    fixtureTimer.start();
    const QString pythonRoot = temp.filePath("python");
    QDir().mkpath(pythonRoot);
    const QString interpreter = pythonRoot + "/.venv/Scripts/python.exe";
    auto uv = [&](const QStringList& arguments) {
        QProcess process;
        process.start("uv", arguments);
        // 只等待夹具进程结束，同时让Go首次同步的150ms定时器和真实诊断照常推进。
        const bool ok = waitUntil([&] { return process.state() == QProcess::NotRunning; }) &&
                        process.error() != QProcess::FailedToStart && process.exitStatus() == QProcess::NormalExit &&
                        process.exitCode() == 0;
        if (!ok)
            qWarning() << "Python 夹具准备失败（需 uv 和缓存 packaging==25.0）" << arguments << process.errorString()
                       << process.readAllStandardError();
        return ok;
    };
    const bool pythonFixture = uv({"venv", "--offline", "--no-project", "--python", "python", pythonRoot + "/.venv"}) &&
                               uv({"pip", "install", "--offline", "--python", interpreter, "packaging==25.0"});
    const auto fixtureMs = fixtureTimer.elapsed();
    QFile pythonMarker(pythonRoot + "/pyproject.toml"), pythonSource(pythonRoot + "/main.py");
    writeFile(pythonMarker, "[project]\nname = \"kestrel-python-selftest\"\nversion = \"0.0.0\"\n");
    const QByteArray pythonText(
        "from packaging.version import Version\nvalue = Version(\"1.2.3\")\nprint(value.major)\n");
    writeFile(pythonSource, pythonText);
    QJsonObject pythonDiagnostic, pythonCompletions;
    QJsonArray pythonDefinitions;
    QString pythonState;
    qint64 pythonReadyMs = -1;
    const auto pythonStatus = QObject::connect(&lsp, &Lsp::statusChanged, &lsp, [&](const QJsonObject& value) {
        if (value.value("language") == "python" &&
            value.value("root").toString().compare(pythonRoot, Qt::CaseInsensitive) == 0) {
            pythonState = value.value("state").toString();
            if (pythonState == "ready")
                pythonReadyMs = pythonTimer.elapsed();
        }
    });
    const auto pythonDiagnostics =
        QObject::connect(&context.bridge, &CoreBridge::diagnostics, &lsp, [&](quint64, const QJsonObject& value) {
            if (value.value("path").toString() == pythonSource.fileName())
                pythonDiagnostic = value;
        });
    Document* pythonDoc = nullptr;
    if (doc) {
        functional &= waitUntil([&] {
            return receivedDiagnostic.value("version").toInt() == doc->textVersion() &&
                   !receivedDiagnostic.value("items").toArray().isEmpty();
        });
        functional &= doc->view()->sci(SCI_EOLANNOTATIONGETTEXT, 1) > 0 &&
                      doc->view()->sci(SCI_INDICATORVALUEAT, INDICATOR_CONTAINER, 27) != 0 &&
                      doc->view()->sci(SCI_INDICATORVALUEAT, 1, 27) != 0;
        // 改Python设置及闲置时长不应重启现有Go实例。
        const auto beforeSettings = readyGeneration;
        writeFile(settingsFile, "{\"editor.formatOnSave\":true,\"lsp\":{\"idleShutdownMinutes\":0.002,\"python\":{"
                                "\"settings\":{\"python\":{\"analysis\":{\"typeCheckingMode\":\"basic\"}}}}}}");
        settingsDoc = docs.open(settingsPath);
        functional &= settingsDoc && docs.save(settingsDoc);
        if (settingsDoc)
            docs.close(settingsDoc);
        // Python设置提交后才打开该文档，避免该次配置变更重启它；首次分析与Go余下场景重叠。
        pythonTimer.start();
        if (pythonFixture)
            pythonDoc = docs.open(pythonSource.fileName());
        docs.setCurrent(doc);
        receivedDiagnostic = {};
        doc->view()->sci(SCI_SETTEXT, 0, sptr_t(original.constData()));
        QJsonObject completionResult, hoverResult;
        QJsonArray locations;
        const auto complete = QObject::connect(&lsp, &Lsp::completionReady, &lsp,
                                               [&](quint64, Document* resultDoc, int, const QJsonObject& value) {
                                                   if (resultDoc == doc)
                                                       completionResult = value;
                                               });
        const auto hovering = QObject::connect(&lsp, &Lsp::hoverReady, &lsp,
                                               [&](quint64, Document* resultDoc, int, const QJsonObject& value) {
                                                   if (resultDoc == doc)
                                                       hoverResult = value;
                                               });
        const auto defining = QObject::connect(&lsp, &Lsp::definitionReady, &lsp,
                                               [&](quint64, Document* resultDoc, int, const QJsonArray& value) {
                                                   if (resultDoc == doc)
                                                       locations = value;
                                               });
        const int position = original.lastIndexOf("answer");
        functional &=
            lsp.completion(doc, position + 3) && lsp.hover(doc, position + 1) && lsp.definition(doc, position + 1);
        // dwellEnd只取消hover；同一文档已发出的补全/定义仍应返回。
        doc->view()->dwellEnd(0, 0);
        functional &= lsp.hover(doc, position + 1) != 0;
        // 请求入口立即冲刷改正后的pending全文；不先串行等另一轮150ms。
        const bool responsesArrived = waitUntil([&] {
            return !completionResult.isEmpty() && !hoverResult.isEmpty() && !locations.isEmpty() &&
                   receivedDiagnostic.value("version").toInt() == doc->textVersion() &&
                   receivedDiagnostic.value("items").toArray().isEmpty();
        });
        if (!responsesArrived)
            qWarning() << "LSP补全/悬停/定义/诊断版本" << completionResult << hoverResult << locations
                       << receivedDiagnostic << doc->textVersion();
        functional &= responsesArrived;
        functional &= readyGeneration == beforeSettings;
        bool found = false;
        for (const auto& item : completionResult.value("items").toArray())
            found |= item.toObject().value("label").toString().contains("answer");
        functional &= found && hoverResult.value("md").toString().contains("answer") && !locations.isEmpty() &&
                      locations.first().toObject().value("path").toString() == source.fileName();
        const auto selections = doc->view()->sci(SCI_GETSELECTIONS);
        int definitionClicks = 0;
        const auto clicked =
            QObject::connect(doc->view(), &EditorView::lspDefinitionRequested, &lsp, [&](int) { ++definitionClicks; });
        const QPointF point = doc->view()->popupAnchor(position) + QPoint(1, 2);
        QMouseEvent click(QEvent::MouseButtonPress, point, doc->view()->mapToGlobal(point), Qt::LeftButton,
                          Qt::LeftButton, Qt::ControlModifier);
        QApplication::sendEvent(doc->view()->viewport(), &click);
        const bool validClickIntercepted = definitionClicks == 1 && doc->view()->sci(SCI_GETSELECTIONS) == selections;
        int fallbackClicks = 0;
        const auto fallback = QObject::connect(doc->view(), &ScintillaEditBase::buttonPressed, &lsp,
                                               [&](QMouseEvent*) { ++fallbackClicks; });
        const QPointF outside(-1, -1);
        QMouseEvent emptyClick(QEvent::MouseButtonPress, outside, doc->view()->mapToGlobal(outside), Qt::LeftButton,
                               Qt::LeftButton, Qt::ControlModifier);
        QApplication::sendEvent(doc->view()->viewport(), &emptyClick);
        functional &= validClickIntercepted && definitionClicks == 1 && fallbackClicks == 1;
        qInfo() << "LSP Ctrl+单击：有效位置拦截/无效位置交回" << validClickIntercepted << fallbackClicks;
        QObject::disconnect(fallback);
        QObject::disconnect(clicked);
        QObject::disconnect(complete);
        QObject::disconnect(hovering);
        QObject::disconnect(defining);
        const int version = doc->textVersion();
        functional &= lsp.format(doc) && waitUntil([&] { return doc->textVersion() != version; });
        functional &= doc->snapshotUtf8() != original;
        doc->view()->sci(SCI_UNDO);
        functional &= doc->snapshotUtf8() == original && readFile(source.fileName()) == original;
        const int emoji = original.indexOf("😀");
        functional &= doc->view()->lspPosition(emoji + 4).value("character").toInt() == 7 &&
                      doc->view()->lspBytePosition({{"line", 1}, {"character", 7}}) == emoji + 4 &&
                      doc->view()->lspBytePosition({{"line", 1}, {"character", 6}}) == -1;
        const QJsonObject invalid{{"range", QJsonObject{{"start", QJsonObject{{"line", 1}, {"character", 0}}},
                                                        {"end", QJsonObject{{"line", 1}, {"character", 7}}}}},
                                  {"text", "x"}};
        functional &=
            !lsp.applyEdits(doc, doc->textVersion(), QJsonArray{invalid, invalid}) && doc->snapshotUtf8() == original;
        // 已ready服务内再开文档必须沿用serverGen，而不是等不存在的第二次ready。
        QFile second(root + "/second.go");
        writeFile(second, "package main\nvar second = anotherMissing\n");
        auto* other = docs.open(second.fileName());
        functional &= other && waitUntil([&] { return other->view()->sci(SCI_EOLANNOTATIONGETTEXT, 1) > 0; });
        if (other)
            docs.close(other);
    }
    if (!functional)
        qWarning() << "LSP功能失败" << currentStatus << receivedDiagnostic;
    st->check(functional, "真实 gopls 打开/诊断改正/补全/悬停/定义及格式化一次撤销");
    docs.setCurrent(pythonDoc);
    const auto pythonComplete = QObject::connect(&lsp, &Lsp::completionReady, &lsp,
                                                 [&](quint64, Document* owner, int, const QJsonObject& value) {
                                                     if (owner == pythonDoc)
                                                         pythonCompletions = value;
                                                 });
    const auto pythonDefine = QObject::connect(&lsp, &Lsp::definitionReady, &lsp,
                                               [&](quint64, Document* owner, int, const QJsonArray& value) {
                                                   if (owner == pythonDoc)
                                                       pythonDefinitions = value;
                                               });
    // 两种语言由独立服务处理；补全先发出，等待与Go的重启/闲置回收重叠。
    const bool pythonCompletionStarted = pythonDoc && lsp.completion(pythonDoc, pythonText.indexOf("value.major") + 6);
    const auto previousGeneration = readyGeneration;
    if (doc)
        lsp.restart(doc);
    bool lifecycle = doc && waitUntil([&] {
                         return readyGeneration > previousGeneration && currentStatus.value("state") == "ready";
                     });
    if (doc) {
        // 重启重放最新全文：重开后的请求不能只凭ready状态冒充可工作。
        QJsonObject replay;
        const auto hover = QObject::connect(
            &lsp, &Lsp::hoverReady, &lsp, [&](quint64, Document*, int, const QJsonObject& result) { replay = result; });
        lifecycle &= lsp.hover(doc, original.lastIndexOf("answer") + 1) &&
                     waitUntil([&] { return replay.value("md").toString().contains("answer"); });
        QObject::disconnect(hover);
        docs.close(doc);
    }
    lifecycle &= waitUntil([&] { return currentStatus.value("state") == "stopped"; });
    if (!lifecycle)
        qWarning() << "LSP生命周期失败" << currentStatus;
    st->check(lifecycle, "真实 gopls 显式重启重放及普通 settings 闲置回收");
    QObject::disconnect(status);
    QObject::disconnect(diagnostics);
    QElapsedTimer pythonTailTimer;
    pythonTailTimer.start();
    // 定义跳转会切标签并取消原文档待发的补全；先等补全，再通过真实界面跳转。
    const bool pythonCompletionArrived =
        pythonCompletionStarted && waitUntil([&] { return !pythonCompletions.isEmpty(); });
    const bool pythonArrived =
        pythonCompletionArrived && lsp.definition(pythonDoc, pythonText.lastIndexOf("Version") + 1) && waitUntil([&] {
            return !pythonDefinitions.isEmpty() &&
                   pythonDiagnostic.value("version").toInt() == pythonDoc->textVersion();
        });
    bool hasMajor = false, venvDefinition = false;
    for (const auto& item : pythonCompletions.value("items").toArray())
        hasMajor |= item.toObject().value("label") == "major";
    for (const auto& item : pythonDefinitions)
        venvDefinition |= item.toObject().value("path").toString().compare(
                              pythonRoot + "/.venv/Lib/site-packages/packaging/version.py", Qt::CaseInsensitive) == 0;
    QObject::disconnect(pythonComplete);
    QObject::disconnect(pythonDefine);
    QObject::disconnect(pythonDiagnostics);
    // 全部关闭后沿用正常短闲置配置回收，再删除临时环境。
    for (auto* opened : docs.all())
        docs.close(opened);
    const bool pythonStopped = !pythonDoc || waitUntil([&] { return pythonState == "stopped"; });
    QObject::disconnect(pythonStatus);
    // 提前启动的总生命周期含重叠时间；余下检查才是此处继续串行等待的开销。
    qInfo() << "basedpyright 夹具/ready/余下检查/服务总 ms" << fixtureMs << pythonReadyMs << pythonTailTimer.elapsed()
            << (pythonTimer.isValid() ? pythonTimer.elapsed() : -1) << "补全/venv定义" << hasMajor << venvDefinition;
    st->check(pythonArrived && hasMajor && venvDefinition && pythonDiagnostic.value("items").toArray().isEmpty() &&
                  pythonStopped,
              "真实 basedpyright 读取根.venv、第三方包补全和定义定位");
    writeFile(settingsFile, previous);
    settingsDoc = docs.open(settingsPath);
    if (settingsDoc) {
        docs.save(settingsDoc);
        docs.close(settingsDoc);
    }
    if (!hadSettings)
        settingsFile.remove();
}

void checkWorkbench(State* st, const AppContext& context, MainWindow& window)
{
    auto& themes = context.themes;
    auto& docs = context.documents;
    themes.setCurrent(QStringLiteral("builtin:shadcn-zinc"));
    window.raise();
    window.activateWindow();
    window.editor()->setFocus();
    QApplication::processEvents();

    // 1. Ctrl+B 收起再展开，恢复收起前的侧栏宽度
    const int beforeW = window.sidebarWidth();
    auto sendCtrl = [](QWidget* target, Qt::Key key, char ctrlChar) {
        QKeyEvent press(QEvent::KeyPress, key, Qt::ControlModifier, QString(QChar(ctrlChar)));
        QApplication::sendEvent(target, &press);
        QKeyEvent release(QEvent::KeyRelease, key, Qt::ControlModifier);
        QApplication::sendEvent(target, &release);
        QApplication::processEvents();
    };
    sendCtrl(window.editor(), Qt::Key_B, 0x02);
    const bool collapsed = !window.isSidebarVisible();
    sendCtrl(window.editor(), Qt::Key_B, 0x02);
    const bool restored = window.isSidebarVisible() && std::abs(window.sidebarWidth() - beforeW) <= 2;
    st->check(collapsed && restored,
              QStringLiteral("Ctrl+B 收起再展开侧栏，宽度恢复：%1 → %2").arg(beforeW).arg(window.sidebarWidth()));

    // 2. 文件树：自创建起 DontWatchForChanges、Workspace::isExcluded 过滤、真实 FileEvents 增删改名更新树与标签、
    // 展开与选中恢复，以及被忽略未展开目录批量创建 1000 文件不触发重建
    FileTreePanel* treePanel = window.sidebar()->fileTree();
    const bool dontWatchInit =
        treePanel->fileSystemModel() && treePanel->fileSystemModel()->testOption(QFileSystemModel::DontWatchForChanges);

    QTemporaryDir wsDir;
    QDir(wsDir.path()).mkdir(QStringLiteral(".git"));
    QDir(wsDir.path()).mkdir(QStringLiteral("ignored_dir"));
    QDir(wsDir.path()).mkdir(QStringLiteral("sub"));
    QFile firstFile(wsDir.filePath(QStringLiteral("first.py")));
    QFile secondFile(wsDir.filePath(QStringLiteral("second.go")));
    QFile keepFile(wsDir.filePath(QStringLiteral("sub/keep.txt")));
    QFile delFile(wsDir.filePath(QStringLiteral("sub/to_delete.txt")));
    QFile renFile(wsDir.filePath(QStringLiteral("sub/to_rename.txt")));
    writeFile(firstFile, "orig1\n");
    writeFile(secondFile, "orig2\n");
    writeFile(keepFile, "keep\n");
    writeFile(delFile, "del\n");
    writeFile(renFile, "ren\n");

    QStringList rescanReasons;
    int rebuildCount = 0;
    QSet<QString> ignoredCreates;
    bool trackEvents = false;
    const QString ignoredPrefix = QDir::cleanPath(wsDir.filePath(QStringLiteral("ignored_dir"))).toLower() + '/';
    const auto feConn =
        QObject::connect(window.fileEvents(), &FileEvents::changed, treePanel, [&](const QJsonObject& batch) {
            if (!trackEvents)
                return;
            if (batch.value(QStringLiteral("rescan")).toBool())
                rescanReasons << batch.value(QStringLiteral("message")).toString();
            for (const QJsonValue& v : batch.value(QStringLiteral("changes")).toArray()) {
                const auto change = v.toObject();
                const QString p = QDir::cleanPath(change.value(QStringLiteral("path")).toString()).toLower();
                if (p.startsWith(ignoredPrefix) && change.value("kind") == "create" && change.value("ignored").toBool())
                    ignoredCreates.insert(p);
            }
        });
    const auto rebuiltConn =
        QObject::connect(treePanel, &FileTreePanel::modelRebuilt, treePanel, [&](qint64) { ++rebuildCount; });

    switchWorkspace(context.workspace, context.documents, wsDir.path());
    context.commands.run(QStringLiteral("settings.openJson"));
    auto* settingsDoc = docs.current();
    settingsDoc->view()->sci(SCI_SETTEXT, 0, sptr_t("{\"files.exclude\":[\"/ignored_dir/\"]}"));
    docs.save(settingsDoc);
    const QString settingsPath = settingsDoc->path();
    trackEvents = true;
    docs.close(settingsDoc);

    auto* fileTree = treePanel->findChild<QTreeView*>("FileTree");
    auto visibleNames = [&] {
        QStringList names;
        const QModelIndex root = fileTree->rootIndex();
        for (int i = 0; i < fileTree->model()->rowCount(root); ++i)
            names << fileTree->model()->index(i, 0, root).data(Qt::DisplayRole).toString();
        return names;
    };
    auto findChildByName = [&](const QModelIndex& parent, const QString& name) {
        const auto* m = fileTree->model();
        for (int i = 0; i < m->rowCount(parent); ++i) {
            const QModelIndex idx = m->index(i, 0, parent);
            if (idx.data(Qt::DisplayRole).toString() == name)
                return idx;
        }
        return QModelIndex();
    };
    auto subChildNames = [&] {
        QStringList children;
        const QModelIndex subIdx = findChildByName(fileTree->rootIndex(), QStringLiteral("sub"));
        if (!subIdx.isValid())
            return children;
        const auto* m = fileTree->model();
        for (int i = 0; i < m->rowCount(subIdx); ++i)
            children << m->index(i, 0, subIdx).data(Qt::DisplayRole).toString();
        return children;
    };
    auto isSubExpanded = [&] {
        const QModelIndex subIdx = findChildByName(fileTree->rootIndex(), QStringLiteral("sub"));
        return subIdx.isValid() && fileTree->isExpanded(subIdx);
    };

    QStringList treeFailed;
    if (!dontWatchInit)
        treeFailed << QStringLiteral("dontWatchInit");

    const bool treeLoaded = waitUntil(
        [&] {
            const QStringList cur = visibleNames();
            return !rescanReasons.isEmpty() && rebuildCount >= 1 && cur.contains(QStringLiteral("first.py")) &&
                   cur.contains(QStringLiteral("sub")) && !cur.contains(QStringLiteral("ignored_dir")) &&
                   !cur.contains(QStringLiteral(".git"));
        },
        5000);
    if (!treeLoaded) {
        treeFailed << QStringLiteral("initialLoad(%1)").arg(visibleNames().join(','));
    } else {
        // 展开 sub 并打开待删除与待改名文件标签，选中 sub/keep.txt 作为恢复基线
        const QModelIndex subIdx = findChildByName(fileTree->rootIndex(), QStringLiteral("sub"));
        fileTree->expand(subIdx);
        const bool subLoaded = waitUntil(
            [&] {
                const QStringList c = subChildNames();
                return c.contains(QStringLiteral("keep.txt")) && c.contains(QStringLiteral("to_delete.txt")) &&
                       c.contains(QStringLiteral("to_rename.txt"));
            },
            5000);
        Document* docDel = docs.open(delFile.fileName());
        Document* docRen = docs.open(renFile.fileName());
        Document* docKeep = docs.open(keepFile.fileName());
        TabBar* treeTabs = window.tabBar();
        const QModelIndex keepIdx =
            findChildByName(findChildByName(fileTree->rootIndex(), QStringLiteral("sub")), QStringLiteral("keep.txt"));
        if (keepIdx.isValid())
            fileTree->setCurrentIndex(keepIdx);

        if (!subLoaded || !docDel || !docRen || !docKeep || !isSubExpanded() ||
            fileTree->currentIndex().data(Qt::DisplayRole).toString() != QStringLiteral("keep.txt")) {
            treeFailed << QStringLiteral("setupSub");
        } else {
            // 1) 在被忽略且未展开的目录（开始前已存在）里创建 1000 个文件，断言树模型实例未重建
            const QFileSystemModel* modelBeforeIgnored = treePanel->fileSystemModel();
            const int rebuildsBeforeIgnored = rebuildCount;
            const qsizetype rescansBeforeIgnored = rescanReasons.size();
            const QString ignoredDir = wsDir.filePath(QStringLiteral("ignored_dir"));
            bool allDelivered = true;
            // 按真实批次确认，避免让原生通知溢出恢复与忽略事件互相干扰。
            for (int end = 250; end <= 1000 && allDelivered; end += 250) {
                for (int i = end - 250; i < end; ++i) {
                    QFile f(ignoredDir + QStringLiteral("/f%1.txt").arg(i));
                    if (!f.open(QIODevice::WriteOnly)) {
                        allDelivered = false;
                        break;
                    }
                }
                allDelivered = allDelivered && waitUntil([&] { return ignoredCreates.size() == end; }, 2000);
            }
            if (!allDelivered || treePanel->fileSystemModel() != modelBeforeIgnored ||
                rebuildCount != rebuildsBeforeIgnored || rescanReasons.size() != rescansBeforeIgnored) {
                treeFailed << QStringLiteral("ignored1000(creates=%1,rebuilds=%2,rescans=%3)")
                                  .arg(ignoredCreates.size())
                                  .arg(rebuildCount - rebuildsBeforeIgnored)
                                  .arg(rescanReasons.mid(rescansBeforeIgnored).join(';'));
            }

            // 2) 在已展开目录创建文件：树更新，展开与选中恢复
            QFile createdFile(wsDir.filePath(QStringLiteral("sub/created.txt")));
            writeFile(createdFile, "new\n");
            const bool createOk =
                waitUntil([&] { return subChildNames().contains(QStringLiteral("created.txt")); }, 5000);
            if (!createOk || !isSubExpanded() ||
                fileTree->currentIndex().data(Qt::DisplayRole).toString() != QStringLiteral("keep.txt")) {
                treeFailed << QStringLiteral("create(%1)").arg(subChildNames().join(','));
            }

            // 3) 删除已开文件：树和已开标签均更新，展开与选中恢复
            QFile::remove(delFile.fileName());
            const bool deleteOk = waitUntil(
                [&] {
                    const int idx = treeTabs->indexOf(docDel->id());
                    return !subChildNames().contains(QStringLiteral("to_delete.txt")) && docDel->isDeleted() &&
                           idx >= 0 && treeTabs->itemAt(idx).deleted;
                },
                5000);
            if (!deleteOk || !isSubExpanded() ||
                fileTree->currentIndex().data(Qt::DisplayRole).toString() != QStringLiteral("keep.txt")) {
                treeFailed << QStringLiteral("delete(del=%1)").arg(docDel->isDeleted());
            }

            // 4) 重命名已开文件：树和已开标签路径/标题均更新，展开与选中恢复，且新模型保持 DontWatchForChanges
            const QString renamedPath = wsDir.filePath(QStringLiteral("sub/renamed.txt"));
            QFile::rename(renFile.fileName(), renamedPath);
            const bool renameOk = waitUntil(
                [&] {
                    const int idx = treeTabs->indexOf(docRen->id());
                    return !subChildNames().contains(QStringLiteral("to_rename.txt")) &&
                           subChildNames().contains(QStringLiteral("renamed.txt")) && !docRen->isDeleted() &&
                           QDir::cleanPath(docRen->path()).compare(QDir::cleanPath(renamedPath), Qt::CaseInsensitive) ==
                               0 &&
                           idx >= 0 && treeTabs->itemAt(idx).title == QStringLiteral("renamed.txt") &&
                           !treeTabs->itemAt(idx).deleted;
                },
                5000);
            const bool dontWatchAfter = treePanel->fileSystemModel() &&
                                        treePanel->fileSystemModel()->testOption(QFileSystemModel::DontWatchForChanges);
            if (!renameOk || !isSubExpanded() ||
                fileTree->currentIndex().data(Qt::DisplayRole).toString() != QStringLiteral("keep.txt") ||
                !dontWatchAfter) {
                treeFailed << QStringLiteral("rename(path=%1,del=%2,dontWatch=%3)")
                                  .arg(QFileInfo(docRen->path()).fileName())
                                  .arg(docRen->isDeleted())
                                  .arg(dontWatchAfter);
            }
        }
        if (docKeep)
            docs.close(docKeep);
        if (docDel)
            docs.close(docDel);
        if (docRen)
            docs.close(docRen);
    }
    QObject::disconnect(feConn);
    QObject::disconnect(rebuiltConn);

    st->check(treeFailed.isEmpty(),
              QStringLiteral("文件树 DontWatchForChanges、排除过滤、真实 FileEvents 增删改名与千文件不重建：%1")
                  .arg(treeFailed.isEmpty() ? QStringLiteral("全部通过") : treeFailed.join(',')));

    // 3. Ctrl+K 在标题栏命令入口下方居中展开、不压暗窗口，经 CoreBridge 分页模糊会话验证三源动作、
    // 换代防误触、同 gen 真实流式保选中、跨页键盘/滚动/6页缓存上限、旧页/关闭重开不执行旧动作及扫描错去重
    QApplication::processEvents();
    const QRect sampleRect(window.width() - 40, 120, 1, 1);
    const QColor beforePx = window.grab(sampleRect).toImage().pixelColor(0, 0);
    sendCtrl(window.editor(), Qt::Key_K, 0x0b);
    QApplication::processEvents();
    CommandPalette* palette = window.commandPalette();
    auto* palDialog = palette->findChild<QWidget*>("CommandDialog");
    auto* palInput = palette->findChild<QLineEdit*>("PaletteInput");
    auto* palList = palette->findChild<QListView*>("PaletteList");
    QWidget* trigger = window.titleBar()->commandTrigger();
    const QRect trigRect(trigger->mapTo(&window, QPoint(0, 0)), trigger->size());
    const QRect dlgRect = palDialog ? palDialog->geometry() : QRect();
    const bool centered = std::abs(dlgRect.center().x() - trigRect.center().x()) <= 1;
    const bool belowTrigger = dlgRect.top() >= trigRect.bottom() && dlgRect.top() <= trigRect.bottom() + 12;
    const bool notDimmed = window.grab(sampleRect).toImage().pixelColor(0, 0) == beforePx;
    const bool listedFile = waitUntil(
        [&] {
            for (int i = 0; i < palList->model()->rowCount(); ++i) {
                if (palList->model()->index(i, 0).data(Qt::DisplayRole).toString() == QStringLiteral("first.py"))
                    return true;
            }
            return false;
        },
        5000);
    // 新查询等待首份元数据期间应清空旧行且 Enter 不触发旧查询动作；结果到达后按 UTF-16 下标高亮并执行命令源
    palette->setQuery(QStringLiteral("项搜"));
    const bool clearedPending = palette->visibleCount() == 0;
    palette->triggerSelected();
    const bool pendingNoTrigger = palette->isOpen() && window.sidebar()->currentPage() != Sidebar::Page::Search;
    const bool cmdMatched = waitUntil(
        [&] {
            return palette->visibleCount() > 0 &&
                   palList->model()->index(0, 0).data(Qt::DisplayRole).toString() == QStringLiteral("切换到项目搜索");
        },
        3000);
    const QList<int> cmdHighlight =
        cmdMatched ? palList->model()->index(0, 0).data(Qt::UserRole + 3).value<QList<int>>() : QList<int>{};
    // Rust 单测已验证 UTF-16 下标数值，自检仅验证经真实入口后高亮位置已传到界面模型。
    const bool cmdHighlightOk = !cmdHighlight.isEmpty();
    palette->triggerSelected();
    QApplication::processEvents();
    const bool cmdRan = !palette->isOpen() && window.sidebar()->currentPage() == Sidebar::Page::Search;

    // 主题源动作：由当前 shadcn-zinc 经命令面板切换到 Tokyo Night（同时满足后续步骤的暗色起点）
    window.openCommandPalette();
    palette->setQuery(QStringLiteral("Tokyo Night"));
    const bool themeMatched = waitUntil(
        [&] {
            return palette->visibleCount() > 0 &&
                   palList->model()->index(0, 0).data(Qt::DisplayRole).toString() == QStringLiteral("Tokyo Night");
        },
        3000);
    palette->triggerSelected();
    const bool themeRan = themeMatched && waitUntil([&] {
                              return !palette->isOpen() && themes.current().id == QStringLiteral("builtin:tokyo-night");
                          });

    // 文件源动作：连续快速修改查询只接受最新 gen，经 fileActivated 打开文档（随后关闭以保持欢迎页起点）
    window.openCommandPalette();
    palette->setQuery(QStringLiteral("zzz_no_such_item_999"));
    palette->setQuery(QStringLiteral("first.py"));
    const bool fileMatched = waitUntil(
        [&] {
            return palette->visibleCount() > 0 &&
                   palList->model()->index(0, 0).data(Qt::DisplayRole).toString() == QStringLiteral("first.py");
        },
        3000);
    palette->triggerSelected();
    const bool fileRan = fileMatched && waitUntil([&] {
                             return !palette->isOpen() && docs.current() &&
                                    QDir::cleanPath(docs.current()->path())
                                            .compare(QDir::cleanPath(firstFile.fileName()), Qt::CaseInsensitive) == 0;
                         });
    if (docs.current())
        docs.close(docs.current());

    // 显式源全量替换 setItems + 跨页缺页动作核验 + 关闭重开/改查询不执行旧动作
    int staleActionCount = 0;
    int targetPageActionCount = 0;
    QList<PaletteItem> pagedExplicit;
    pagedExplicit.reserve(300);
    for (int i = 0; i < 300; ++i) {
        const QString id = QStringLiteral("exp:%1").arg(i);
        const QString title = QStringLiteral("item_%1").arg(i, 3, 10, QLatin1Char('0'));
        pagedExplicit.append({id, QStringLiteral("command"), QStringLiteral("命令"), title, {}, {}, {}, [&, i] {
                                  if (i == 299)
                                      ++targetPageActionCount;
                                  else
                                      ++staleActionCount;
                              }});
    }
    palette->open(pagedExplicit);
    bool explicitOk = waitUntil(
        [&] { return palette->visibleCount() == 300 && palList->model()->index(0, 0).data(Qt::UserRole + 4).toBool(); },
        3000);
    // 键盘 Up 从第 0 行回绕跨页至末行（299，第 2 页）；缺页时 Enter 等待页到达并核验执行
    QKeyEvent keyUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
    QApplication::sendEvent(palInput, &keyUp);
    const bool wrappedToLast = palList->currentIndex().row() == 299;
    palette->triggerSelected();
    const bool uncachedEnterRan = wrappedToLast &&
                                  waitUntil([&] { return !palette->isOpen() && targetPageActionCount == 1; }, 3000) &&
                                  staleActionCount == 0;

    // 缺页/未到快照时改查询或关闭重开：旧页与旧选择不得触发旧动作
    palette->open(pagedExplicit);
    bool cancelStaleOk = waitUntil([&] { return palette->visibleCount() == 300; }, 3000);
    QApplication::sendEvent(palInput, &keyUp); // 跳到未缓存的第 2 页（row 299）
    palette->triggerSelected();                // 进入缺页待核验态
    palette->setQuery(QStringLiteral("item_001"));
    palette->closePalette();
    palette->open({{QStringLiteral("safe:1"),
                    QStringLiteral("command"),
                    QStringLiteral("命令"),
                    QStringLiteral("safe-item"),
                    {},
                    {},
                    {},
                    {}}});
    cancelStaleOk =
        cancelStaleOk &&
        waitUntil(
            [&] {
                return palette->visibleCount() == 1 &&
                       palList->model()->index(0, 0).data(Qt::DisplayRole).toString() == QStringLiteral("safe-item");
            },
            3000) &&
        targetPageActionCount == 1 && staleActionCount == 0;

    palette->setItems({{QStringLiteral("id:1"),
                        QStringLiteral("file"),
                        QStringLiteral("文件"),
                        QStringLiteral("a.py"),
                        QStringLiteral("D:/tmp/a.py"),
                        {},
                        {},
                        {}},
                       {QStringLiteral("id:2"),
                        QStringLiteral("file"),
                        QStringLiteral("文件"),
                        QStringLiteral("b.py"),
                        QStringLiteral("D:/tmp/b.py"),
                        {},
                        {},
                        {}},
                       {QStringLiteral("id:3"),
                        QStringLiteral("command"),
                        QStringLiteral("命令"),
                        QStringLiteral("c.py"),
                        {},
                        {},
                        {},
                        {}}});
    explicitOk = explicitOk && waitUntil([&] { return palette->visibleCount() == 3; }, 3000);

    // 低项 #6：扫描出错时同一会话多次按键只提示一次
    int scanErrorCount = 0;
    const auto errConn =
        QObject::connect(palette, &CommandPalette::message, palette, [&](const QString&) { ++scanErrorCount; });
    palette->open({{QStringLiteral("id:err"),
                    QStringLiteral("command"),
                    QStringLiteral("命令"),
                    QStringLiteral("keep-item"),
                    {},
                    {},
                    {},
                    {}}},
                  firstFile.fileName());
    bool scanErrOnce = waitUntil([&] { return scanErrorCount == 1 && palette->visibleCount() == 1; }, 3000);
    palette->setQuery(QStringLiteral("keep"));
    scanErrOnce = scanErrOnce && waitUntil([&] { return palette->visibleCount() == 1; }, 3000) && scanErrorCount == 1;
    QObject::disconnect(errConn);

    // 在真实工作区中验证同一查询的快照选中项、分页、滚动和键盘操作。
    quint64 firstSnapVersion = 0;
    quint64 lastSnapVersion = 0;
    bool streamDone = false;
    QString pickedId;
    QString pickedTitle;
    const auto snapConn =
        QObject::connect(&context.bridge, &CoreBridge::fuzzySnapshot, palette, [&](const FuzzySnapshotData& s) {
            if (firstSnapVersion == 0)
                firstSnapVersion = s.snapshot;
            lastSnapVersion = s.snapshot;
            streamDone = s.done;
        });
    palette->open(pagedExplicit, QDir::currentPath());
    // 等待首份元数据且第 0 页加载完成后，向下选中非首项并记录稳定 id
    const bool firstPageReady = waitUntil(
        [&] {
            return firstSnapVersion != 0 && palette->visibleCount() > 10 &&
                   palList->model()->index(5, 0).data(Qt::UserRole + 4).toBool();
        },
        5000);
    if (firstPageReady) {
        QKeyEvent keyDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        for (int step = 0; step < 5; ++step)
            QApplication::sendEvent(palInput, &keyDown);
        pickedId = palList->currentIndex().data(Qt::UserRole + 5).toString();
        pickedTitle = palList->currentIndex().data(Qt::DisplayRole).toString();
    }
    const bool streamFinished = waitUntil(
        [&] {
            if (!streamDone ||
                palette->visibleCount() <= int(CommandPalette::kPageSize) * CommandPalette::kMaxCachedPages)
                return false;
            const QModelIndex cur = palList->currentIndex();
            return cur.isValid() && cur.data(Qt::UserRole + 4).toBool() &&
                   cur.data(Qt::UserRole + 5).toString() == pickedId;
        },
        5000);
    const bool sameGenKeepSelection = firstPageReady && !pickedId.isEmpty() && streamFinished &&
                                      palList->currentIndex().data(Qt::DisplayRole).toString() == pickedTitle;
    QObject::disconnect(snapConn);

    // 用同一会话的真实文件和命令跨过缓存上限，验证所有页可达且末行不截断。
    bool pagedScrollOk = streamFinished;
    const int totalRealRows = palette->visibleCount();
    const int pageCount = (totalRealRows + int(CommandPalette::kPageSize) - 1) / int(CommandPalette::kPageSize);
    for (int pageIdx = 0; pagedScrollOk && pageIdx < pageCount; ++pageIdx) {
        const int row = std::min(totalRealRows - 1, pageIdx * int(CommandPalette::kPageSize));
        palList->scrollTo(palList->model()->index(row, 0), QAbstractItemView::PositionAtTop);
        QApplication::processEvents();
        const bool loaded = waitUntil(
            [&] {
                return palList->model()->index(row, 0).data(Qt::UserRole + 4).toBool() &&
                       !palList->model()->index(row, 0).data(Qt::DisplayRole).toString().isEmpty();
            },
            3000);
        pagedScrollOk = loaded && palette->cachedPageCount() <= CommandPalette::kMaxCachedPages;
    }
    // 验证真实项目末行可达，且键盘 PageUp 跨页有效
    const int lastRow = totalRealRows - 1;
    palList->scrollTo(palList->model()->index(lastRow, 0), QAbstractItemView::PositionAtBottom);
    const bool lastRowOk =
        pagedScrollOk &&
        waitUntil(
            [&] {
                return palList->model()->index(lastRow, 0).data(Qt::UserRole + 4).toBool() &&
                       !palList->model()->index(lastRow, 0).data(Qt::DisplayRole).toString().isEmpty();
            },
            3000) &&
        palette->cachedPageCount() <= CommandPalette::kMaxCachedPages;
    QKeyEvent keyPageUp(QEvent::KeyPress, Qt::Key_PageUp, Qt::NoModifier);
    const int rowBeforePageUp = palList->currentIndex().row();
    QApplication::sendEvent(palInput, &keyPageUp);
    const bool pageUpMoved = rowBeforePageUp == 0 || palList->currentIndex().row() < rowBeforePageUp;

    palette->setQuery(QStringLiteral("EditorView.cpp"));
    const bool realWsOk = waitUntil(
        [&] {
            return palette->visibleCount() > 0 && palList->model()->index(0, 0).data(Qt::DisplayRole).toString() ==
                                                      QStringLiteral("app/editor/EditorView.cpp");
        },
        5000);
    const bool uniformSizesOk = palList->uniformItemSizes();
    palette->closePalette();
    st->check(
        centered && belowTrigger && notDimmed && listedFile && clearedPending && pendingNoTrigger && cmdMatched &&
            cmdHighlightOk && cmdRan && themeRan && fileRan && explicitOk && uncachedEnterRan && cancelStaleOk &&
            sameGenKeepSelection && lastRowOk && pageUpMoved && scanErrOnce && uniformSizesOk && realWsOk,
        QStringLiteral("Ctrl+K 后台分页模糊会话：三源动作(cmd=%1,theme=%2,file=%3)、换代/缺页核验(%4/%5)、"
                       "同gen流式保选中(%6,snaps=%7->%8)、跨页缓存<=6(%9,pages=%10)、扫描错去重(%11)、uniform(%12)")
            .arg(cmdRan)
            .arg(themeRan)
            .arg(fileRan)
            .arg(uncachedEnterRan)
            .arg(cancelStaleOk)
            .arg(sameGenKeepSelection)
            .arg(firstSnapVersion)
            .arg(lastSnapVersion)
            .arg(lastRowOk)
            .arg(pageCount)
            .arg(scanErrorCount)
            .arg(uniformSizesOk));

    // 4. 欢迎页禁用查找 → 打开两文件 → 查找栏阴影边距透传点击 → 未保存标记/切换/保存自身 → Ctrl+W
    // 回到欢迎页并关闭查找栏
    TabBar* tabs = window.tabBar();
    context.commands.run(QStringLiteral("editor.find"));
    context.commands.run(QStringLiteral("editor.replace"));
    const bool welcomeBefore = window.welcomePage()->isVisible() && tabs->isHidden() &&
                               window.breadcrumb()->isHidden() && !window.findBar()->isVisible();
    Document* docA = docs.open(firstFile.fileName());
    Document* docB = docs.open(secondFile.fileName());
    docB->view()->sci(SCI_APPENDTEXT, 5, sptr_t("#mod\n"));
    QApplication::processEvents();
    const int idxB = tabs->indexOf(docB->id());
    const bool dirtyShown = !window.welcomePage()->isVisible() && tabs->isVisible() &&
                            window.breadcrumb()->isVisible() && tabs->count() == 2 && idxB >= 0 &&
                            tabs->itemAt(idxB).modified;

    sendCtrl(window.editor(), Qt::Key_Tab, 0x09);
    const bool switched =
        docs.current() == docA && window.editor() == docA->view() && tabs->currentIndex() == tabs->indexOf(docA->id());

    // U1：查找栏阴影边距的鼠标事件必须落到下方编辑区，不能被查找栏或阴影层吞掉；主题浮层不含系统附加 QGraphicsEffect
    context.commands.run(QStringLiteral("editor.find"));
    QApplication::processEvents();
    FindBar* findBar = window.findBar();
    const QPoint shadowPt = findBar->geometry().topLeft() + QPoint(-4, 8);
    QWidget* hitAtShadow = findBar->parentWidget()->childAt(shadowPt);
    const bool shadowPassThrough =
        findBar->isVisible() && hitAtShadow && (hitAtShadow == docA->view() || docA->view()->isAncestorOf(hitAtShadow));
    ThemeMenu* themeMenu = window.titleBar()->themeMenu();
    themeMenu->popup(window.mapToGlobal(QPoint(40, 40)));
    QApplication::processEvents();
    const bool noMenuShadowEffect = themeMenu->isVisible() && !themeMenu->graphicsEffect();
    themeMenu->close();

    bool savedPrompted = false;
    QTimer clickSave;
    clickSave.setInterval(10);
    QElapsedTimer waitDlg;
    waitDlg.start();
    QObject::connect(&clickSave, &QTimer::timeout, &clickSave, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box)
            return;
        savedPrompted = box->text().contains(QStringLiteral("second.go"));
        for (auto* button : box->buttons()) {
            if (button->text() == QStringLiteral("保存")) {
                clickSave.stop();
                button->click();
                return;
            }
        }
        if (waitDlg.elapsed() > 1000)
            box->reject();
    });
    clickSave.start();
    auto* strip = tabs->findChild<QTabBar*>("TabStrip");
    auto* closeBtnB = qobject_cast<QAbstractButton*>(strip->tabButton(tabs->indexOf(docB->id()), QTabBar::RightSide));
    closeBtnB->click();
    clickSave.stop();
    const bool savedOwn = savedPrompted && tabs->count() == 1 && docs.all().size() == 1 && docs.current() == docA &&
                          readFile(secondFile.fileName()) == "orig2\n#mod\n" &&
                          readFile(firstFile.fileName()) == "orig1\n";

    // 保存对话框退出后，Windows 的窗口激活通知可能尚未送达；快捷键必须在活动编辑器上验证。
    window.raise();
    window.activateWindow();
    window.editor()->setFocus();
    const bool closeFocused =
        waitUntil([&] { return QApplication::activeWindow() == &window && window.editor()->hasFocus(); }, 1000);
    sendCtrl(window.editor(), Qt::Key_W, 0x17);
    const bool closedByKey = closeFocused && tabs->count() == 0 && docs.all().isEmpty() &&
                             window.welcomePage()->isVisible() && tabs->isHidden() && window.breadcrumb()->isHidden() &&
                             !findBar->isVisible();

    // 4.9 / 4.13.3 最近项目、新窗口入口与窗口标题：欢迎页展示预置列表（排除当前工作区）、次要按钮与面板 Ctrl+Enter
    // 调新窗口门面、点击切换 root 及系统窗口标题联动、空列表隐藏
    bool welcomeRecentOk = false;
    {
        QTemporaryDir recentDirA;
        QTemporaryDir recentDirB;
        const QString curRoot = QDir::cleanPath(QDir::fromNativeSeparators(context.workspace.root()));
        const QString instanceRoot =
            QDir::cleanPath(QDir::fromNativeSeparators(context.windows.root()));
        const QString pathA = QDir::cleanPath(QDir::fromNativeSeparators(recentDirA.path()));
        const QString pathB = QDir::cleanPath(QDir::fromNativeSeparators(recentDirB.path()));
        const QJsonValue prevRecent = context.session.value(QStringLiteral("workspace.recent"));
        QList<QStringList> launchedArgs;
        auto prevLauncher =
            context.windows.setProcessLauncher([&](const QString&, const QStringList& args, const QString&) {
                launchedArgs.append(args);
                return true;
            });
        auto waitSwitch = [&](const QString& targetPath) {
            bool done = false;
            Workspace::SwitchOutcome outcome = Workspace::SwitchOutcome::Failed;
            const auto conn = QObject::connect(&context.workspace, &Workspace::switchFinished, &window,
                                               [&](Workspace::SwitchOutcome o, const QString&) {
                                                   outcome = o;
                                                   done = true;
                                               });
            context.workspace.switchTo(targetPath, docs, &window, Workspace::SwitchSource::Recent);
            const bool ok = waitUntil([&] { return done; }, 5000);
            QObject::disconnect(conn);
            return ok && outcome == Workspace::SwitchOutcome::Switched;
        };
        const auto restoreWorkspace = qScopeGuard([&] {
            context.windows.setProcessLauncher(std::move(prevLauncher));
            if (window.commandPalette() && window.commandPalette()->isOpen())
                window.commandPalette()->closePalette();
            if (!instanceRoot.isEmpty() && context.workspace.root().compare(instanceRoot, Qt::CaseInsensitive) != 0)
                waitSwitch(instanceRoot);
            if (!curRoot.isEmpty() && context.workspace.root().compare(curRoot, Qt::CaseInsensitive) != 0)
                switchWorkspace(context.workspace, context.documents, curRoot);
            context.session.setValue(QStringLiteral("workspace.recent"), prevRecent);
            sessionIdle(context.session);
            window.welcomePage()->refreshRecent();
            QApplication::processEvents();
        });
        if (recentDirA.isValid() && recentDirB.isValid() && !curRoot.isEmpty()) {
            const bool titleInitialOk =
                window.windowTitle() == QStringLiteral("%1 — Kestrel").arg(WelcomePage::folderDisplayName(curRoot));
            context.session.setValue(QStringLiteral("workspace.recent"), QJsonArray{curRoot, pathA, pathB});
            const bool presetIdle = sessionIdle(context.session);
            window.welcomePage()->refreshRecent();
            QApplication::processEvents();
            const auto rows = window.welcomePage()->findChildren<QPushButton*>(QStringLiteral("WelcomeRecentRow"));
            const auto newWinBtns =
                window.welcomePage()->findChildren<QToolButton*>(QStringLiteral("WelcomeRecentNewWindowBtn"));
            const bool listMatch = presetIdle && rows.size() == 2 && newWinBtns.size() == 2 &&
                                   rows[0]->property("recentPath").toString() == pathA &&
                                   rows[1]->property("recentPath").toString() == pathB &&
                                   newWinBtns[1]->property("recentPath").toString() == pathB;
            // 欢迎页“在新窗口打开”次要按钮
            bool welcomeNewWinOk = false;
            if (listMatch) {
                launchedArgs.clear();
                newWinBtns[1]->click();
                QApplication::processEvents();
                welcomeNewWinOk = launchedArgs.size() == 1 &&
                                  launchedArgs[0].contains(QStringLiteral("--instance-name")) &&
                                  launchedArgs[0].last().compare(pathB, Qt::CaseInsensitive) == 0;
            }
            // 最近项目命令面板 Ctrl+Enter 调新窗口门面，且条目含快捷键提示、当前窗口不变
            bool paletteCtrlEnterOk = false;
            if (listMatch) {
                launchedArgs.clear();
                context.commands.run(QStringLiteral("workspace.openRecent"));
                CommandPalette* pal = window.commandPalette();
                auto* palList = pal->findChild<QListView*>(QStringLiteral("PaletteList"));
                auto* palInput = pal->findChild<QLineEdit*>(QStringLiteral("PaletteInput"));
                const bool palReady = waitUntil(
                    [&] {
                        return pal->isOpen() && palList && palList->model() && palList->model()->rowCount() == 3 &&
                               palList->model()->index(1, 0).data(Qt::UserRole + 4).toBool();
                    },
                    3000);
                const bool hintOk = palReady && palList->model()
                                                    ->index(1, 0)
                                                    .data(Qt::UserRole + 2)
                                                    .toString()
                                                    .contains(QStringLiteral("Ctrl+Enter"));
                if (palReady && palInput) {
                    QKeyEvent downKey(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
                    QApplication::sendEvent(palInput, &downKey);
                    QKeyEvent ctrlEnter(QEvent::KeyPress, Qt::Key_Return, Qt::ControlModifier);
                    QApplication::sendEvent(palInput, &ctrlEnter);
                    QApplication::processEvents();
                }
                paletteCtrlEnterOk = hintOk && !pal->isOpen() && launchedArgs.size() == 1 &&
                                     launchedArgs[0].contains(QStringLiteral("--instance-name")) &&
                                     launchedArgs[0].last().compare(pathA, Qt::CaseInsensitive) == 0 &&
                                     context.workspace.root().compare(curRoot, Qt::CaseInsensitive) == 0;
            }
            bool switchedDone = false;
            Workspace::SwitchOutcome switchedOutcome = Workspace::SwitchOutcome::Failed;
            const auto switchConn = QObject::connect(&context.workspace, &Workspace::switchFinished, &window,
                                                     [&](Workspace::SwitchOutcome o, const QString&) {
                                                         switchedOutcome = o;
                                                         switchedDone = true;
                                                     });
            if (listMatch)
                rows[0]->click();
            const bool switchedRoot =
                listMatch && waitUntil([&] { return switchedDone; }, 5000) &&
                switchedOutcome == Workspace::SwitchOutcome::Switched &&
                context.workspace.root().compare(pathA, Qt::CaseInsensitive) == 0 &&
                window.windowTitle() == QStringLiteral("%1 — Kestrel").arg(WelcomePage::folderDisplayName(pathA));
            QObject::disconnect(switchConn);
            context.session.setValue(QStringLiteral("workspace.recent"), QJsonArray{pathA});
            const bool emptyIdle = sessionIdle(context.session);
            window.welcomePage()->refreshRecent();
            QApplication::processEvents();
            QWidget* recentSec = window.welcomePage()->findChild<QWidget*>(QStringLiteral("WelcomeRecentSection"));
            const bool hiddenWhenEmpty = emptyIdle && recentSec && recentSec->isHidden();
            welcomeRecentOk =
                titleInitialOk && listMatch && welcomeNewWinOk && paletteCtrlEnterOk && switchedRoot && hiddenWhenEmpty;
        }
    }
    // 4.9 图形设置页：settings.open(Ctrl+,)/settings.openJson、标量写回与单项恢复默认、重启提示、主题进 state.json、
    // 坏 JSON 只读与顶部原样错误、页内 JSON 入口
    QStringList settingsUiFailed;
    {
        const auto* openCmd = context.commands.findChild<QAction*>(QStringLiteral("settings.open"));
        const auto* jsonCmd = context.commands.findChild<QAction*>(QStringLiteral("settings.openJson"));
        if (!openCmd || openCmd->shortcut() != QKeySequence(Qt::CTRL | Qt::Key_Comma) || !jsonCmd ||
            !jsonCmd->shortcut().isEmpty())
            settingsUiFailed << QStringLiteral("commands");

        const QByteArray prevSettings = readFile(settingsPath);
        const QString prevThemeId = themes.current().id;
        const auto restoreSettings = qScopeGuard([&] {
            if (auto* ov = window.settingsOverlay(); ov && ov->isOpen())
                ov->closeOverlay();
            for (Document* d : docs.all()) {
                if (QDir::cleanPath(d->path()).compare(QDir::cleanPath(settingsPath), Qt::CaseInsensitive) == 0)
                    docs.close(d);
            }
            QFile sf(settingsPath);
            writeFile(sf, prevSettings.isEmpty() ? QByteArray("{}") : prevSettings);
            if (auto* sd = docs.open(settingsPath)) {
                docs.save(sd);
                docs.close(sd);
            }
            if (themes.current().id != prevThemeId) {
                themes.setCurrent(prevThemeId);
                sessionIdle(context.session);
            }
            QApplication::processEvents();
        });

        // 预置超出原界面上限的 editor.tabSize=20，验证打开与聚焦/失焦时不夹断也不覆写磁盘字节
        if (!context.settings.setValue(QStringLiteral("editor.tabSize"), 20, docs))
            settingsUiFailed << QStringLiteral("presetTab20");
        const QByteArray bytesBeforeOpen = readFile(settingsPath);

        context.commands.run(QStringLiteral("settings.open"));
        QApplication::processEvents();
        SettingsOverlay* overlay = window.settingsOverlay();
        context.commands.run(QStringLiteral("settings.open"));
        QApplication::processEvents();
        if (!overlay || !overlay->isOpen() || window.findChildren<SettingsOverlay*>().size() != 1) {
            settingsUiFailed << QStringLiteral("openSingle");
        } else {
            auto* fontSizeSpin = overlay->findChild<QSpinBox*>(QStringLiteral("SettingsFontSizeSpin"));
            auto* tabSizeSpin = overlay->findChild<QSpinBox*>(QStringLiteral("SettingsTabSizeSpin"));
            auto* wordWrapCheck = overlay->findChild<QCheckBox*>(QStringLiteral("SettingsWordWrapCheck"));
            auto* scaleCombo = overlay->findChild<QComboBox*>(QStringLiteral("SettingsScaleCombo"));
            auto* themeCombo = overlay->findChild<QComboBox*>(QStringLiteral("SettingsThemeCombo"));
            auto* jsonBtn = overlay->findChild<QPushButton*>(QStringLiteral("SettingsJsonBtn"));
            auto* closeBtn = overlay->findChild<QToolButton*>(QStringLiteral("SettingsCloseBtn"));
            auto* restartBanner = overlay->findChild<QWidget*>(QStringLiteral("SettingsRestartBanner"));
            auto* errorBanner = overlay->findChild<QWidget*>(QStringLiteral("SettingsErrorBanner"));
            auto* errorText = overlay->findChild<QLabel*>(QStringLiteral("SettingsErrorText"));
            auto* bannerJsonBtn = overlay->findChild<QPushButton*>(QStringLiteral("SettingsBannerJsonBtn"));
            auto findResetBtn = [&](const QString& key) -> QToolButton* {
                for (auto* btn : overlay->findChildren<QToolButton*>(QStringLiteral("SettingsResetBtn"))) {
                    if (btn->property("settingKey").toString() == key)
                        return btn;
                }
                return nullptr;
            };
            auto* resetFontSize = findResetBtn(QStringLiteral("editor.fontSize"));
            auto* resetTabSize = findResetBtn(QStringLiteral("editor.tabSize"));
            auto* resetWordWrap = findResetBtn(QStringLiteral("editor.wordWrap"));
            auto* resetScale = findResetBtn(QStringLiteral("ui.scale"));

            if (!fontSizeSpin || !tabSizeSpin || !wordWrapCheck || !scaleCombo || !themeCombo || !jsonBtn ||
                !closeBtn || !restartBanner || !errorBanner || !errorText || !bannerJsonBtn || !resetFontSize ||
                !resetTabSize || !resetWordWrap || !resetScale) {
                settingsUiFailed << QStringLiteral("widgets");
            } else {
                // 1) 未夹断合法大值：editor.tabSize=20 获焦再失焦，文件字节不变、控件仍显示 20
                window.raise();
                window.activateWindow();
                tabSizeSpin->setFocus();
                QApplication::processEvents();
                jsonBtn->setFocus();
                QApplication::processEvents();
                if (tabSizeSpin->value() != 20 || readFile(settingsPath) != bytesBeforeOpen)
                    settingsUiFailed << QStringLiteral("tabSize20FocusBlur");
                resetTabSize->click();
                QApplication::processEvents();

                // 2) 未获焦滚轮防误写：焦点留在 jsonBtn，向数字框与下拉框发滚轮事件，文件字节与主题均不变
                const QByteArray bytesBeforeWheel = readFile(settingsPath);
                const QString themeBeforeWheel = themes.current().id;
                auto sendWheel = [](QWidget* target) {
                    const QPointF pos(target->width() / 2.0, target->height() / 2.0);
                    QWheelEvent wheel(pos, target->mapToGlobal(pos), QPoint(0, 0), QPoint(0, 120), Qt::NoButton,
                                      Qt::NoModifier, Qt::NoScrollPhase, false);
                    QApplication::sendEvent(target, &wheel);
                };
                jsonBtn->setFocus();
                QApplication::processEvents();
                sendWheel(fontSizeSpin);
                sendWheel(scaleCombo);
                sendWheel(themeCombo);
                QApplication::processEvents();
                if (readFile(settingsPath) != bytesBeforeWheel || themes.current().id != themeBeforeWheel)
                    settingsUiFailed << QStringLiteral("unfocusedWheel");

                // 3) 焦点闭环：从末控件（关闭按钮）按 Tab 回到首控件（主题下拉），全程不逃出浮层
                closeBtn->setFocus();
                QApplication::processEvents();
                QKeyEvent tabKey(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
                QApplication::sendEvent(closeBtn, &tabKey);
                QApplication::processEvents();
                QWidget* afterWrap = QApplication::focusWidget();
                bool tabStayedInside = afterWrap && (afterWrap == themeCombo || themeCombo->isAncestorOf(afterWrap));
                for (int step = 0; step < 24 && tabStayedInside; ++step) {
                    QWidget* cur = QApplication::focusWidget();
                    if (!cur || !overlay->isAncestorOf(cur)) {
                        tabStayedInside = false;
                        break;
                    }
                    QKeyEvent nextTab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
                    QApplication::sendEvent(cur, &nextTab);
                    QApplication::processEvents();
                }
                if (!tabStayedInside || !QApplication::focusWidget() ||
                    !overlay->isAncestorOf(QApplication::focusWidget()))
                    settingsUiFailed << QStringLiteral("tabFocusTrap");

                // 4) 面板不叠在设置页上：打开最近项目/任务面板均先关闭设置页
                context.commands.run(QStringLiteral("workspace.openRecent"));
                QApplication::processEvents();
                const bool closedByRecent = !overlay->isOpen() && window.commandPalette()->isOpen();
                window.commandPalette()->closePalette();
                context.commands.run(QStringLiteral("settings.open"));
                QApplication::processEvents();
                context.commands.run(QStringLiteral("tasks.show"));
                QApplication::processEvents();
                const bool closedByTasks = !overlay->isOpen() && window.commandPalette()->isOpen();
                window.commandPalette()->closePalette();
                if (!closedByRecent || !closedByTasks)
                    settingsUiFailed << QStringLiteral("paletteClosesSettings");
                context.commands.run(QStringLiteral("settings.open"));
                QApplication::processEvents();

                // 4b) 脏标签阻断写回：关闭重开仍保持只读，放弃/关闭脏标签后再打开恢复可编辑
                if (Document* dirtyDoc = docs.open(settingsPath)) {
                    dirtyDoc->view()->sci(SCI_APPENDTEXT, 1, sptr_t(" "));
                    overlay->closeOverlay();
                    context.commands.run(QStringLiteral("settings.open"));
                    QApplication::processEvents();
                    const bool lockedOnDirty =
                        errorBanner->isVisible() && !fontSizeSpin->isEnabled() && themeCombo->isEnabled();
                    overlay->closeOverlay();
                    context.commands.run(QStringLiteral("settings.open"));
                    QApplication::processEvents();
                    const bool stayedLockedOnReopen = errorBanner->isVisible() && !fontSizeSpin->isEnabled();
                    overlay->closeOverlay();
                    docs.close(dirtyDoc);
                    context.commands.run(QStringLiteral("settings.open"));
                    QApplication::processEvents();
                    const bool unlockedWhenWritable = !errorBanner->isVisible() && fontSizeSpin->isEnabled();
                    if (!lockedOnDirty || !stayedLockedOnReopen || !unlockedWhenWritable)
                        settingsUiFailed << QStringLiteral("reopenWriteLock");
                } else {
                    settingsUiFailed << QStringLiteral("openDirtySettings");
                }

                // 5) 改字号与自动换行：即时写回 settings.json，显示修改标记与恢复默认按钮
                const int defSize = context.settings.defaultValue(QStringLiteral("editor.fontSize")).toInt();
                fontSizeSpin->stepUp();
                wordWrapCheck->click();
                QApplication::processEvents();
                const QByteArray afterEdit = readFile(settingsPath);
                if (context.settings.value(QStringLiteral("editor.fontSize")).toInt() != defSize + 1 ||
                    !context.settings.isOverridden(QStringLiteral("editor.fontSize")) ||
                    !context.settings.value(QStringLiteral("editor.wordWrap")).toBool() ||
                    !context.settings.isOverridden(QStringLiteral("editor.wordWrap")) || !resetFontSize->isVisible() ||
                    !resetWordWrap->isVisible() || !afterEdit.contains("editor.fontSize") ||
                    !afterEdit.contains("editor.wordWrap")) {
                    settingsUiFailed << QStringLiteral("writeScalar(sz=%1/%2,ov=%3/%4,vis=%5/%6,err=%7,last=%8)")
                                            .arg(context.settings.value(QStringLiteral("editor.fontSize")).toInt())
                                            .arg(defSize + 1)
                                            .arg(context.settings.isOverridden(QStringLiteral("editor.fontSize")))
                                            .arg(context.settings.isOverridden(QStringLiteral("editor.wordWrap")))
                                            .arg(resetFontSize->isVisible())
                                            .arg(resetWordWrap->isVisible())
                                            .arg(errorText->text(), context.settings.lastError());
                }

                // 单项恢复默认：只删 editor.wordWrap，保留 editor.fontSize
                resetWordWrap->click();
                QApplication::processEvents();
                const QByteArray afterReset = readFile(settingsPath);
                if (context.settings.isOverridden(QStringLiteral("editor.wordWrap")) ||
                    !context.settings.isOverridden(QStringLiteral("editor.fontSize")) || resetWordWrap->isVisible() ||
                    !resetFontSize->isVisible() || afterReset.contains("editor.wordWrap") ||
                    !afterReset.contains("editor.fontSize")) {
                    settingsUiFailed << QStringLiteral("resetSingle");
                }

                // 界面缩放：改到非启动倍率弹出重启条，恢复后消失
                const int idx125 = scaleCombo->findData(125);
                if (idx125 >= 0)
                    scaleCombo->setCurrentIndex(idx125);
                QApplication::processEvents();
                const bool restartShown = restartBanner->isVisible();
                resetScale->click();
                QApplication::processEvents();
                const bool restartCleared = !restartBanner->isVisible();
                if (!restartShown || !restartCleared)
                    settingsUiFailed << QStringLiteral("scaleRestartBanner");

                // 主题切换进 state.json，不写进 settings.json
                const int lightIdx = themeCombo->findData(QStringLiteral("builtin:github-light"));
                if (lightIdx >= 0)
                    themeCombo->setCurrentIndex(lightIdx);
                const bool themeIdle = sessionIdle(context.session);
                const QByteArray afterTheme = readFile(settingsPath);
                if (!themeIdle || themes.current().id != QStringLiteral("builtin:github-light") ||
                    context.session.value(QStringLiteral("theme.current")).toString() !=
                        QStringLiteral("builtin:github-light") ||
                    afterTheme.contains("theme")) {
                    settingsUiFailed << QStringLiteral("themeToStateOnly");
                }

                // 坏 JSON：顶部原样报错、JSON 控件只读，主题仍可切换，点击“在 JSON 中编辑”关闭浮层并打开文件
                QFile brokenSf(settingsPath);
                writeFile(brokenSf, "{ broken");
                wordWrapCheck->click();
                QApplication::processEvents();
                const bool errVisible = errorBanner->isVisible() && !errorText->text().isEmpty() &&
                                        errorText->text() == context.settings.lastError();
                const bool jsonLocked =
                    !fontSizeSpin->isEnabled() && !wordWrapCheck->isEnabled() && !resetFontSize->isEnabled();
                const bool themeStillEnabled = themeCombo->isEnabled();
                const int zincIdx = themeCombo->findData(QStringLiteral("builtin:shadcn-zinc"));
                if (zincIdx >= 0)
                    themeCombo->setCurrentIndex(zincIdx);
                QApplication::processEvents();
                const bool themeSwitchedUnderError = themes.current().id == QStringLiteral("builtin:shadcn-zinc");
                if (!errVisible || !jsonLocked || !themeStillEnabled || !themeSwitchedUnderError)
                    settingsUiFailed << QStringLiteral("badJsonReadOnly");

                bannerJsonBtn->click();
                QApplication::processEvents();
                if (overlay->isOpen() || !docs.current() ||
                    QDir::cleanPath(docs.current()->path())
                            .compare(QDir::cleanPath(settingsPath), Qt::CaseInsensitive) != 0) {
                    settingsUiFailed << QStringLiteral("openJsonFromBanner");
                }
            }
        }
    }
    st->check(
        welcomeBefore && dirtyShown && switched && shadowPassThrough && noMenuShadowEffect && savedOwn && closedByKey &&
            welcomeRecentOk && settingsUiFailed.isEmpty(),
        QStringLiteral("欢迎页禁用并关闭查找栏、最近项目、图形设置页(%1)、浮层阴影无双层且边距透传点击、多标签未保存/"
                       "切换/保存自身及 Ctrl+W 关闭")
            .arg(settingsUiFailed.isEmpty() ? QStringLiteral("通过") : settingsUiFailed.join(',')));

    // 5. 搜索面板按 gen 丢弃过期批次，仅保留当前批次分组命中
    SearchPanel* search = window.sidebar()->searchPanel();
    search->setActiveGeneration(2);
    auto makeBatch = [](const QString& path) {
        QJsonObject hit;
        hit.insert(QStringLiteral("line"), 7);
        hit.insert(QStringLiteral("col"), 4);
        hit.insert(QStringLiteral("text"), QStringLiteral("let needle = 1;"));
        hit.insert(QStringLiteral("ranges"), QJsonArray{QJsonArray{4, 10}});
        QJsonObject file;
        file.insert(QStringLiteral("path"), path);
        file.insert(QStringLiteral("hits"), QJsonArray{hit});
        return QJsonArray{file};
    };
    search->appendHits(1, makeBatch(QStringLiteral("stale.rs")));
    search->appendHits(2, makeBatch(QStringLiteral("fresh.rs")));
    search->finishSearch(2, QJsonObject{{QStringLiteral("files"), 1},
                                        {QStringLiteral("hits"), 1},
                                        {QStringLiteral("truncated"), false},
                                        {QStringLiteral("ms"), 3}});
    auto* searchTree = search->findChild<QTreeView*>("SearchTree");
    const bool genOk = searchTree && searchTree->model()->rowCount() == 1 &&
                       searchTree->model()->index(0, 0).data(Qt::DisplayRole).toString() == QStringLiteral("fresh.rs");
    st->check(genOk, "搜索面板丢弃过期 gen 批次，保留当前批次命中");

    // 6. windows.layout 在同一窗口上按项目保存 → 改变布局 → 从 Session 恢复（不构造第二个 MainWindow）
    window.toggleSidebar(); // 收起态 + Search 页
    window.saveLayout(context.session);
    const bool layoutCommitted = sessionIdle(context.session);
    const QJsonObject savedLayoutObj =
        context.session.workspaceValue(QStringLiteral("windows.layout"), context.workspace.root()).toObject();
    const bool savedLayout =
        layoutCommitted && !savedLayoutObj.value(QStringLiteral("sidebarVisible")).toBool(true) &&
        savedLayoutObj.value(QStringLiteral("sidebarPage")).toString() == QStringLiteral("search") &&
        savedLayoutObj.value(QStringLiteral("sidebarWidth")).toInt() == beforeW;
    window.showExplorer(); // 改为展开态 + Explorer 页
    window.restoreLayout(context.session);
    const bool restoredLayout = !window.isSidebarVisible() &&
                                window.sidebar()->currentPage() == Sidebar::Page::Search &&
                                window.sidebarWidth() == beforeW;
    st->check(savedLayout && restoredLayout, "windows.layout 在同一窗口按项目保存、变更并从 Session 恢复");

    // 清理本项测试写入的设置，避免污染后续状态
    if (auto* sd = docs.open(settingsPath)) {
        sd->view()->sci(SCI_SETTEXT, 0, sptr_t("{}"));
        docs.save(sd);
        docs.close(sd);
    }
    QFile::remove(settingsPath);
    window.showExplorer();

    // 7. Phase 2a Git 界面接线：真实临时仓库经门面校验子目录徽章/目录圆点、状态栏、暂存列表、忙状态与失败保留
    {
        QStringList gitFailed;
        QTemporaryDir gitTmp;
        const QString repoRoot = QDir::cleanPath(gitTmp.filePath(QStringLiteral("repo")));
        const QString subDir = repoRoot + QStringLiteral("/sub");
        const QString nestedDir = subDir + QStringLiteral("/nested");
        QDir().mkpath(nestedDir);

        auto gitCli = [&](const QStringList& args) {
            QProcess p;
            p.setProgram(QStringLiteral("git"));
            p.setArguments(QStringList{QStringLiteral("-C"), repoRoot} + args);
            p.start();
            return waitUntil([&] { return p.state() == QProcess::NotRunning; }, 10000) &&
                   p.error() != QProcess::FailedToStart && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
        };
        // 配置只是夹具输入，和功能场景一样直接写临时仓库，省去四次无关的进程启动。
        const bool initialized =
            gitCli({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")});
        QFile gitConfig(repoRoot + QStringLiteral("/.git/config"));
        const QByteArray configuration = "\n[user]\n name = Kestrel UI Test\n email = ui@example.invalid\n"
                                         "[core]\n autocrlf = false\n hooksPath = " +
                                         gitTmp.filePath(QStringLiteral("no-hooks")).toUtf8() + "\n";
        const bool configured =
            gitConfig.open(QIODevice::Append) && gitConfig.write(configuration) == configuration.size();
        gitConfig.close();
        if (!initialized || !configured)
            gitFailed << QStringLiteral("init");

        QFile tracked(subDir + QStringLiteral("/tracked.py"));
        writeFile(tracked, "a = 1\nb = 2\n");

        // 打开仓库子目录，验证 unborn 的“—”显示及非仓库与仓库路径换算
        switchWorkspace(context.workspace, context.documents, subDir);
        context.commands.run(QStringLiteral("view.showGit"));
        QApplication::processEvents();
        if (window.sidebar()->currentPage() != Sidebar::Page::Git)
            gitFailed << QStringLiteral("showGit");

        auto& git = context.git;
        GitPanel* gitPanel = window.sidebar()->gitPanel();
        auto* stagedList = gitPanel->findChild<QListWidget*>("GitStagedList");
        auto* changesList = gitPanel->findChild<QListWidget*>("GitChangesList");
        auto* commitInput = gitPanel->findChild<QPlainTextEdit*>("GitCommitInput");
        auto* commitBtn = gitPanel->findChild<QPushButton*>("GitCommitButton");
        auto* busyLabel = gitPanel->findChild<QLabel*>("GitBusyLabel");
        auto* errorLabel = gitPanel->findChild<QLabel*>("GitErrorLabel");
        auto* emptyHint = gitPanel->findChild<QLabel*>("EmptyHint");
        auto* statusBranch = window.statusBar()->findChild<QPushButton*>("StatusGitBranch");
        auto* statusAdded = window.statusBar()->findChild<QLabel*>("StatusGitAdded");
        auto* statusDeleted = window.statusBar()->findChild<QLabel*>("StatusGitDeleted");
        auto* statusDash = window.statusBar()->findChild<QLabel*>("StatusGitDash");
        auto* statusGroup = window.statusBar()->findChild<QWidget*>("StatusGitGroup");

        if (!waitUntil([&] {
                return git.status().value("state") == "ready" && git.status().value("unborn").toBool() &&
                       statusDash->isVisible() && statusDash->text() == QStringLiteral("—") &&
                       statusBranch->text().contains(QStringLiteral("main"));
            }))
            gitFailed << QStringLiteral("unbornStatusBar");

        // 初次提交后制造修改、未跟踪与子目录新增，核对状态栏 +N −M、文件树子目录徽章与目录圆点
        if (!gitCli({QStringLiteral("add"), QStringLiteral("--"), QStringLiteral("sub/tracked.py")}) ||
            !gitCli({QStringLiteral("commit"), QStringLiteral("-qm"), QStringLiteral("init")}))
            gitFailed << QStringLiteral("initialCommit");

        writeFile(tracked, "a = 1\nb = 22\nc = 3\n");
        QFile untracked(subDir + QStringLiteral("/new_file.py"));
        writeFile(untracked, "x = 1\n");
        QFile deepFile(nestedDir + QStringLiteral("/deep.py"));
        writeFile(deepFile, "y = 2\n");
        context.commands.run(QStringLiteral("git.refresh"));

        FileTreePanel* treePanel = window.sidebar()->fileTree();
        if (!waitUntil([&] {
                return statusAdded->isVisible() && statusAdded->text() == QStringLiteral("+2") &&
                       statusDeleted->isVisible() && statusDeleted->text() == QStringLiteral("−1") &&
                       changesList->count() == 3 && treePanel->gitBadgeForPath(tracked.fileName()) == "M" &&
                       treePanel->gitBadgeForPath(untracked.fileName()) == "U" &&
                       treePanel->hasDirtyDotForPath(nestedDir);
            }))
            gitFailed << QStringLiteral("badgesAndStat");

        // 未选中任何文件时 git.stage 不隐式全选
        changesList->clearSelection();
        context.commands.run(QStringLiteral("git.stage"));
        QApplication::processEvents();
        if (stagedList->count() != 0 || git.busy())
            gitFailed << QStringLiteral("noImplicitSelectAll");

        // 仅选中 sub/tracked.py 暂存，观测 busy 状态与暂存列表更新
        bool sawBusy = false;
        bool busyUiDisabled = false;
        const auto busyConn = QObject::connect(&git, &Git::busyChanged, &git, [&](bool busy) {
            if (busy) {
                sawBusy = true;
                busyUiDisabled = busyLabel->isVisible() && !commitBtn->isEnabled();
            }
        });
        for (int i = 0; i < changesList->count(); ++i) {
            if (changesList->item(i)->text().contains(QStringLiteral("tracked.py")))
                changesList->item(i)->setSelected(true);
        }
        context.commands.run(QStringLiteral("git.stage"));
        const bool stagedOk = waitUntil([&] { return !git.busy() && stagedList->count() == 1; });
        QObject::disconnect(busyConn);
        if (!stagedOk || !sawBusy || !busyUiDisabled ||
            !stagedList->item(0)->text().contains(QStringLiteral("tracked.py")))
            gitFailed << QStringLiteral("stageAndBusy");

        // 提交按钮门控：信息为空禁用，输入后启用；锁冲突提交失败原样展示错误并保留提交框文字
        commitInput->clear();
        QApplication::processEvents();
        if (commitBtn->isEnabled())
            gitFailed << QStringLiteral("commitDisabledWhenEmpty");
        const QString draftMsg = QStringLiteral("保留提交文字");
        commitInput->setPlainText(draftMsg);
        QApplication::processEvents();
        if (!commitBtn->isEnabled())
            gitFailed << QStringLiteral("commitEnabledWhenReady");

        QFile lockFile(repoRoot + QStringLiteral("/.git/index.lock"));
        writeFile(lockFile, "locked");
        QKeyEvent ctrlEnter(QEvent::KeyPress, Qt::Key_Return, Qt::ControlModifier);
        QApplication::sendEvent(commitInput, &ctrlEnter);
        const bool failShown = waitUntil([&] {
            return !git.busy() && errorLabel->isVisible() &&
                   errorLabel->text().contains(QStringLiteral("index.lock"), Qt::CaseInsensitive);
        });
        lockFile.remove();
        if (!failShown || commitInput->toPlainText() != draftMsg)
            gitFailed << QStringLiteral("commitFailurePreserve");

        // U1：文件列表未变跳过重建（保对象/焦点/滚动位置）；变化重建后仍恢复滚动位置与焦点项
        for (int k = 0; k < 20; ++k) {
            QFile extra(subDir + QStringLiteral("/scroll_%1.txt").arg(k, 2, 10, QLatin1Char('0')));
            writeFile(extra, "s\n");
        }
        quint64 gotGen = 0;
        const auto genConn =
            QObject::connect(&git, &Git::statusChanged, &git, [&](quint64 gen, const QJsonObject&) { gotGen = gen; });
        const quint64 listGen = git.refresh();
        const bool listReady = waitUntil([&] {
            return gotGen >= listGen && changesList->count() >= 22 && changesList->verticalScrollBar()->maximum() > 0;
        });
        if (!listReady) {
            gitFailed << QStringLiteral("scrollSetup");
        } else {
            QListWidgetItem* focusItem = changesList->item(10);
            const QString focusText = focusItem->text();
            changesList->setCurrentItem(focusItem);
            changesList->verticalScrollBar()->setValue(changesList->verticalScrollBar()->maximum());
            const int savedScroll = changesList->verticalScrollBar()->value();

            // 相同列表刷新：跳过 clear 重建，原 item 指针、焦点与滚动位置不变
            const quint64 sameGen = git.refresh();
            const bool sameDone = waitUntil([&] { return gotGen >= sameGen; });
            if (!sameDone || changesList->item(10) != focusItem || changesList->currentItem() != focusItem ||
                changesList->verticalScrollBar()->value() != savedScroll)
                gitFailed << QStringLiteral("skipRebuildUnchanged");

            // 列表有变更：重建后仍恢复滚动条位置与同一路径焦点项
            QFile extraLast(subDir + QStringLiteral("/scroll_99.txt"));
            writeFile(extraLast, "s\n");
            const quint64 changedGen = git.refresh();
            const bool changedDone = waitUntil([&] { return gotGen >= changedGen; });
            if (!changedDone || !changesList->currentItem() || changesList->currentItem()->text() != focusText ||
                changesList->verticalScrollBar()->value() != savedScroll)
                gitFailed << QStringLiteral("restoreScrollOnChange");
        }
        QObject::disconnect(genConn);

        // windows.layout[root].sidebarPage=git 往返与切非仓库工作区清空提交框、显示非仓库提示
        window.saveLayout(context.session);
        const bool gitLayoutCommitted = sessionIdle(context.session);
        const bool savedGitPage =
            gitLayoutCommitted &&
            context.session.workspaceValue(QStringLiteral("windows.layout"), context.workspace.root())
                    .toObject()
                    .value(QStringLiteral("sidebarPage"))
                    .toString() == QStringLiteral("git");
        window.showExplorer();
        window.restoreLayout(context.session);
        if (!savedGitPage || window.sidebar()->currentPage() != Sidebar::Page::Git)
            gitFailed << QStringLiteral("layoutGitPage");

        const QString nonRepo = gitTmp.filePath(QStringLiteral("not-a-repo"));
        QDir().mkpath(nonRepo);
        switchWorkspace(context.workspace, context.documents, nonRepo);
        if (!waitUntil([&] {
                return git.status().value("state") == "notRepository" && statusGroup->isHidden() &&
                       commitInput->toPlainText().isEmpty() &&
                       emptyHint->text() == QStringLiteral("当前文件夹不在 Git 仓库中");
            }))
            gitFailed << QStringLiteral("nonRepoAndClear");
        switchWorkspace(context.workspace, context.documents, QDir::currentPath());

        st->check(gitFailed.isEmpty(),
                  QStringLiteral("Git 面板、文件树子目录徽章/圆点、状态栏、暂存列表、忙状态与失败反馈：%1")
                      .arg(gitFailed.isEmpty() ? QStringLiteral("全部通过") : gitFailed.join(',')));
    }

    // 8. 终端链接接线：经 Ctrl+单击真实入口按字符列 / Go 字节列打开并定位，多个 Java 同名文件进入命令面板选择
    {
        QStringList linkFailed;
        QTemporaryDir linkTmp;
        const QString root = QDir::cleanPath(linkTmp.path());
        QDir(root).mkpath(QStringLiteral("src"));
        QDir(root).mkpath(QStringLiteral("pkg1"));
        QDir(root).mkpath(QStringLiteral("pkg2"));

        QFile demoFile(root + QStringLiteral("/src/demo.py"));
        writeFile(demoFile, "# header\n中文abc_target\nthird line\n");
        QFile goFile(root + QStringLiteral("/src/demo.go"));
        writeFile(goFile, "package main\n中文abc_target\n");
        QFile java1(root + QStringLiteral("/pkg1/Dup.java"));
        writeFile(java1, "class Dup {\n    int a = 1;\n    int b = 2;\n}\n");
        QFile java2(root + QStringLiteral("/pkg2/Dup.java"));
        writeFile(java2, "class Dup {\n    int x = 1;\n    int y = 2;\n}\n");

        QFile mavenFile(root + QStringLiteral("/src/Foo.java"));
        writeFile(mavenFile, "class Foo {\n\tvoid run() { String 标记 = \"中😀\"; missing(); }\n}\n");
        QFile gradleFile(root + QStringLiteral("/build.gradle.kts"));
        writeFile(gradleFile, "plugins { java }\nmissingKestrelSymbol()\n");

        for (Document* d : docs.all())
            docs.close(d);
        switchWorkspace(context.workspace, context.documents, root);

        // 确认 terminal.copy / terminal.paste 不注册窗口级 Ctrl+C/V 快捷键
        auto* copyAct = context.commands.findChild<QAction*>("terminal.copy");
        auto* pasteAct = context.commands.findChild<QAction*>("terminal.paste");
        if (!copyAct || !pasteAct || !copyAct->shortcut().isEmpty() || !pasteAct->shortcut().isEmpty())
            linkFailed << QStringLiteral("terminalCommands");

        // 重启终端执行干净输出（避免继承前项已退出 shell）
        if (auto* existingTerm = window.findChild<TerminalView*>(); existingTerm && !existingTerm->isHidden())
            window.toggleTerminal();
        window.toggleTerminal(
            QStringLiteral("-NoLogo -NoProfile -NoExit -Command \"Set-PSReadLineOption -HistorySaveStyle SaveNothing; "
                           "[Console]::Write(\\\"$([char]27)[2J$([char]27)[H\\\"); "
                           "Write-Output 'src/demo.py:2:4'; Write-Output 'src/demo.go:2:11'; "
                           "Write-Output 'at p.Dup.m(Dup.java:3)'; Write-Output '/%1/src/Foo.java:[2,41]'; "
                           "Write-Output 'file:///%1/build.gradle.kts:2:1'; Write-Output 'LINK_WIRING_DONE'\"")
                .arg(root));

        auto* termView = window.findChild<TerminalView*>();
        auto findInFrame = [&](const QString& needle, int& outRow, int& outCol) {
            if (!termView || !termView->terminalId())
                return false;
            const auto frame = context.bridge.core().term_frame(termView->terminalId());
            for (int r = 0; r < frame.rows; ++r) {
                QString line;
                for (int c = 0; c < frame.cols; ++c) {
                    const char32_t ch = frame.cells[size_t(r) * frame.cols + c].ch;
                    line += QString::fromUcs4(&ch, 1);
                }
                const int idx = line.indexOf(needle);
                if (idx >= 0) {
                    outRow = r;
                    outCol = idx;
                    return true;
                }
            }
            return false;
        };

        int demoRow = -1, demoCol = -1, goRow = -1, goCol = -1, javaRow = -1, javaCol = -1, mavenRow = -1,
            mavenCol = -1, gradleRow = -1, gradleCol = -1;
        const bool printed = waitUntil([&] {
            int doneR = -1, doneC = -1;
            return findInFrame(QStringLiteral("LINK_WIRING_DONE"), doneR, doneC) &&
                   findInFrame(QStringLiteral("src/demo.py:2:4"), demoRow, demoCol) &&
                   findInFrame(QStringLiteral("src/demo.go:2:11"), goRow, goCol) &&
                   findInFrame(QStringLiteral("(Dup.java:3)"), javaRow, javaCol) &&
                   findInFrame(QStringLiteral("Foo.java:[2,41]"), mavenRow, mavenCol) &&
                   findInFrame(QStringLiteral("build.gradle.kts:2:1"), gradleRow, gradleCol);
        });
        if (!printed) {
            linkFailed << QStringLiteral("terminalOutput");
        } else {
            const QFontMetricsF fm(termView->font());
            const qreal cw = fm.horizontalAdvance('M');
            const qreal ch = std::ceil(fm.height()) + 3;
            auto ctrlClick = [&](int row, int col) {
                const QPointF pt(8 + (col + 2) * cw, 8 + (row + 0.5) * ch);
                QMouseEvent press(QEvent::MouseButtonPress, pt, termView->mapToGlobal(pt), Qt::LeftButton,
                                  Qt::LeftButton, Qt::ControlModifier);
                QApplication::sendEvent(termView, &press);
                QApplication::processEvents();
            };

            // 普通相对路径：经 Ctrl+单击打开并在第 2 行第 4 字符列定位（“中文”占 6 字节，字符列 4 位于字节偏移 7）
            ctrlClick(demoRow, demoCol);
            const bool demoOpened = waitUntil([&] {
                return docs.current() &&
                       QDir::cleanPath(docs.current()->path()).compare(demoFile.fileName(), Qt::CaseInsensitive) == 0;
            });
            if (!demoOpened) {
                linkFailed << QStringLiteral("openDemo");
            } else {
                EditorView* ev = docs.current()->view();
                const sptr_t pos = ev->sci(SCI_GETCURRENTPOS);
                const sptr_t line = ev->sci(SCI_LINEFROMPOSITION, pos);
                const sptr_t lineStart = ev->sci(SCI_POSITIONFROMLINE, line);
                const sptr_t charCol = ev->sci(SCI_COUNTCHARACTERS, lineStart, pos) + 1;
                if (line != 1 || charCol != 4 || (pos - lineStart) != 7)
                    linkFailed << QStringLiteral("charCol(%1,%2,%3)").arg(line + 1).arg(charCol).arg(pos - lineStart);
            }

            // Go 相对路径：第 2 行为两个汉字前缀（每个汉字 UTF-8 占 3 字节，共 6 字节）+ "abc_target"，
            // Go 链接字节列 N=11 → 偏移 10 字节（2 汉字 + 4 ASCII 字符）→ 期望 1 起始字符列 N−4 = 7
            ctrlClick(goRow, goCol);
            const bool goOpened = waitUntil([&] {
                return docs.current() &&
                       QDir::cleanPath(docs.current()->path()).compare(goFile.fileName(), Qt::CaseInsensitive) == 0;
            });
            if (!goOpened) {
                linkFailed << QStringLiteral("openGo");
            } else {
                EditorView* ev = docs.current()->view();
                const sptr_t pos = ev->sci(SCI_GETCURRENTPOS);
                const sptr_t line = ev->sci(SCI_LINEFROMPOSITION, pos);
                const sptr_t lineStart = ev->sci(SCI_POSITIONFROMLINE, line);
                const sptr_t charCol = ev->sci(SCI_COUNTCHARACTERS, lineStart, pos) + 1;
                if (line != 1 || charCol != 7 || (pos - lineStart) != 10)
                    linkFailed << QStringLiteral("goByteCol(%1,%2,%3)").arg(line + 1).arg(charCol).arg(pos - lineStart);
            }

            // 实际 Maven javac 列41：Tab/中文/emoji之后的 missing，UTF-8 行内偏移41。
            for (const auto& item : {std::tuple{mavenRow, mavenCol, mavenFile.fileName(), 41},
                                     std::tuple{gradleRow, gradleCol, gradleFile.fileName(), 0}}) {
                ctrlClick(std::get<0>(item), std::get<1>(item));
                const bool opened = waitUntil([&] {
                    return docs.current() &&
                           QDir::cleanPath(docs.current()->path()).compare(std::get<2>(item), Qt::CaseInsensitive) == 0;
                });
                if (!opened) {
                    linkFailed << QStringLiteral("openR2Link");
                } else {
                    auto* editor = docs.current()->view();
                    const auto position = editor->sci(SCI_GETCURRENTPOS);
                    const auto line = editor->sci(SCI_LINEFROMPOSITION, position);
                    if (line != 1 || position - editor->sci(SCI_POSITIONFROMLINE, line) != std::get<3>(item))
                        linkFailed << QStringLiteral("r2Column");
                }
            }

            // Java 同名文件：经 Ctrl+单击触发 listFiles，在命令面板展示两个同名候选并选中跳转至第 3 行
            ctrlClick(javaRow, javaCol);
            const bool pickerOpened = waitUntil(
                [&] { return window.commandPalette()->isOpen() && window.commandPalette()->visibleCount() == 2; },
                5000);
            if (!pickerOpened) {
                linkFailed << QStringLiteral("javaMultiPicker");
            } else {
                window.commandPalette()->triggerSelected();
                const bool javaOpened = waitUntil([&] {
                    return !window.commandPalette()->isOpen() && docs.current() &&
                           QFileInfo(docs.current()->path()).fileName() == QStringLiteral("Dup.java");
                });
                if (!javaOpened || docs.current()->view()->sci(SCI_LINEFROMPOSITION,
                                                               docs.current()->view()->sci(SCI_GETCURRENTPOS)) != 2)
                    linkFailed << QStringLiteral("javaJumpLine");
            }
        }

        if (termView && !termView->isHidden()) {
            const quint64 tid = termView->terminalId();
            bool termExited = false;
            const auto exitConn =
                QObject::connect(&context.bridge, &CoreBridge::termExit, termView, [&](quint64 id, const QJsonValue&) {
                    if (id == tid)
                        termExited = true;
                });
            const QByteArray quit = "exit\r";
            context.bridge.core().term_input(tid,
                                             {reinterpret_cast<const uint8_t*>(quit.constData()), size_t(quit.size())});
            waitUntil([&] { return termExited; }, 5000);
            QObject::disconnect(exitConn);
            window.toggleTerminal();
        }
        for (Document* d : docs.all())
            docs.close(d);
        switchWorkspace(context.workspace, context.documents, QDir::currentPath());
        window.showExplorer();

        st->check(linkFailed.isEmpty(),
                  QStringLiteral("终端 Ctrl+单击按字符列 / Go 字节列定位及多 Java 同名进入命令面板选择：%1")
                      .arg(linkFailed.isEmpty() ? QStringLiteral("全部通过") : linkFailed.join(',')));
    }

    // 9. LSP 界面接线：基于真实 gopls 夹具验证补全浮层插入一次撤销、悬停显示、Problems 点击跳转、多定义选择
    {
        QStringList lspUiFailed;

        // 核对 4 条 LSP 命令与默认快捷键已注册
        auto* cmdComplete = context.commands.findChild<QAction*>("editor.complete");
        auto* cmdDef = context.commands.findChild<QAction*>("editor.goToDefinition");
        auto* cmdFormat = context.commands.findChild<QAction*>("editor.format");
        auto* cmdRestart = context.commands.findChild<QAction*>("lsp.restart");
        if (!cmdComplete || cmdComplete->shortcut() != QKeySequence(Qt::CTRL | Qt::Key_Space) || !cmdDef ||
            cmdDef->shortcut() != QKeySequence(Qt::Key_F12) || !cmdFormat ||
            cmdFormat->shortcut() != QKeySequence(Qt::SHIFT | Qt::ALT | Qt::Key_F) || !cmdRestart ||
            !cmdRestart->shortcut().isEmpty()) {
            lspUiFailed << QStringLiteral("commands");
        }

        QTemporaryDir lspTmp;
        const QString root = QDir::cleanPath(lspTmp.path());
        QDir(root).mkpath(QStringLiteral("sub"));

        QFile goMod(root + QStringLiteral("/go.mod"));
        writeFile(goMod, "module kestrel.test/uiselftest\n\ngo 1.27\n");
        QFile subA(root + QStringLiteral("/sub/a.go"));
        writeFile(subA, "package sub\n\n// HelperAlpha 中文文档说明\nfunc HelperAlpha() int { return 1 }\n");
        QFile subB(root + QStringLiteral("/sub/b.go"));
        writeFile(subB, "package sub\n\n// HelperBeta 第二个候选\nfunc HelperBeta() int { return 2 }\n");
        QFile brokenGo(root + QStringLiteral("/broken.go"));
        writeFile(brokenGo, "package main\n\n// 中文诊断行\nvar brokenItem = unknownSymbol\n");
        QFile mainGo(root + QStringLiteral("/main.go"));
        const QByteArray mainSrc("package main\n\nimport \"kestrel.test/uiselftest/sub\"\n\n// greet 中文悬停文档\n"
                                 "func greet() int { return sub.HelperAlpha() + sub.HelperBeta() }\n\nfunc main() "
                                 "{\n\t_ = sub.H\n\t_ = greet()\n}\n");
        writeFile(mainGo, mainSrc);

        for (Document* d : docs.all())
            docs.close(d);
        window.problemsPanel()->clearAll();
        switchWorkspace(context.workspace, context.documents, root);

        Document* mainDoc = docs.open(mainGo.fileName());
        if (!mainDoc) {
            lspUiFailed << QStringLiteral("openMain");
        } else {
            // 等待真实 gopls 就绪并推送诊断（含未打开文件 broken.go 的诊断）
            const bool readyAndDiags = waitUntil([&] {
                return window.statusBar()->lspStatusText().contains(QStringLiteral("就绪")) &&
                       window.problemsPanel()->errorCount() > 0 &&
                       window.statusBar()->problemsText().contains(QStringLiteral("错误"));
            });
            if (!readyAndDiags)
                lspUiFailed << QStringLiteral("statusOrDiagnostics");

            // 9a. Problems 点击跳转（优先点击未打开文件 broken.go 的诊断项，验证自动打开并定位到第 4 行）
            window.showProblems();
            QApplication::processEvents();
            QTreeView* probTree = window.problemsPanel()->treeView();
            const QAbstractItemModel* probModel = probTree->model();
            QModelIndex targetDiagIdx;
            QString targetDiagPath;
            for (int r = 0; probModel && r < probModel->rowCount(); ++r) {
                const QModelIndex fileIdx = probModel->index(r, 0);
                if (probModel->rowCount(fileIdx) <= 0)
                    continue;
                const QString name = fileIdx.data(Qt::DisplayRole).toString();
                if (name == QStringLiteral("broken.go") || !targetDiagIdx.isValid()) {
                    targetDiagIdx = probModel->index(0, 0, fileIdx);
                    targetDiagPath = name;
                    if (name == QStringLiteral("broken.go"))
                        break;
                }
            }
            if (!targetDiagIdx.isValid()) {
                lspUiFailed << QStringLiteral("problemsItem");
            } else {
                probTree->scrollTo(targetDiagIdx);
                QApplication::processEvents();
                const QPoint clickPt = probTree->visualRect(targetDiagIdx).center();
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(clickPt),
                                  QPointF(probTree->viewport()->mapToGlobal(clickPt)), Qt::LeftButton, Qt::LeftButton,
                                  Qt::NoModifier);
                QMouseEvent release(QEvent::MouseButtonRelease, QPointF(clickPt),
                                    QPointF(probTree->viewport()->mapToGlobal(clickPt)), Qt::LeftButton, Qt::NoButton,
                                    Qt::NoModifier);
                QApplication::sendEvent(probTree->viewport(), &press);
                QApplication::sendEvent(probTree->viewport(), &release);
                QApplication::processEvents();
                const bool jumped = waitUntil(
                    [&] { return docs.current() && QFileInfo(docs.current()->path()).fileName() == targetDiagPath; },
                    3000);
                if (!jumped) {
                    lspUiFailed << QStringLiteral("problemsJump");
                } else if (targetDiagPath == QStringLiteral("broken.go")) {
                    const sptr_t pos = docs.current()->view()->sci(SCI_GETCURRENTPOS);
                    const sptr_t line = docs.current()->view()->sci(SCI_LINEFROMPOSITION, pos);
                    if (line != 3)
                        lspUiFailed << QStringLiteral("problemsJumpLine(%1)").arg(line + 1);
                }
            }

            // 切回 main.go 并把焦点放回编辑器
            docs.setCurrent(mainDoc);
            EditorView* mainView = mainDoc->view();
            window.raise();
            window.activateWindow();
            mainView->setFocus();
            // 上一场景关闭终端后，先确认焦点前提，才能判断浮层是否抢走原有焦点。
            if (!waitUntil([&] { return window.isActiveWindow() && mainView->hasFocus(); }, 1000))
                lspUiFailed << QStringLiteral("focusBeforePopups");

            // 9b. 悬停显示（Markdown 渲染 + 不抢占焦点）
            const int greetPos = mainSrc.lastIndexOf("greet") + 2;
            context.lsp.hover(mainDoc, greetPos);
            const bool hoverShown = waitUntil([&] { return window.hoverPopup()->isVisible(); }, 5000);
            if (!hoverShown || !window.hoverPopup()->plainText().contains(QStringLiteral("greet")))
                lspUiFailed << QStringLiteral("hoverDisplay");
            if (hoverShown && !mainView->hasFocus()) {
                DWORD foregroundPid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &foregroundPid);
                qWarning() << "悬停后焦点/活动窗口/前台PID" << QApplication::focusWidget() << window.isActiveWindow()
                           << foregroundPid;
                lspUiFailed << QStringLiteral("hoverStoleFocus");
            }

            // 9c. 补全浮层（与悬停互斥、不抢焦点、Esc 关闭、本地过滤、Enter 经 lsp.applyEdits 插入且一次 SCI_UNDO
            // 撤销）
            const int compPos = mainSrc.indexOf("_ = sub.H") + 9;
            mainView->sci(SCI_GOTOPOS, compPos);
            context.commands.run(QStringLiteral("editor.complete"));
            const bool compShown = waitUntil([&] { return window.completionPopup()->isVisible(); }, 5000);
            if (!compShown) {
                lspUiFailed << QStringLiteral("completionShow");
            } else {
                // 4.9 字体设置同步：直接核对实际生效的补全委托行高与补全/悬停文档 defaultFont()
                {
                    auto* compList = window.completionPopup()->findChild<QListView*>(QStringLiteral("CompletionList"));
                    auto* compDoc = window.completionPopup()->findChild<QTextBrowser*>(QStringLiteral("CompletionDoc"));
                    auto* hoverDoc = window.hoverPopup()->findChild<QTextBrowser*>(QStringLiteral("HoverDoc"));
                    const QString origFamily = context.settings.value(QStringLiteral("editor.fontFamily")).toString();
                    const int origFontSize = context.settings.value(QStringLiteral("editor.fontSize")).toInt();
                    const int origRowH = compList ? compList->sizeHintForRow(0) : 0;
                    const bool initFontOk = compList && compDoc && hoverDoc && origRowH > 0 &&
                                            compDoc->document()->defaultFont().family() == origFamily &&
                                            compDoc->document()->defaultFont().pixelSize() == origFontSize &&
                                            hoverDoc->document()->defaultFont().family() == origFamily &&
                                            hoverDoc->document()->defaultFont().pixelSize() == origFontSize;
                    const auto restoreFont = qScopeGuard([&] {
                        context.settings.setValue(QStringLiteral("editor.fontSize"), QJsonValue::Undefined, docs);
                        QApplication::processEvents();
                    });
                    const bool raised =
                        context.settings.setValue(QStringLiteral("editor.fontSize"), origFontSize + 6, docs);
                    QApplication::processEvents();
                    const bool syncedFontOk = raised && compList && compDoc && hoverDoc &&
                                              compDoc->document()->defaultFont().pixelSize() == origFontSize + 6 &&
                                              hoverDoc->document()->defaultFont().pixelSize() == origFontSize + 6 &&
                                              compList->sizeHintForRow(0) > origRowH;
                    if (!initFontOk || !syncedFontOk)
                        lspUiFailed << QStringLiteral("popupFontSync");
                }

                if (window.hoverPopup()->isVisible())
                    lspUiFailed << QStringLiteral("hoverNotDismissedByCompletion");
                if (!mainView->hasFocus())
                    lspUiFailed << QStringLiteral("completionStoleFocus");

                // 验证 Esc 关闭补全浮层
                QKeyEvent escPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
                QApplication::sendEvent(mainView, &escPress);
                QApplication::processEvents();
                if (window.completionPopup()->isVisible())
                    lspUiFailed << QStringLiteral("completionEscClose");

                // 再次打开补全，继续输入 "B" 在本地按模糊匹配过滤到 HelperBeta（不重新请求），随后 Enter 插入并一次撤销
                context.commands.run(QStringLiteral("editor.complete"));
                if (!waitUntil([&] { return window.completionPopup()->isVisible(); }, 3000)) {
                    lspUiFailed << QStringLiteral("completionReopen");
                } else {
                    QKeyEvent typeB(QEvent::KeyPress, Qt::Key_B, Qt::ShiftModifier, QStringLiteral("B"));
                    QApplication::sendEvent(mainView, &typeB);
                    QApplication::processEvents();
                    if (!window.completionPopup()->isVisible() ||
                        window.completionPopup()->selectedLabel() != QStringLiteral("HelperBeta")) {
                        lspUiFailed << QStringLiteral("completionLocalFilter(%1)")
                                           .arg(window.completionPopup()->selectedLabel());
                    } else {
                        const QByteArray beforeAccept = mainDoc->snapshotUtf8();
                        QKeyEvent retPress(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                        QApplication::sendEvent(mainView, &retPress);
                        QApplication::processEvents();
                        const QByteArray afterAccept = mainDoc->snapshotUtf8();
                        const bool inserted = !window.completionPopup()->isVisible() && afterAccept != beforeAccept &&
                                              afterAccept.contains("_ = sub.HelperBeta");
                        if (!inserted) {
                            lspUiFailed << QStringLiteral("completionInsert");
                        } else {
                            mainView->sci(SCI_UNDO);
                            QApplication::processEvents();
                            if (mainDoc->snapshotUtf8() != beforeAccept)
                                lspUiFailed << QStringLiteral("completionSingleUndo");
                        }
                    }
                }
            }

            // 9d. 多定义选择（光标置于 import 路径 "kestrel.test/uiselftest/sub" 上触发 F12，gopls 返回 sub/a.go 与
            // sub/b.go 两个位置，进入命令面板）
            const int importPos = mainSrc.indexOf("kestrel.test/uiselftest/sub") + 10;
            mainView->sci(SCI_GOTOPOS, importPos);
            context.commands.run(QStringLiteral("editor.goToDefinition"));
            const bool multiPicker = waitUntil(
                [&] { return window.commandPalette()->isOpen() && window.commandPalette()->visibleCount() >= 2; },
                5000);
            if (!multiPicker) {
                lspUiFailed << QStringLiteral("multiDefPicker");
            } else {
                window.commandPalette()->triggerSelected();
                const bool defOpened = waitUntil(
                    [&] {
                        if (window.commandPalette()->isOpen() || !docs.current())
                            return false;
                        const QString name = QFileInfo(docs.current()->path()).fileName();
                        return name == QStringLiteral("a.go") || name == QStringLiteral("b.go");
                    },
                    3000);
                if (!defOpened)
                    lspUiFailed << QStringLiteral("multiDefJump");
            }
        }

        window.closeDrawer();
        for (Document* d : docs.all())
            docs.close(d);
        window.problemsPanel()->clearAll();
        switchWorkspace(context.workspace, context.documents, QDir::currentPath());
        window.showExplorer();

        st->check(lspUiFailed.isEmpty(),
                  QStringLiteral("补全浮层插入一次撤销、悬停显示、Problems 点击跳转、多定义选择：%1")
                      .arg(lspUiFailed.isEmpty() ? QStringLiteral("全部通过") : lspUiFailed.join(',')));
    }

    // 10. LSP
    // 按需安装界面（4.17）：显式缺失路径提示与不再提示持久化、本地夹具安装进度/完成/失败状态栏与按钮、安装命令入口
    {
        QStringList installUiFailed;
        QTemporaryDir instTmp;
        if (!instTmp.isValid()) {
            installUiFailed << QStringLiteral("tempDir");
        } else {
            // 10a. 在主窗口通过正常 settings.json 入口将 lsp.java.command 设为不存在路径，触发真实 missing
            // 与“不再提示”持久化
            const QString settingsPath =
                QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/settings.json");
            const bool hadSettings = QFileInfo::exists(settingsPath);
            const QByteArray prevSettings = hadSettings ? readFile(settingsPath) : QByteArray("{}");
            const QJsonValue prevDismissed = context.session.value(QStringLiteral("lsp.installPromptDismissed"));
            auto applySettingsJson = [&](const QByteArray& json) {
                QDir().mkpath(QFileInfo(settingsPath).absolutePath());
                QFile sf(settingsPath);
                writeFile(sf, json);
                if (Document* sd = docs.open(settingsPath)) {
                    docs.save(sd);
                    docs.close(sd);
                }
            };
            bool settingsRestored = false;
            auto restoreSettingsNow = [&] {
                if (settingsRestored)
                    return;
                settingsRestored = true;
                applySettingsJson(prevSettings);
                if (!hadSettings)
                    QFile::remove(settingsPath);
            };
            const auto restoreSettings = qScopeGuard([&] {
                for (Document* d : docs.all())
                    docs.close(d);
                window.lspInstallToast()->dismiss();
                context.session.setValue(QStringLiteral("lsp.installPromptDismissed"), prevDismissed);
                sessionIdle(context.session);
                restoreSettingsNow();
            });

            window.lspInstallToast()->dismiss();
            context.session.setValue(QStringLiteral("lsp.installPromptDismissed"), QJsonArray{});
            sessionIdle(context.session);
            const QString fakeCmd1 = QDir::cleanPath(instTmp.filePath(QStringLiteral("no-such-jdtls-1.exe")));
            const QString fakeCmd2 = QDir::cleanPath(instTmp.filePath(QStringLiteral("no-such-jdtls-2.exe")));
            const QString fakePyCmd = QDir::cleanPath(instTmp.filePath(QStringLiteral("no-such-pyright.exe")));
            applySettingsJson(
                QJsonDocument(
                    QJsonObject{{QStringLiteral("lsp"),
                                 QJsonObject{{QStringLiteral("java"),
                                              QJsonObject{{QStringLiteral("command"), QJsonArray{fakeCmd1}}}},
                                             {QStringLiteral("python"),
                                              QJsonObject{{QStringLiteral("command"), QJsonArray{fakePyCmd}}}}}}})
                    .toJson(QJsonDocument::Compact));

            QFile explicitJava(instTmp.filePath(QStringLiteral("ExplicitMissing.java")));
            writeFile(explicitJava, "class ExplicitMissing {}\n");
            QFile explicitPy(instTmp.filePath(QStringLiteral("ExplicitMissing.py")));
            writeFile(explicitPy, "x = 1\n");
            window.raise();
            window.activateWindow();
            if (!waitUntil([&] { return window.isActiveWindow(); }, 1000))
                installUiFailed << QStringLiteral("activeBeforeMissing");
            Document* expDoc = docs.open(explicitJava.fileName());
            auto* mainToast = window.lspInstallToast();
            const bool expShown = expDoc && waitUntil([&] { return mainToast->isVisible(); }, 3000);
            if (!expShown) {
                installUiFailed << QStringLiteral("explicitMissingToast");
            } else {
                const bool buttonsOk =
                    !mainToast->installButton()->isVisible() && mainToast->specifyPathButton()->isVisible() &&
                    mainToast->dismissForeverButton()->isVisible() && !mainToast->retryButton()->isVisible() &&
                    !mainToast->viewLogButton()->isVisible();
                const bool textOk =
                    mainToast->titleText().contains(QStringLiteral("Java")) && !mainToast->bodyText().isEmpty();
                if (!buttonsOk)
                    installUiFailed << QStringLiteral("explicitMissingButtons");
                if (!textOk)
                    installUiFailed << QStringLiteral("explicitMissingText");
                if (!expDoc->view()->hasFocus()) {
                    DWORD foregroundPid = 0;
                    GetWindowThreadProcessId(GetForegroundWindow(), &foregroundPid);
                    qWarning() << "安装提示后焦点/活动窗口/前台PID" << QApplication::focusWidget()
                               << window.isActiveWindow() << foregroundPid;
                    installUiFailed << QStringLiteral("toastStoleFocus");
                }

                // 中项 #8：Java 卡片仍显示时打开缺失 Python 文件，不应覆盖 Java 卡片；关闭/不再提示 Java
                // 后应弹出排队中的 Python
                bool pyMissingArrived = false;
                const auto pyMissConn =
                    QObject::connect(&context.lsp, &Lsp::statusChanged, &window, [&](const QJsonObject& stObj) {
                        if (stObj.value(QStringLiteral("language")) == QStringLiteral("python") &&
                            stObj.value(QStringLiteral("state")) == QStringLiteral("missing")) {
                            pyMissingArrived = true;
                        }
                    });
                Document* expPyDoc = docs.open(explicitPy.fileName());
                const bool gotPyMissing = expPyDoc && waitUntil([&] { return pyMissingArrived; }, 3000);
                QApplication::processEvents();
                QObject::disconnect(pyMissConn);
                if (!gotPyMissing)
                    installUiFailed << QStringLiteral("queuedPyMissingSignal");
                if (!mainToast->isVisible() || mainToast->language() != QStringLiteral("java"))
                    installUiFailed << QStringLiteral("toastOverwrittenBySecondLang(%1)").arg(mainToast->language());

                // 点击“不再提示”，验证 state.json 持久化且自动切出排队的 Python 卡片（关闭 Python 后不再重弹 Java）
                mainToast->dismissForeverButton()->click();
                QApplication::processEvents();
                if (!mainToast->isVisible() || mainToast->language() != QStringLiteral("python"))
                    installUiFailed << QStringLiteral("queuedSecondLangNotShown(%1)").arg(mainToast->language());
                else
                    mainToast->closeButton()->click();
                const bool dismissedIdle = sessionIdle(context.session);
                if (mainToast->isVisible())
                    installUiFailed << QStringLiteral("dismissHide");
                if (expPyDoc)
                    docs.close(expPyDoc);

                const QString statePath = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
                                          QStringLiteral("/state.json");
                const QJsonArray persisted = QJsonDocument::fromJson(readFile(statePath))
                                                 .object()
                                                 .value(QStringLiteral("lsp.installPromptDismissed"))
                                                 .toArray();
                bool hasJavaInState = false;
                for (const QJsonValue& v : persisted)
                    hasJavaInState |= (v.toString() == QStringLiteral("java"));
                if (!dismissedIdle || !hasJavaInState)
                    installUiFailed << QStringLiteral("stateJsonDismissed");

                // 变更显式命令再次触发真实 missing 信号，确认界面抑制提示
                docs.close(expDoc);
                bool secondMissingSeen = false;
                const auto missConn =
                    QObject::connect(&context.lsp, &Lsp::statusChanged, &window, [&](const QJsonObject& stObj) {
                        if (stObj.value(QStringLiteral("language")) == QStringLiteral("java") &&
                            stObj.value(QStringLiteral("state")) == QStringLiteral("missing")) {
                            secondMissingSeen = true;
                        }
                    });
                applySettingsJson(
                    QJsonDocument(
                        QJsonObject{{QStringLiteral("lsp"),
                                     QJsonObject{{QStringLiteral("java"),
                                                  QJsonObject{{QStringLiteral("command"), QJsonArray{fakeCmd2}}}}}}})
                        .toJson(QJsonDocument::Compact));
                Document* expDoc2 = docs.open(explicitJava.fileName());
                const bool gotSecondMissing = expDoc2 && waitUntil([&] { return secondMissingSeen; }, 3000);
                QApplication::processEvents();
                QObject::disconnect(missConn);
                if (!gotSecondMissing)
                    installUiFailed << QStringLiteral("secondMissingSignal");
                if (mainToast->isVisible())
                    installUiFailed << QStringLiteral("dismissedReshown");
                if (expDoc2)
                    docs.close(expDoc2);
            }

            // 先恢复干净 settings.json，避免影响下方离线夹具安装场景
            restoreSettingsNow();

            // 10b. 复用 checkLspInstall 的离线 LspInstallResources 正常入口（默认命令找不到，commandExplicit=false），
            // 验证可安装提示、进度/完成状态栏变化、真实 C/C++ 共享 clangd 提示与去重、失败重试/日志按钮、
            // 真实 serversChanged 刷新安装列表与跨工作区进度补发。
            const QString pythonExe = QStandardPaths::findExecutable(QStringLiteral("python"));
            const QString archivePath = instTmp.filePath(QStringLiteral("ui-fixture.zip"));
            QProcess pack;
            pack.start(pythonExe,
                       {QStringLiteral("-S"), QStringLiteral("-c"),
                        QStringLiteral("import sys,zipfile; z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED); "
                                       "z.write(sys.argv[2],'fixture.py'); z.close()"),
                        archivePath, QDir::current().filePath(QStringLiteral("core/testdata/lsp_install.py"))});
            const bool packed = pack.waitForFinished(kTimeoutMs) && pack.exitCode() == 0;
            if (!packed) {
                installUiFailed << QStringLiteral("packFixture");
            } else {
                const QByteArray digest =
                    QCryptographicHash::hash(readFile(archivePath), QCryptographicHash::Sha256).toHex();
                const QString releaseFlag = instTmp.filePath(QStringLiteral("release.flag"));
                // 供 bad 轮次保持真实安装进行中直至切工作区后再放行退出，避免手工 emit installProgress/serversChanged。
                QFile goStub(instTmp.filePath(QStringLiteral("go.cmd")));
                writeFile(goStub,
                          (QStringLiteral("@echo off\r\n"
                                          "if \"%1\"==\"version\" (\r\n"
                                          "echo go version go1.99.0 windows/amd64\r\n"
                                          "exit /b 0\r\n"
                                          ")\r\n\"") +
                           QDir::toNativeSeparators(pythonExe) +
                           QStringLiteral("\" -S -c \"import os,sys,time; end=time.monotonic()+5; "
                                          "[time.sleep(0.02) for _ in iter(lambda: not os.path.exists(sys.argv[1]) and "
                                          "time.monotonic()<end, False)]\" \"") +
                           QDir::toNativeSeparators(releaseFlag) + QStringLiteral("\"\r\nexit /b 1\r\n"))
                              .toUtf8());

                auto makeRes = [&](bool bad) {
                    const QJsonObject dl{
                        {QStringLiteral("localFile"), archivePath},
                        {QStringLiteral("bytes"), QFileInfo(archivePath).size()},
                        {QStringLiteral("archive"), QStringLiteral("zip")},
                        {QStringLiteral("sha256"), QString::fromLatin1(bad ? QByteArray(64, '0') : digest)}};
                    const QJsonObject javaEntry{
                        {QStringLiteral("name"), QStringLiteral("fixture-java")},
                        {QStringLiteral("language"), QStringLiteral("java")},
                        {QStringLiteral("version"), QStringLiteral("1")},
                        {QStringLiteral("method"), QStringLiteral("wheels")},
                        {QStringLiteral("command"),
                         QJsonArray{pythonExe, QStringLiteral("-S"), QStringLiteral("${installDir}/fixture.py")}},
                        {QStringLiteral("downloads"), QJsonArray{dl}}};
                    QJsonObject clangdEntry{
                        {QStringLiteral("name"), QStringLiteral("clangd")},
                        {QStringLiteral("language"), QStringLiteral("cpp")},
                        {QStringLiteral("languageAliases"), QJsonArray{QStringLiteral("c")}},
                        {QStringLiteral("version"), QStringLiteral("23.1.0")},
                        {QStringLiteral("method"), bad ? QStringLiteral("goInstall") : QStringLiteral("zip")},
                        {QStringLiteral("command"),
                         QJsonArray{pythonExe, QStringLiteral("-S"), QStringLiteral("${installDir}/fixture.py")}},
                        {QStringLiteral("downloads"), bad ? QJsonArray{} : QJsonArray{dl}}};
                    if (bad) {
                        clangdEntry.insert(QStringLiteral("prerequisite"),
                                           QJsonObject{{QStringLiteral("tool"), QStringLiteral("go")},
                                                       {QStringLiteral("major"), 1},
                                                       {QStringLiteral("minor"), 99}});
                        clangdEntry.insert(QStringLiteral("module"), QStringLiteral("kestrel.test/clangd-ui@v1.0.0"));
                    }
                    return LspInstallResources{
                        instTmp.filePath(bad ? QStringLiteral("ui-bad") : QStringLiteral("ui-good")),
                        QJsonDocument(QJsonArray{javaEntry, clangdEntry}).toJson(QJsonDocument::Compact)};
                };

                for (bool bad : {false, true}) {
                    const QByteArray prevPath = qgetenv("PATH");
                    const auto restorePath = qScopeGuard([&] {
                        if (bad)
                            qputenv("PATH", prevPath);
                    });
                    const auto releaseGuard = qScopeGuard([&] {
                        if (bad && !QFileInfo::exists(releaseFlag)) {
                            QFile f(releaseFlag);
                            writeFile(f, "done\n");
                        }
                    });
                    if (bad) {
                        QFile::remove(releaseFlag);
                        qputenv("PATH", QDir::toNativeSeparators(instTmp.path()).toLocal8Bit() + ';' + prevPath);
                    }

                    Settings localSettings;
                    const LspInstallResources res = makeRes(bad);
                    CoreBridge localBridge(instTmp.filePath(QStringLiteral("logs")), localSettings, res);
                    Session localSession(instTmp.filePath(bad ? QStringLiteral("ui-bad-state.json")
                                                              : QStringLiteral("ui-good-state.json")));
                    Workspace localWorkspace(localSession, localSettings);
                    Documents localDocs(context.themes, localSettings, localWorkspace, localSession);
                    Commands localCommands(nullptr);
                    Git localGit(localBridge, localWorkspace, localDocs);
                    quint64 installSession = 0;
                    QObject::connect(&localBridge, &CoreBridge::lspServers, &localBridge,
                                     [&](quint64 sessionId, const QJsonObject&) { installSession = sessionId; });
                    Lsp localLsp(localBridge, localWorkspace, localDocs, localSettings);
                    Tasks localTasks(localBridge, localWorkspace, localDocs, localSettings, localSession);
                    QObject::connect(&localTasks, &Tasks::cmakeContextsChanged, &localLsp, &Lsp::setCmakeContexts);
                    localLsp.setCmakeContexts(localTasks.cmakeContexts());
                    SingleInstance localWindows(SingleInstance::serverName("install-ui"), instTmp.filePath("locks"));
                    const AppContext localCtx{localBridge, context.themes, localSession, localSettings, localWorkspace,
                                              localDocs,   localCommands,  localGit,     localLsp,      localTasks, localWindows};
                    MainWindow localWin(localCtx);
                    if (localWin.windowTitle() != QStringLiteral("Kestrel — 无项目"))
                        installUiFailed << QStringLiteral("emptyWindowTitle(%1)").arg(localWin.windowTitle());
                    localWin.resize(960, 620);
                    localWin.show();
                    QApplication::processEvents();

                    // 与 checkLspInstall 相同：经正常 lsp_configure 注入缺失默认命令（commandExplicit=false）。
                    const bool sessionReady = waitUntil([&] { return installSession != 0; }, 2000);
                    if (sessionReady) {
                        QJsonObject options = localSettings.value(QStringLiteral("lsp")).toObject();
                        for (const QString& lang :
                             {QStringLiteral("java"), QStringLiteral("c"), QStringLiteral("cpp")}) {
                            QJsonObject svc = options.value(lang).toObject();
                            svc.insert(QStringLiteral("command"),
                                       QJsonArray{QStringLiteral("kestrel-selftest-missing-") + lang});
                            svc.insert(QStringLiteral("commandExplicit"), false);
                            options.insert(lang, svc);
                        }
                        localBridge.core().lsp_configure(
                            installSession, localWorkspace.root().toStdString(),
                            QJsonDocument(options).toJson(QJsonDocument::Compact).toStdString(), false);
                    }
                    const bool catalogReady =
                        sessionReady &&
                        waitUntil(
                            [&] {
                                bool hasClangd = false;
                                for (const QJsonValue& v : localLsp.servers()) {
                                    const QJsonObject o = v.toObject();
                                    if (o.value(QStringLiteral("language")) == QStringLiteral("cpp") &&
                                        o.value(QStringLiteral("state")) == QStringLiteral("notInstalled") &&
                                        o.value(QStringLiteral("installable")).toBool()) {
                                        hasClangd = true;
                                    }
                                }
                                return hasClangd;
                            },
                            2000);
                    if (!catalogReady)
                        installUiFailed << (bad ? QStringLiteral("badCatalog") : QStringLiteral("goodCatalog"));

                    bool sawInstallingStatus = false;
                    const auto progConn =
                        QObject::connect(&localLsp, &Lsp::installProgress, &localWin, [&](const QJsonObject& p) {
                            const QString ph = p.value(QStringLiteral("phase")).toString();
                            if (ph != QStringLiteral("completed") && ph != QStringLiteral("failed") &&
                                localWin.statusBar()->lspStatusText().contains(
                                    QStringLiteral("正在安装 fixture-java"))) {
                                sawInstallingStatus = true;
                            }
                        });

                    QFile src(instTmp.filePath(bad ? QStringLiteral("UiBad.java") : QStringLiteral("UiGood.java")));
                    writeFile(src, "class UiInstallFixture {}\n");
                    Document* d = localDocs.open(src.fileName());
                    auto* toast = localWin.lspInstallToast();
                    const bool shown = d && waitUntil([&] { return toast->isVisible(); }, 3000);
                    if (!shown) {
                        installUiFailed << (bad ? QStringLiteral("badMissingToast")
                                                : QStringLiteral("goodMissingToast"));
                    } else {
                        if (!bad) {
                            const bool installableBtns = toast->installButton()->isVisible() &&
                                                         toast->specifyPathButton()->isVisible() &&
                                                         toast->dismissForeverButton()->isVisible();
                            if (!installableBtns)
                                installUiFailed << QStringLiteral("installableButtons");
                        }

                        // 点击 [安装] 按钮经真实门面触发安装
                        toast->installButton()->click();
                        if (!bad) {
                            const bool doneReady = waitUntil(
                                [&] {
                                    return !toast->isVisible() &&
                                           localWin.statusBar()->lspStatusText().contains(QStringLiteral("就绪"));
                                },
                                4000);
                            if (!sawInstallingStatus)
                                installUiFailed << QStringLiteral("progressStatusBar");
                            if (!doneReady)
                                installUiFailed << QStringLiteral("completedAutoCloseAndReady");

                            // U3：复用离线 LspInstallResources 真实入口，连续打开 .cpp 与 .c 仅出一张共享 clangd 卡片，
                            // 状态栏显示 LSP(C++)/LSP(C) 未安装，“不再提示”同时写入 c/cpp 且无排队第二张卡片。
                            bool cppMissing = false;
                            bool cMissing = false;
                            const auto ccConn = QObject::connect(
                                &localLsp, &Lsp::statusChanged, &localWin, [&](const QJsonObject& stObj) {
                                    if (stObj.value(QStringLiteral("state")) != QStringLiteral("missing"))
                                        return;
                                    if (stObj.value(QStringLiteral("language")) == QStringLiteral("cpp"))
                                        cppMissing = true;
                                    if (stObj.value(QStringLiteral("language")) == QStringLiteral("c"))
                                        cMissing = true;
                                });
                            QFile cppFile(instTmp.filePath(QStringLiteral("UiShared.cpp")));
                            writeFile(cppFile, "int main() { return 0; }\n");
                            Document* cppDoc = localDocs.open(cppFile.fileName());
                            const bool cppOk =
                                cppDoc && waitUntil([&] { return cppMissing && toast->isVisible(); }, 3000);
                            const bool ccStatusOk =
                                cppOk && localWin.statusBar()->lspStatusText() == QStringLiteral("LSP(C++) 未安装");
                            const bool ccToastOk = cppOk && toast->titleText().contains(QStringLiteral("C/C++")) &&
                                                   toast->titleText().contains(QStringLiteral("clangd"));
                            QFile cFile(instTmp.filePath(QStringLiteral("ui_shared.c")));
                            writeFile(cFile, "int value = 0;\n");
                            Document* cDoc = localDocs.open(cFile.fileName());
                            const bool cOk = cDoc && waitUntil([&] { return cMissing; }, 3000);
                            QApplication::processEvents();
                            const bool cStatusOk =
                                cOk && localWin.statusBar()->lspStatusText() == QStringLiteral("LSP(C) 未安装");
                            toast->dismissForeverButton()->click();
                            const bool ccDismissIdle = sessionIdle(localSession);
                            const QJsonArray ccDismissed =
                                localSession.value(QStringLiteral("lsp.installPromptDismissed")).toArray();
                            bool hasC = false, hasCpp = false;
                            for (const QJsonValue& v : ccDismissed) {
                                hasC |= (v.toString() == QStringLiteral("c"));
                                hasCpp |= (v.toString() == QStringLiteral("cpp"));
                            }
                            if (!ccDismissIdle || !ccStatusOk || !cStatusOk || !ccToastOk || toast->isVisible() ||
                                !hasC || !hasCpp)
                                installUiFailed << QStringLiteral("ccSharedToastAndDismiss");
                            QObject::disconnect(ccConn);
                            if (cDoc)
                                localDocs.close(cDoc);
                            if (cppDoc)
                                localDocs.close(cppDoc);
                        } else {
                            const bool failedShown = waitUntil(
                                [&] { return toast->isVisible() && toast->mode() == LspInstallToast::Mode::Failed; },
                                3000);
                            if (!failedShown) {
                                installUiFailed << QStringLiteral("failedToast");
                            } else {
                                const bool failBtns =
                                    toast->retryButton()->isVisible() && toast->viewLogButton()->isVisible() &&
                                    !toast->installButton()->isVisible() && !toast->bodyText().isEmpty();
                                if (!failBtns)
                                    installUiFailed << QStringLiteral("failedButtons");
                                if (!localWin.statusBar()->lspStatusText().contains(QStringLiteral("失败")))
                                    installUiFailed << QStringLiteral("failedStatusBar");
                                // 查看日志入口必须读取当前 CoreBridge::logDirectory()
                                toast->viewLogButton()->click();
                                QApplication::processEvents();
                                Document* logDoc = localDocs.current();
                                const QString expectedLogDir =
                                    QDir::cleanPath(QDir::fromNativeSeparators(localBridge.logDirectory()));
                                const bool logDirOk =
                                    logDoc && QDir::cleanPath(
                                                  QDir::fromNativeSeparators(QFileInfo(logDoc->path()).absolutePath()))
                                                      .compare(expectedLogDir, Qt::CaseInsensitive) == 0;
                                if (!logDirOk)
                                    installUiFailed << QStringLiteral("viewLogDirectory");
                                if (logDoc && logDoc != d)
                                    localDocs.close(logDoc);
                                localDocs.setCurrent(d);

                                // 低项 #5 + R3 C/C++ 安装列表：经真实 Rust 安装触发
                                // serversChanged，面板保持打开并同步显示 clangd（C）/ clangd（C++）共用“安装中”，按 Esc
                                // 关闭后焦点回到编辑器。
                                localWin.raise();
                                localWin.activateWindow();
                                d->view()->setFocus();
                                QApplication::processEvents();
                                localCommands.run(QStringLiteral("lsp.install"));
                                auto* localPalList = localWin.commandPalette()->findChild<QListView*>("PaletteList");
                                auto* localPalInput = localWin.commandPalette()->findChild<QLineEdit*>("PaletteInput");
                                const bool palOpened = waitUntil(
                                    [&] {
                                        return localWin.commandPalette()->isOpen() &&
                                               localWin.commandPalette()->visibleCount() >= 2;
                                    },
                                    2000);
                                localLsp.install(QStringLiteral("cpp"));
                                const bool ccServersOk =
                                    palOpened && waitUntil(
                                                     [&] {
                                                         if (!localWin.commandPalette()->isOpen() || !localPalList ||
                                                             !localPalList->model())
                                                             return false;
                                                         bool foundC = false, foundCpp = false;
                                                         for (int i = 0; i < localPalList->model()->rowCount(); ++i) {
                                                             const QModelIndex idx = localPalList->model()->index(i, 0);
                                                             const QString title = idx.data(Qt::DisplayRole).toString();
                                                             const QString badge =
                                                                 idx.data(Qt::UserRole + 2).toString();
                                                             if (title == QStringLiteral("clangd（C） · 23.1.0") &&
                                                                 badge == QStringLiteral("安装中"))
                                                                 foundC = true;
                                                             if (title == QStringLiteral("clangd（C++） · 23.1.0") &&
                                                                 badge == QStringLiteral("安装中"))
                                                                 foundCpp = true;
                                                         }
                                                         return foundC && foundCpp;
                                                     },
                                                     3000);
                                if (!ccServersOk)
                                    installUiFailed << QStringLiteral("ccInstallListSharedState");
                                QKeyEvent escPal(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
                                QApplication::sendEvent(localPalInput, &escPal);
                                QApplication::processEvents();
                                if (localWin.commandPalette()->isOpen() || !d->view()->hasFocus())
                                    installUiFailed << QStringLiteral("installPaletteCloseFocus");

                                // 中项 #6：切换工作区后旧失败卡片关闭且不复活；Rust
                                // 真实补发的进行中进度只更新状态栏不弹卡片； 随后放行该非本会话安装失败也不得弹卡片。
                                bool sawReplayedProgress = false;
                                bool sawNonSessionFailed = false;
                                const auto replayConn = QObject::connect(
                                    &localLsp, &Lsp::installProgress, &localWin, [&](const QJsonObject& p) {
                                        const QString ph = p.value(QStringLiteral("phase")).toString();
                                        if (ph == QStringLiteral("failed"))
                                            sawNonSessionFailed = true;
                                        else if (ph != QStringLiteral("completed"))
                                            sawReplayedProgress = true;
                                    });
                                QTemporaryDir nextWs;
                                switchWorkspace(localWorkspace, localDocs, nextWs.path());
                                QApplication::processEvents();
                                if (toast->isVisible())
                                    installUiFailed << QStringLiteral("oldFailedToastAfterWsSwitch");
                                if (auto* lspBtn = localWin.statusBar()->findChild<QPushButton*>("StatusLspBtn")) {
                                    lspBtn->click();
                                    QApplication::processEvents();
                                    if (toast->isVisible())
                                        installUiFailed << QStringLiteral("statusClickResurrectedOldFailed");
                                    localWin.commandPalette()->closePalette();
                                }
                                const bool replayedOk = waitUntil(
                                    [&] {
                                        return sawReplayedProgress &&
                                               localWin.statusBar()->lspStatusText().contains(QStringLiteral("clangd"));
                                    },
                                    3000);
                                if (!replayedOk || toast->isVisible())
                                    installUiFailed << QStringLiteral("replayedProgressToastOrStatus");
                                QFile releaseFile(releaseFlag);
                                writeFile(releaseFile, "release\n");
                                const bool nonSessionFailArrived = waitUntil([&] { return sawNonSessionFailed; }, 3000);
                                QApplication::processEvents();
                                if (!nonSessionFailArrived || toast->isVisible())
                                    installUiFailed << QStringLiteral("nonSessionFailurePoppedToast");
                                QObject::disconnect(replayConn);
                            }
                        }
                    }

                    QObject::disconnect(progConn);
                    for (Document* opened : localDocs.all())
                        localDocs.close(opened);
                    localWin.hide();
                    QApplication::processEvents();
                }
            }
        }

        st->check(installUiFailed.isEmpty(),
                  QStringLiteral("LSP 缺失提示、本地夹具安装进度/完成/失败、命令入口与不再提示持久化：%1")
                      .arg(installUiFailed.isEmpty() ? QStringLiteral("全部通过") : installUiFailed.join(',')));
    }

    // 11. 4.18 任务界面（U1 + U2 + U4 + T2）：不含 CMake 的轻量夹具，验证界面专属行为
    // （快捷键与启用状态、分组排序与预览、恢复不自动运行与 lastTask 复用、识别中 Shift+F5/切标签不卡住、
    // starting 关闭标签不重现、外部修改 tasks.json 失效）。
    {
        QStringList taskUiFailed;
        QTemporaryDir tmp;
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python.exe"));
        if (!tmp.isValid() || python.isEmpty()) {
            taskUiFailed << QStringLiteral("fixtureEnv");
        } else {
            // 轻量 Go 标记（无子进程探测）提供 build/test/run 三组用于验证界面排序，不触发 CMake/VsDevCmd。
            QFile goMod(tmp.filePath(QStringLiteral("go.mod")));
            writeFile(goMod, "module example.com/kestrelui\n");
            QFile mainGo(tmp.filePath(QStringLiteral("main.go")));
            writeFile(mainGo, "package main\nfunc main() {}\n");
            const QString taskMarker = tmp.filePath(QStringLiteral("ran.marker"));
            const QJsonArray definitions{
                QJsonObject{
                    {QStringLiteral("label"), QStringLiteral("fast")},
                    {QStringLiteral("command"),
                     QJsonArray{python, QStringLiteral("-S"), QStringLiteral("-c"),
                                QStringLiteral("import os; print('KESTREL_' + os.environ['KESTREL_TASK_TOKEN']); "
                                               "open(os.environ['KESTREL_TASK_MARKER'], 'w', "
                                               "encoding='utf-8').write('ran')")}},
                    {QStringLiteral("cwd"), tmp.path()},
                    {QStringLiteral("env"),
                     QJsonObject{{QStringLiteral("KESTREL_TASK_TOKEN"), QStringLiteral("TASK_ENV_OK")},
                                 {QStringLiteral("KESTREL_TASK_MARKER"), taskMarker}}}},
                QJsonObject{{QStringLiteral("label"), QStringLiteral("tree")},
                            {QStringLiteral("command"), QJsonArray{python, QStringLiteral("-S"), QStringLiteral("-c"),
                                                                   QStringLiteral("import time; time.sleep(60)")}},
                            {QStringLiteral("cwd"), tmp.path()}}};
            QDir().mkpath(tmp.filePath(QStringLiteral(".kestrel")));
            QFile tasksFile(tmp.filePath(QStringLiteral(".kestrel/tasks.json")));
            writeFile(tasksFile, QJsonDocument(definitions).toJson());

            const QString workspaceKey =
                QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(tmp.path()).absoluteFilePath())).toCaseFolded();
            const QString restoredFile = tmp.filePath(QStringLiteral("restored.txt"));
            QFile restored(restoredFile);
            writeFile(restored, "restored fixture\n");
            const QString otherFile = tmp.filePath(QStringLiteral("other.txt"));
            QFile other(otherFile);
            writeFile(other, "other fixture\n");
            const auto statePath = tmp.filePath(QStringLiteral("state.json"));
            {
                Session seedSession(statePath);
                seedSession.setValue(
                    QStringLiteral("workspace.lastTask"),
                    QJsonObject{{workspaceKey, QJsonObject{{QStringLiteral("id"), QStringLiteral("user:fast")},
                                                           {QStringLiteral("label"), QStringLiteral("fast")}}}});
                seedSession.setValue(
                    QStringLiteral("workspace.tabs"),
                    QJsonObject{
                        {workspaceKey, QJsonObject{{QStringLiteral("tabs"),
                                                    QJsonArray{QJsonObject{{QStringLiteral("path"), restoredFile},
                                                                           {QStringLiteral("cursor"), 0},
                                                                           {QStringLiteral("firstLine"), 0}}}},
                                                   {QStringLiteral("active"), 0}}}});
            }
            // 通过重新读取落盘的 state.json 模拟下次启动，确认打开工作区不会自动运行任务。
            Session localSession(statePath);
            Workspace localWorkspace(localSession, context.settings);
            CoreBridge localBridge(tmp.filePath(QStringLiteral("logs")), context.settings);
            Documents localDocs(context.themes, context.settings, localWorkspace, localSession,
                                tmp.filePath(QStringLiteral("backup")));
            Commands localCommands(nullptr);
            Git localGit(localBridge, localWorkspace, localDocs);
            Lsp localLsp(localBridge, localWorkspace, localDocs, context.settings);
            Tasks localTasks(localBridge, localWorkspace, localDocs, context.settings, localSession,
                             TaskResources{tasksFile.fileName()});
            connectTaskRuntime(localDocs, localTasks, localLsp);
            localLsp.setCmakeContexts(localTasks.cmakeContexts());

            QHash<quint64, QJsonObject> localTaskStates;
            QStringList localTaskMessages;
            bool initialFixtureList = false;
            QObject::connect(&localTasks, &Tasks::stateChanged, &localTasks, [&](const QJsonObject& state) {
                localTaskStates.insert(state.value("runId").toString().toULongLong(), state);
            });
            QObject::connect(&localTasks, &Tasks::message, &localTasks,
                             [&](const QString& message) { localTaskMessages.append(message); });
            QObject::connect(&localTasks, &Tasks::listChanged, &localTasks, [&](quint64, const QJsonArray& items) {
                initialFixtureList = std::any_of(items.cbegin(), items.cend(), [](const QJsonValue& item) {
                    return item.toObject().value("source").toString() == QStringLiteral("user");
                });
            });
            switchWorkspace(localWorkspace, localDocs, tmp.path());
            localTasks.setCurrentFile(mainGo.fileName());
            const bool openedWithoutAutoRun = localTaskStates.isEmpty() && !QFileInfo::exists(taskMarker) &&
                                              localSession.value(QStringLiteral("workspace.lastTask"))
                                                      .toObject()
                                                      .value(workspaceKey)
                                                      .toObject()
                                                      .value(QStringLiteral("id"))
                                                      .toString() == QStringLiteral("user:fast");
            if (!openedWithoutAutoRun || !localTaskStates.isEmpty())
                taskUiFailed << QStringLiteral("workspaceRestoreDidNotAutoRun");

            SingleInstance localWindows(SingleInstance::serverName("tasks-ui"), tmp.filePath("locks"));
            const AppContext localCtx{localBridge, context.themes, localSession, context.settings, localWorkspace,
                                      localDocs,   localCommands,  localGit,     localLsp,         localTasks, localWindows};
            MainWindow localWin(localCtx);
            bool taskWatchReady = false;
            const auto watchConn = QObject::connect(localWin.fileEvents(), &FileEvents::changed, &localWin,
                                                    [&](const QJsonObject&) { taskWatchReady = true; });
            connectTaskRuntime(*localWin.fileEvents(), localTasks);
            localWin.resize(1100, 720);
            localWin.show();
            // 等待初始 watch_set 的首轮 rescan 批次落地，避免其恰好落在 tasks.runLast 列表核验与启动之间触发失效。
            waitUntil([&] { return taskWatchReady; }, 2000);
            QObject::disconnect(watchConn);

            // 1) 命令与确认快捷键注册校验（tasks.stop 初始无任务时禁用）
            auto findCmd = [&](const QString& id) -> const Command* {
                for (const Command& c : localCommands.all()) {
                    if (c.id == id)
                        return &c;
                }
                return nullptr;
            };
            const Command* cShow = findCmd(QStringLiteral("tasks.show"));
            const Command* cLast = findCmd(QStringLiteral("tasks.runLast"));
            const Command* cBuild = findCmd(QStringLiteral("tasks.build"));
            const Command* cStop = findCmd(QStringLiteral("tasks.stop"));
            const Command* cOpenRecent = findCmd(QStringLiteral("workspace.openRecent"));
            const Command* cWindowNew = findCmd(QStringLiteral("window.new"));
            const Command* cOpenInNewWindow = findCmd(QStringLiteral("workspace.openInNewWindow"));
            QAction* stopAction = localCommands.findChild<QAction*>(QStringLiteral("tasks.stop"));
            if (!cShow || !cLast || !cBuild || !cStop || !cOpenRecent || !cWindowNew || !cOpenInNewWindow ||
                !stopAction || cShow->key != QKeySequence(Qt::Key_F5) ||
                cLast->key != QKeySequence(Qt::CTRL | Qt::Key_F5) ||
                cBuild->key != QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_B) ||
                cStop->key != QKeySequence(Qt::SHIFT | Qt::Key_F5) ||
                cOpenRecent->key != QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O) || !cWindowNew->key.isEmpty() ||
                !cOpenInNewWindow->key.isEmpty() || stopAction->isEnabled()) {
                taskUiFailed << QStringLiteral("commandsAndShortcuts");
            }

            // 2) 从面板打开任务列表，校验重复触发不叠加第二面板、分组排序（自定义 → 构建 → 测试 → 运行）与完整详情预览
            localCommands.run(QStringLiteral("tasks.show"));
            localCommands.run(QStringLiteral("tasks.show"));
            CommandPalette* pal = localWin.commandPalette();
            if (localWin.findChildren<CommandPalette*>().size() != 1)
                taskUiFailed << QStringLiteral("singlePaletteOnRepeatF5");
            auto* palList = pal->findChild<QListView*>(QStringLiteral("PaletteList"));
            auto paletteHasTitle = [&](const QString& expected) {
                if (!pal->isOpen() || !palList || !palList->model())
                    return false;
                for (int i = 0; i < palList->model()->rowCount(); ++i) {
                    if (palList->model()->index(i, 0).data(Qt::DisplayRole).toString() == expected)
                        return true;
                }
                return false;
            };
            const bool listReady = waitUntil([&] { return paletteHasTitle(QStringLiteral("运行：fast")); }, 3000);
            if (!listReady) {
                taskUiFailed << QStringLiteral("paletteList");
            } else {
                if (!initialFixtureList || !openedWithoutAutoRun || !localTaskStates.isEmpty() ||
                    QFileInfo::exists(taskMarker))
                    taskUiFailed << QStringLiteral("workspaceRestoreDidNotAutoRun");
                const QString firstTitle = palList->model()->index(0, 0).data(Qt::DisplayRole).toString();
                const QString detail = pal->currentDetailText();
                int buildRow = -1, testRow = -1, runRow = -1;
                for (int i = 0; i < palList->model()->rowCount(); ++i) {
                    const QString g = palList->model()->index(i, 0).data(Qt::UserRole + 1).toString();
                    if (buildRow < 0 && g == QStringLiteral("构建"))
                        buildRow = i;
                    if (testRow < 0 && g == QStringLiteral("测试"))
                        testRow = i;
                    if (runRow < 0 && g == QStringLiteral("运行"))
                        runRow = i;
                }
                if (firstTitle != QStringLiteral("运行：fast") ||
                    !detail.contains(QStringLiteral("KESTREL_TASK_TOKEN=TASK_ENV_OK")) ||
                    !detail.contains(tmp.path()) || buildRow <= 0 || testRow <= buildRow || runRow <= testRow) {
                    taskUiFailed << QStringLiteral("paletteOrderAndDetail");
                }

                // 3) 恢复的 lastTask 经 tasks.runLast 执行，再重跑复用原标签页并核验状态栏
                localCommands.run(QStringLiteral("tasks.runLast"));
                pal->closePalette();
                auto* tabsBar = localWin.findChild<QWidget*>(QStringLiteral("TerminalTabsBar"));
                auto taskTabButtons = [&] {
                    QList<QPushButton*> btns;
                    if (tabsBar) {
                        for (QPushButton* b : tabsBar->findChildren<QPushButton*>(QStringLiteral("TerminalTabBtn"))) {
                            if (b->text() != QStringLiteral("终端"))
                                btns.append(b);
                        }
                    }
                    return btns;
                };
                const bool fastDone = waitUntil(
                    [&] {
                        const auto btns = taskTabButtons();
                        const bool restoredLastTaskRan =
                            std::any_of(localTaskStates.cbegin(), localTaskStates.cend(), [](const QJsonObject& state) {
                                return state.value("taskId").toString() == QStringLiteral("user:fast") &&
                                       state.value("state").toString() == QStringLiteral("exited") &&
                                       state.value("exitCode").toInt(-1) == 0;
                            });
                        return btns.size() == 1 && restoredLastTaskRan &&
                               btns.first()->text() == QStringLiteral("fast · 退出码 0") &&
                               localWin.statusBar()->taskStatusText() == QStringLiteral("fast · 退出码 0") &&
                               !stopAction->isEnabled() && readFile(taskMarker) == QByteArrayLiteral("ran");
                    },
                    5000);
                TerminalView* fastView = localWin.findChild<TerminalView*>();
                const quint64 firstFastTermId = fastView ? fastView->terminalId() : 0;
                if (!fastDone || firstFastTermId == 0)
                    taskUiFailed << QStringLiteral("restoredLastTaskTabAndMarker");

                localCommands.run(QStringLiteral("tasks.runLast"));
                const bool rerunOk = waitUntil(
                    [&] {
                        const auto btns = taskTabButtons();
                        TerminalView* curView = localWin.findChild<TerminalView*>();
                        return btns.size() == 1 && curView && curView->terminalId() != 0 &&
                               curView->terminalId() != firstFastTermId &&
                               btns.first()->text() == QStringLiteral("fast · 退出码 0") &&
                               localWin.statusBar()->taskStatusText() == QStringLiteral("fast · 退出码 0");
                    },
                    5000);
                if (!rerunOk)
                    taskUiFailed << QStringLiteral("rerunReuseTab");

                // 4) T2：外部改写 tasks.json 后走真实 FileEvents→Tasks 连接；此时 lastTask 为 user:fast，
                // 运行上次任务应识别已删除项而不执行旧缓存，并回退打开新列表（仅含 user:tree）。
                QFile::remove(taskMarker);
                bool taskFileEventSeen = false;
                const auto taskFileEventConnection = QObject::connect(
                    localWin.fileEvents(), &FileEvents::changed, &localTasks, [&](const QJsonObject& batch) {
                        for (const auto& value : batch.value("changes").toArray()) {
                            const auto path = value.toObject().value("path").toString();
                            if (path.compare(tasksFile.fileName(), Qt::CaseInsensitive) == 0)
                                taskFileEventSeen = true;
                        }
                    });
                writeFile(tasksFile, QJsonDocument(QJsonArray{definitions[1]}).toJson());
                const int statesBeforeExternalEdit = localTaskStates.size();
                const bool taskFileEventDelivered = waitUntil([&] { return taskFileEventSeen; }, 3000);
                QObject::disconnect(taskFileEventConnection);
                localCommands.run(QStringLiteral("tasks.runLast"));
                const bool externalTasksReloaded =
                    taskFileEventDelivered &&
                    waitUntil(
                        [&] {
                            return std::any_of(localTaskMessages.cbegin(), localTaskMessages.cend(),
                                               [](const QString& message) {
                                                   return message.contains(QStringLiteral("任务已删除或改名"));
                                               }) &&
                                   paletteHasTitle(QStringLiteral("运行：tree"));
                        },
                        3000) &&
                    !QFileInfo::exists(taskMarker) && localTaskStates.size() == statesBeforeExternalEdit;
                if (!externalTasksReloaded)
                    taskUiFailed << QStringLiteral("externalTaskFileInvalidation");
                pal->closePalette();
                // 外部修改已清空 Rust 交付缓存，刷新一次列表供下方 U1/U2 场景使用最新 user:tree。
                bool refreshedAfterEdit = false;
                const auto refreshConn = QObject::connect(
                    &localTasks, &Tasks::listChanged, &localWin, [&](quint64, const QJsonArray& items) {
                        for (const QJsonValue& v : items) {
                            if (v.toObject().value(QStringLiteral("id")) == QStringLiteral("user:tree"))
                                refreshedAfterEdit = true;
                        }
                    });
                localTasks.refresh();
                waitUntil([&] { return refreshedAfterEdit; }, 3000);
                QObject::disconnect(refreshConn);

                // 5) U1 + V1 回归：任务在 starting 状态关闭标签，断言 tasks.stop 在 starting 时启用、
                // 关闭后不会因迟到的 running 重建标签、任务进入 stopped 且对应终端被回收（term_frame 为 0x0）。
                quint64 closingRunId = 0;
                quint64 closingTerminalId = 0;
                bool stopEnabledOnStarting = false;
                bool closedTabClicked = false;
                bool closedRunStopped = false;
                const auto u1Conn =
                    QObject::connect(&localTasks, &Tasks::stateChanged, &localWin, [&](const QJsonObject& stObj) {
                        if (stObj.value(QStringLiteral("taskId")).toString() != QStringLiteral("user:tree"))
                            return;
                        const quint64 rid = stObj.value(QStringLiteral("runId")).toString().toULongLong();
                        const QString stName = stObj.value(QStringLiteral("state")).toString();
                        if (stName == QStringLiteral("starting") && closingRunId == 0) {
                            closingRunId = rid;
                            stopEnabledOnStarting = stopAction->isEnabled();
                            if (tabsBar) {
                                for (QWidget* pill :
                                     tabsBar->findChildren<QWidget*>(QStringLiteral("TerminalTabPill"))) {
                                    auto* btn = pill->findChild<QPushButton*>(QStringLiteral("TerminalTabBtn"));
                                    auto* closeBtn = pill->findChild<QToolButton*>(QStringLiteral("TerminalTabClose"));
                                    if (btn && closeBtn && btn->text().startsWith(QStringLiteral("tree"))) {
                                        closedTabClicked = true;
                                        closeBtn->click();
                                        break;
                                    }
                                }
                            }
                        } else if (rid == closingRunId && stName == QStringLiteral("running")) {
                            closingTerminalId = stObj.value(QStringLiteral("terminalId")).toString().toULongLong();
                        } else if (rid == closingRunId && stName == QStringLiteral("stopped")) {
                            closedRunStopped = true;
                        }
                    });
                localTasks.run(QStringLiteral("user:tree"), {80, 24});
                const bool stoppedOk = waitUntil([&] { return closingRunId != 0 && closedRunStopped; }, 5000);
                QApplication::processEvents();
                QObject::disconnect(u1Conn);
                // V1 回归：确认 starting 关闭后迟到的 running 终端已被回收，不再驻留任务线程。
                const bool termRecycled = closingTerminalId != 0 &&
                                          waitUntil(
                                              [&] {
                                                  const auto frame = localBridge.core().term_frame(closingTerminalId);
                                                  return frame.rows == 0 && frame.cols == 0;
                                              },
                                              5000);
                const auto finalBtns = taskTabButtons();
                bool resurrected = false;
                for (QPushButton* b : finalBtns) {
                    if (b->text().startsWith(QStringLiteral("tree")))
                        resurrected = true;
                }
                if (!stopEnabledOnStarting || !closedTabClicked || !stoppedOk || !termRecycled || resurrected ||
                    finalBtns.size() != 1 || stopAction->isEnabled()) {
                    taskUiFailed << QStringLiteral(
                                        "closeDuringStarting(stopEn=%1,clk=%2,stop=%3,term=%4,res=%5,tabs=%6)")
                                        .arg(stopEnabledOnStarting)
                                        .arg(closedTabClicked)
                                        .arg(stoppedOk)
                                        .arg(termRecycled)
                                        .arg(resurrected)
                                        .arg(finalBtns.size());
                }

                // 6) U2 回归：识别过程中按 Shift+F5（tasks.stop）以及识别过程中切换编辑器标签，
                // 面板均应收到更新后的任务列表，不得停在“正在识别项目任务…”。
                localTasks.run(QStringLiteral("user:tree"), {80, 24});
                const bool treeRunning = waitUntil(
                    [&] {
                        return stopAction->isEnabled() &&
                               localWin.statusBar()->taskStatusText().contains(QStringLiteral("运行中：tree"));
                    },
                    5000);
                if (!treeRunning) {
                    taskUiFailed << QStringLiteral("u2TreeStart");
                } else {
                    int stopListCount = 0;
                    const auto u2StopConn = QObject::connect(&localTasks, &Tasks::listChanged, &localWin,
                                                             [&](quint64, const QJsonArray&) { ++stopListCount; });
                    localCommands.run(QStringLiteral("tasks.show"));
                    localCommands.run(QStringLiteral("tasks.stop"));
                    const bool stopAndListed = waitUntil(
                        [&] {
                            return stopListCount >= 1 && !stopAction->isEnabled() &&
                                   paletteHasTitle(QStringLiteral("运行：tree")) &&
                                   !paletteHasTitle(QStringLiteral("正在识别项目任务…"));
                        },
                        5000);
                    QObject::disconnect(u2StopConn);
                    pal->closePalette();
                    if (!stopAndListed)
                        taskUiFailed << QStringLiteral("u2StopDuringDiscover");
                }

                Document* docA = localDocs.open(restoredFile);
                Document* docB = localDocs.open(otherFile);
                if (docA && docB) {
                    localDocs.setCurrent(docA);
                    QApplication::processEvents();
                    int tabSwitchListCount = 0;
                    const auto u2TabConn = QObject::connect(&localTasks, &Tasks::listChanged, &localWin,
                                                            [&](quint64, const QJsonArray&) { ++tabSwitchListCount; });
                    localCommands.run(QStringLiteral("tasks.show"));
                    localDocs.setCurrent(docB);
                    const bool tabSwitchListed = waitUntil(
                        [&] {
                            return tabSwitchListCount >= 1 && pal->isOpen() &&
                                   paletteHasTitle(QStringLiteral("运行：tree")) &&
                                   !paletteHasTitle(QStringLiteral("正在识别项目任务…"));
                        },
                        5000);
                    QObject::disconnect(u2TabConn);
                    pal->closePalette();
                    if (!tabSwitchListed)
                        taskUiFailed << QStringLiteral("u2SwitchTabDuringDiscover");
                    localDocs.close(docB);
                    localDocs.close(docA);
                } else {
                    taskUiFailed << QStringLiteral("u2TabDocs");
                }
            }

            localWin.hide();
            QApplication::processEvents();
        }

        st->check(taskUiFailed.isEmpty(),
                  QStringLiteral("R1 任务界面：排序与预览、标签复用、识别中停止/切标签与启动中关闭不重现：%1")
                      .arg(taskUiFailed.isEmpty() ? QStringLiteral("全部通过") : taskUiFailed.join(',')));
    }
}

} // namespace

QJsonObject runLspSelfTest(const AppContext& context, FileEvents& events)
{
    State st;
    checkLsp(&st, context);
    checkLspInstall(&st, context);
    checkPhaseTwoCore(&st, context, events);
    checkTasks(&st, context);
    return {{"checks", st.results}, {"failures", st.failures}, {"ms", st.totalTimer.elapsed()}};
}

void runSelfTest(const AppContext& context, MainWindow& window)
{
    auto& bridge = context.bridge;
    auto& themes = context.themes;
    auto* st = new State; // 生命周期到程序退出
    qInfo() << "self-test 开始";

    // 依赖链接与默认字体：验证实际布局的中英文字形和代码等宽。
    try {
        jsonc_to_json("{");
        st->check(false, "Rust Result::Err 应抛出 rust::Error");
    } catch (const rust::Error&) {
        st->check(true, "Rust Result::Err 在 C++ 中抛出 rust::Error");
    }
    QStringList missing;
    for (const char* name : {"python", "cpp", "json", "yaml", "xml", "markdown", "props", "toml"}) {
        ILexer5* lexer = CreateLexer(name);
        if (lexer)
            lexer->Release();
        else
            missing << name;
    }
    EditorView fontView(themes.current());
    fontView.applySettings(context.settings);
    QByteArray editorFamily(fontView.sci(SCI_STYLEGETFONT, STYLE_DEFAULT) + 1, '\0');
    fontView.sci(SCI_STYLEGETFONT, STYLE_DEFAULT, sptr_t(editorFamily.data()));
    editorFamily.chop(1);
    if (QApplication::font().family() != "Microsoft YaHei UI" || editorFamily != "NSimSun")
        missing << "默认字体配置";
    for (const QFont& font : {QApplication::font(), QFont(QString::fromUtf8(editorFamily))}) {
        QTextLayout layout(QStringLiteral("ABC xyz 0123 中文项目，。"), font);
        layout.beginLayout();
        layout.createLine();
        layout.endLayout();
        for (const auto& run : layout.glyphRuns()) {
            if (run.glyphIndexes().contains(0))
                missing << font.family() + " 缺字";
        }
    }
    QFont mono(QString::fromUtf8(editorFamily));
    mono.setPixelSize(13);
    const QFontMetricsF metrics(mono);
    const qreal cell = metrics.horizontalAdvance("i");
    if (qAbs(cell - metrics.horizontalAdvance("W")) >= 0.1 ||
        qAbs(2 * cell - metrics.horizontalAdvance(QStringLiteral("中"))) >= 0.2)
        missing << "代码字体未保持中英文等宽";
    st->check(missing.isEmpty(), "Lexilla 词法器、默认中英文字形与代码等宽 " + missing.join(','));

    checkThemes(st, themes, context.session);
    SingleInstanceRun singleInstance;
    LspRun lsp; // 后台独立会话可与终端检查重叠，不必空等前四秒。
    checkTerminal(st, context, window);
    RecoveryRun recovery;
    checkTextFiles(st, context);
    checkPhaseOne(st, context, *window.fileEvents());
    auto* fileEvents = window.findChild<FileEvents*>();
    if (!fileEvents) {
        st->check(false, "外部修改：工作台尚未接入唯一 FileEvents，迁移整合未完成");
        QApplication::exit(st->failures);
        return;
    }
    checkFileLifecycle(st, context, window);
    checkProjectSearch(st, context);
    checkModifiedConfirmation(st, context, window);
    // Git夹具有自己的进程/设置/监听实例，和工作台检查独立，复用已有后台进程并行。
    switchWorkspace(context.workspace, context.documents, QDir::currentPath());
    recovery.check(st);
    singleInstance.check(st);
    checkWorkbench(st, context, window);
    checkExternalOpenEntry(st, context, window);
    lsp.check(st);

    // Rust → C++ 事件通道：后台线程推送 10 万个事件，须全部按序到达
    QObject::connect(&bridge, &CoreBridge::selfTestEvent, &bridge, [st](quint64 seq) {
        if (seq != st->expected) {
            st->check(false, QStringLiteral("事件乱序：期望 %1，收到 %2").arg(st->expected).arg(seq));
            QApplication::exit(st->failures);
            return;
        }
        if (++st->expected == kEventCount) {
            st->check(
                true,
                QStringLiteral("事件通道 %1 个事件按序到达，用时 %2 ms").arg(kEventCount).arg(st->timer.elapsed()));
            qInfo() << "self-test 结束，失败项" << st->failures << "总耗时 ms" << st->totalTimer.elapsed();
            QApplication::exit(st->failures);
        }
    });
    QTimer::singleShot(kTimeoutMs, qApp, [st] {
        st->check(false, QStringLiteral("事件通道超时：%1 ms 内只收到 %2 个").arg(kTimeoutMs).arg(st->expected));
        QApplication::exit(st->failures);
    });
    st->timer.start();
    bridge.core().self_test(kEventCount);
}

} // namespace kestrel
