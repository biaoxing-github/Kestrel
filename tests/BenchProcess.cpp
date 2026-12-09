#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFont>
#include <QJsonArray>
#include <QKeyEvent>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QWindow>
#include <functional>
#include <stdexcept>
#include <qt_windows.h>
#include <processsnapshot.h>

#include "../tools/bench/FirstFrame.h"
#include "core/AppContext.h"
#include "core/Commands.h"
#include "core/CoreBridge.h"
#include "core/EditorCommands.h"
#include "core/Git.h"
#include "core/Lsp.h"
#include "core/Tasks.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/Workspace.h"
#include "core/SingleInstance.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "panels/TerminalView.h"
#include "shell/MainWindow.h"
#include "theme/ThemeApplier.h"
#include "theme/ThemeManager.h"

using namespace kestrel;
namespace {
// 观察真实 QWidget 的 Paint 返回，不在 EditorView/TerminalView 中添加分支或改写绘制路径。
class MeasuredApplication : public QApplication {
public:
    using QApplication::QApplication;
    QObject* paintTarget = nullptr;
    QJsonArray paintMs;
    QElapsedTimer actionTime;
    double lastActionMs = 0;
    bool notify(QObject* object, QEvent* event) override
    {
        if (object != paintTarget || event->type() != QEvent::Paint)
            return QApplication::notify(object, event);
        QElapsedTimer elapsed;
        elapsed.start();
        const bool handled = QApplication::notify(object, event);
        paintMs.append(elapsed.nsecsElapsed() / 1e6);
        lastActionMs = actionTime.isValid() ? actionTime.nsecsElapsed() / 1e6 : 0;
        return handled;
    }
};
bool waitUntil(const std::function<bool()>& done, int timeout = 15000)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!done()) {
        if (elapsed.elapsed() >= timeout)
            return false;
        QEventLoop loop;
        QTimer::singleShot(1, Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}
void require(bool ok, const char* reason)
{
    if (!ok)
        throw std::runtime_error(reason);
}
void memoryPhase(const QString& output, const QString& name)
{
    require(bench::writeJson(output + "/" + name + ".ready.json",
                            {{"pid", QCoreApplication::applicationPid()}, {"phase", name}}), "memory ready write");
    require(waitUntil([&] { return QFile::exists(output + "/" + name + ".continue"); }), "memory sampler timeout");
}
QString sourceFile(const QString& directory, int bytes)
{
    QByteArray text;
    const QByteArray line = QStringLiteral("var _ = 42 // 中文 benchmark source\r\n").toUtf8();
    text = "package main\r\n";
    text.reserve(bytes + line.size());
    while (text.size() + line.size() <= bytes)
        text += line;
    text += QByteArray(bytes - text.size(), ' ');
    const auto path = directory + "/source-" + QString::number(bytes) + ".go";
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(text) == bytes, "source fixture write");
    return path;
}
// 没有取消完成事件，直接观察 Rust 顶层 search 线程句柄；该线程退出前会 join 遍历子线程。
QList<HANDLE> liveSearchThreads()
{
    HPSS snapshot = nullptr;
    require(PssCaptureSnapshot(GetCurrentProcess(), PSS_CAPTURE_THREADS, 0, &snapshot) == ERROR_SUCCESS,
            "process thread snapshot");
    const auto close = qScopeGuard([&] { PssFreeSnapshot(GetCurrentProcess(), snapshot); });
    HPSSWALK marker = nullptr;
    require(PssWalkMarkerCreate(nullptr, &marker) == ERROR_SUCCESS, "snapshot walk marker");
    const auto closeMarker = qScopeGuard([&] { PssWalkMarkerFree(marker); });
    QList<HANDLE> result;
    PSS_THREAD_ENTRY entry{};
    while (PssWalkSnapshot(snapshot, PSS_WALK_THREADS, marker, &entry, sizeof(entry)) == ERROR_SUCCESS) {
        const auto thread = OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.ThreadId);
        if (!thread)
            continue;
        PWSTR description = nullptr;
        const bool named = SUCCEEDED(GetThreadDescription(thread, &description));
        const bool search = named && QString::fromWCharArray(description) == "search";
        if (description)
            LocalFree(description);
        if (search && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT)
            result.append(thread);
        else
            CloseHandle(thread);
    }
    return result;
}
QString terminalText(const TermFrame& frame)
{
    QString text;
    for (const auto& cell : frame.cells) {
        const auto ch = char32_t(cell.ch);
        text += QString::fromUcs4(&ch, 1);
    }
    return text;
}
QJsonObject run(MeasuredApplication& app, const QString& project, const QString& output)
{
    QTemporaryDir fixtures;
    require(fixtures.isValid(), "temporary fixtures");
    Settings settings;
    CoreBridge bridge(output + "/logs", settings);
    Session session(fixtures.path() + "/state.json");
    ThemeManager themes(session);
    themes.load();
    theme::applyToApplication(themes.current());
    Workspace workspace(session, settings);
    Documents documents(themes, settings, workspace, session, fixtures.path() + "/backup");
    Commands commands(nullptr);
    Git git(bridge, workspace, documents);
    Lsp lsp(bridge, workspace, documents, settings);
    Tasks tasks(bridge, workspace, documents, settings, session);
    SingleInstance windows(SingleInstance::serverName(), fixtures.path() + "/locks");
    const AppContext context{bridge, themes, session, settings, workspace, documents, commands, git, lsp, tasks, windows};
    MainWindow window(context);
    registerEditorCommands(context, &window);
    window.resize(1280, 800);
    window.show();
    bool gitReady = false;
    QObject::connect(&bridge, &CoreBridge::gitStatus, &window, [&](quint64, const QJsonObject& value) {
        if (!value.value("countsPending").toBool()) gitReady = true;
    });
    QObject::connect(&bridge, &CoreBridge::coreError, &window, [](const QString& source, const QString& error) {
        qWarning().noquote() << source << error;
    });
    workspace.switchTo(project, documents, nullptr, Workspace::SwitchSource::Folder);
    require(workspace.root() == project, "real project open");
    require(waitUntil([&] { return gitReady && window.windowHandle()->isExposed(); }), "project ready");
    memoryPhase(output, "project-idle");
    QJsonArray editorResults;
    for (const int bytes : {100000, 1000000, 10000000}) {
        auto* doc = documents.open(sourceFile(fixtures.path(), bytes));
        require(doc && doc->isLoaded() && !doc->isReadOnly(), "source loaded for editing");
        auto* view = doc->view();
        require(waitUntil([&] { return view->isVisible(); }), "editor visible");
        view->setFocus();
        QApplication::processEvents();
        if (bytes == 100000)
            memoryPhase(output, "single-file");
        QJsonObject row{{"bytes", bytes}, {"language", doc->languageName()},
                        {"viewportWidth", view->viewport()->width()}, {"viewportHeight", view->viewport()->height()}};
        for (const bool typing : {false, true}) {
            if (typing) {
                view->sci(SCI_GOTOLINE, 100);
                view->sci(SCI_SETXOFFSET, 0);
                QApplication::processEvents();
            }
            app.paintTarget = view->viewport();
            app.paintMs = {};
            QJsonArray latency;
            const auto firstVisible = view->sci(SCI_GETFIRSTVISIBLELINE);
            for (int i = 0; i < 205; ++i) {
                const auto before = app.paintMs.size();
                app.actionTime.start();
                if (typing) {
                    const bool insert = i % 2 == 0;
                    QKeyEvent key(QEvent::KeyPress, insert ? Qt::Key_X : Qt::Key_Backspace, Qt::NoModifier,
                                  insert ? QString("x") : QString());
                    QApplication::sendEvent(view, &key);
                } else {
                    view->sci(SCI_LINESCROLL, 0, 3);
                }
                if (!waitUntil([&] { return app.paintMs.size() > before; })) {
                    // 留下失败输入和窗口状态，避免测量失败时丢失已完成的样本。
                    bench::writeJson(output + "/editor-timeout.json",
                        {{"bytes", bytes}, {"typing", typing}, {"iteration", i},
                         {"visible", view->isVisible()}, {"active", window.isActiveWindow()},
                         {"readOnly", bool(view->sci(SCI_GETREADONLY))},
                         {"position", qint64(view->sci(SCI_GETCURRENTPOS))},
                         {"length", qint64(view->sci(SCI_GETLENGTH))},
                         {"focus", QApplication::focusWidget() ? QApplication::focusWidget()->metaObject()->className() : "none"},
                         {"editor", editorResults}, {"partialRow", row}});
                    throw std::runtime_error("editor paint timeout");
                }
                if (i >= 5)
                    latency.append(app.lastActionMs);
                else
                    app.paintMs = {};
            }
            row.insert(typing ? "typingLatencyMs" : "scrollLatencyMs", latency);
            row.insert(typing ? "typingPaintMs" : "scrollPaintMs", app.paintMs);
            if (!typing) {
                const auto lastVisible = view->sci(SCI_GETFIRSTVISIBLELINE);
                require(lastVisible - firstVisible == 205 * 3, "scroll moved exact line count");
                row.insert("scrollFirstLine", qint64(firstVisible));
                row.insert("scrollLastLine", qint64(lastVisible));
            }
        }
        app.paintTarget = nullptr;
        require(doc->isModified() && view->sci(SCI_GETLINECOUNT) > 1000 && view->sci(SCI_GETLENGTH) == bytes + 1,
                "source lines and measured edits");
        editorResults.append(row);
        documents.reload(doc);
        documents.close(doc);
    }
    QJsonArray cancelResults;
    const auto noMatch = "KESTREL_" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    for (int i = 0; i < 20; ++i) {
        bool originalDone = false;
        QJsonObject originalStats;
        const auto originalGen = bridge.startSearch(project, noMatch, {});
        const auto originalConnection = QObject::connect(
            &bridge, &CoreBridge::searchDone, &window, [&](quint64 gen, const QJsonObject& stats) {
                if (gen == originalGen) {
                    originalDone = true;
                    originalStats = stats;
                }
            });
        QList<HANDLE> threads;
        require(waitUntil([&] { threads = liveSearchThreads(); return !threads.isEmpty() || originalDone; }),
                "observe live search");
        QObject::disconnect(originalConnection);
        QJsonObject row{{"round", i + 1}, {"liveThreads", threads.size()},
                        {"originalDone", originalDone}, {"originalStats", originalStats}};
        bool alive = !threads.isEmpty();
        for (const auto thread : threads)
            alive &= WaitForSingleObject(thread, 0) == WAIT_TIMEOUT;
        QElapsedTimer elapsed;
        elapsed.start();
        const auto cancelGen = bridge.startSearch(project, "", {});
        const double dispatch = elapsed.nsecsElapsed() / 1e6;
        bool done = false;
        const auto connection = QObject::connect(&bridge, &CoreBridge::searchDone, &window,
            [&](quint64 gen, const QJsonObject&) { if (gen == cancelGen) done = true; });
        if (alive) {
            require(waitUntil([&] {
                for (const auto thread : threads)
                    if (WaitForSingleObject(thread, 0) != WAIT_OBJECT_0)
                        return false;
                return true;
            }), "original search exit timeout");
            row.insert("exitMs", elapsed.nsecsElapsed() / 1e6);
        } else {
            row.insert("exitMs", QJsonValue::Null);
        }
        row.insert("dispatchMs", dispatch);
        for (const auto thread : threads)
            CloseHandle(thread);
        require(waitUntil([&] { return done; }), "empty search completion");
        QObject::disconnect(connection);
        cancelResults.append(row);
    }
    // -EncodedCommand 避免 shell 路径引用干扰；标记在子进程内拼接，不能被命令回显冒充。
    const QString shell = QStringLiteral(
        "Set-PSReadLineOption -HistorySaveStyle SaveNothing; "
        "[Console]::WriteLine(('KESTREL_'+'BENCH_READY')); $null=[Console]::ReadLine(); "
        "$line=('x'*80)+[char]13+[char]10; $payload=$line*100000; [Console]::Write($payload); "
        "[Console]::WriteLine(('KESTREL_'+'BENCH_DONE')); $null=[Console]::ReadLine()");
    const auto encoded = QByteArray(reinterpret_cast<const char*>(shell.utf16()), shell.size() * 2).toBase64();
    window.toggleTerminal("-NoLogo -NoProfile -EncodedCommand " + QString::fromLatin1(encoded));
    auto* terminal = window.findChild<TerminalView*>();
    require(terminal && terminal->terminalId(), "real terminal opened");
    const auto terminalId = terminal->terminalId();
    require(waitUntil([&] { return terminalText(bridge.core().term_frame(terminalId)).contains("KESTREL_BENCH_READY"); }),
            "shell ready marker");
    app.paintTarget = terminal;
    app.paintMs = {};
    QElapsedTimer outputTime;
    outputTime.start();
    double completeMs = -1;
    QTimer observe;
    observe.setTimerType(Qt::PreciseTimer);
    observe.setInterval(1);
    QObject::connect(&observe, &QTimer::timeout, &window, [&] {
        if (completeMs < 0 && terminalText(bridge.core().term_frame(terminalId)).contains("KESTREL_BENCH_DONE")) {
            completeMs = outputTime.nsecsElapsed() / 1e6;
            app.paintTarget = nullptr;
        }
    });
    observe.start();
    const QByteArray go("go\r");
    bridge.core().term_input(terminalId, {reinterpret_cast<const uint8_t*>(go.constData()), size_t(go.size())});
    memoryPhase(output, "terminal-output");
    require(waitUntil([&] { return completeMs >= 0; }), "terminal output completion");
    observe.stop();
    const auto terminalPaint = app.paintMs;
    app.paintTarget = nullptr;
    require(!terminalPaint.isEmpty(), "terminal frames collected");
    require(window.grab().save(output + "/terminal.png"), "terminal capture");
    bridge.core().term_close(terminalId);
    // 截图放到全部内存/帧采样之后，避免临时 QPixmap 分配改变驻留基线。
    window.closeDrawer();
    auto* captureDoc = documents.open(fixtures.path() + "/source-10000000.go");
    require(captureDoc && captureDoc->isLoaded(), "capture document");
    captureDoc->view()->sci(SCI_GOTOLINE, 100);
    QApplication::processEvents();
    require(window.grab().save(output + "/editor-10000000.png"), "editor capture");
    return {{"project", workspace.root()}, {"cwd", QDir::currentPath()}, {"editor", editorResults},
            {"searchCancel", cancelResults}, {"terminal", QJsonObject{{"payloadBytes", 8200000},
                {"lines", 100000}, {"completeMs", completeMs}, {"paintMs", terminalPaint},
                {"columns", terminal->gridSize().width()}, {"rows", terminal->gridSize().height()}}}};
}
} // namespace
int main(int argc, char** argv)
{
    MeasuredApplication app(argc, argv);
    app.setApplicationName("Kestrel-bench-probe-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    QStandardPaths::setTestModeEnabled(true);
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const auto roaming = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const auto cleanup = qScopeGuard([&] {
        QDir(local).removeRecursively();
        if (roaming != local)
            QDir(roaming).removeRecursively();
    });
    QFont font("Microsoft YaHei UI");
    font.setPixelSize(13);
    app.setFont(font);
    if (app.arguments().size() != 3)
        return 1;
    const auto project = QDir::fromNativeSeparators(app.arguments().at(1));
    const auto output = QDir::fromNativeSeparators(app.arguments().at(2));
    QJsonObject result;
    try {
        result = run(app, project, output);
    } catch (const std::exception& error) {
        result = {{"error", QString::fromUtf8(error.what())}};
    }
    const bool written = bench::writeJson(output + "/scenarios.json", result);
    return written && !result.contains("error") ? 0 : 1;
}
