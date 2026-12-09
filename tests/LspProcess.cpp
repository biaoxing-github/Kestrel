#include <QApplication>
#include <QDir>
#include <QFont>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUuid>
#include <cstdio>

#include "SelfTest.h"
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
#include "editor/Documents.h"
#include "shell/MainWindow.h"
#include "theme/ThemeApplier.h"
#include "theme/ThemeManager.h"

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
        const auto bytes = message.toUtf8();
        std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stderr);
        std::fputc('\n', stderr);
        std::fflush(stderr);
    });
    app.setApplicationName("Kestrel-lsp-check-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    QStandardPaths::setTestModeEnabled(true);
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const auto roaming = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const auto cleanup = qScopeGuard([&] {
        QDir(local).removeRecursively();
        if (roaming != local) QDir(roaming).removeRecursively();
    });
    if (app.arguments().size() != 2 || !QDir::setCurrent(app.arguments().at(1))) return 1;
    QFont font("Microsoft YaHei UI");
    font.setPixelSize(13);
    app.setFont(font);
    QTemporaryDir directory;
    if (!directory.isValid()) return 1;
    kestrel::Settings settings;
    kestrel::CoreBridge bridge(directory.path() + "/logs", settings);
    kestrel::Session session(directory.path() + "/state.json");
    kestrel::ThemeManager themes(session);
    themes.load();
    kestrel::theme::applyToApplication(themes.current());
    kestrel::Workspace workspace(session, settings);
    kestrel::Documents documents(themes, settings, workspace, session, directory.path() + "/backup");
    kestrel::Commands commands(nullptr);
    kestrel::Git git(bridge, workspace, documents);
    kestrel::Lsp lsp(bridge, workspace, documents, settings);
    kestrel::Tasks tasks(bridge, workspace, documents, settings, session);
    kestrel::SingleInstance windows(kestrel::SingleInstance::serverName(), directory.path() + "/locks");
    const kestrel::AppContext context{bridge, themes, session, settings, workspace, documents, commands, git, lsp, tasks, windows};
    // 保留真实文档/诊断接线；功能场景只消费门面结果，浮层与跳转由父进程的界面场景检查。
    kestrel::MainWindow window(context);
    kestrel::registerEditorCommands(context, &window);
    // 三个并行请求不能让界面的定义跳转/浮层布局产生dwellEnd，取消功能场景新发的hover。
    QObject::disconnect(&lsp, &kestrel::Lsp::completionReady, &window, nullptr);
    QObject::disconnect(&lsp, &kestrel::Lsp::hoverReady, &window, nullptr);
    QObject::disconnect(&lsp, &kestrel::Lsp::definitionReady, &window, nullptr);
    window.resize(1280, 800);
    window.show();
    workspace.switchTo(QDir::currentPath(), documents, nullptr, kestrel::Workspace::SwitchSource::Folder);
    if (workspace.root() != QDir::currentPath()) return 1;
    const auto report = kestrel::runLspSelfTest(context, *window.fileEvents());
    const auto json = QJsonDocument(report).toJson(QJsonDocument::Compact);
    std::fwrite(json.constData(), 1, size_t(json.size()), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    return report.value("failures").toInt();
}
