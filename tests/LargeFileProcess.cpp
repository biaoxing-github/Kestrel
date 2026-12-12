// 独立真实文档回归，不访问共享剪贴板；工作区打开实际项目，写盘只用临时夹具。
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <stdexcept>
#include "core/Session.h"
#include "core/Settings.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "theme/ThemeManager.h"

using namespace kestrel;
namespace {
void require(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
// 提交完成以会话事件为准，不用固定延迟假定状态已落盘。
void drain(Session& session) {
    bool done = false;
    session.whenIdle([&](const QString& error) { require(error.isEmpty(), "session write"); done = true; });
    QElapsedTimer clock;
    clock.start();
    while (!done && clock.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    require(done, "session timeout");
}
void put(const QString& path, const QByteArray& data) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(data) == data.size(), "fixture write");
}
}
int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName("Kestrel-largefile-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
    QStandardPaths::setTestModeEnabled(true);
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const auto roaming = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const auto cleanup = qScopeGuard([&] { QDir(local).removeRecursively(); if (roaming != local) QDir(roaming).removeRecursively(); });
    if (app.arguments().size() != 3) return 2;
    QJsonArray checks;
    QString failure;
    try {
        QTemporaryDir files;
        require(files.isValid(), "temporary directory");
        Settings settings;
        Session session(files.path() + "/state.json");
        ThemeManager themes(session);
        themes.load();
        Workspace workspace(session, settings);
        Documents documents(themes, settings, workspace, session, files.path() + "/backup");
        const auto project = QDir::fromNativeSeparators(app.arguments().at(1));
        require(project == "D:/lightweight-editor", "real project required");
        workspace.switchTo(project, documents, nullptr, Workspace::SwitchSource::Folder);
        require(workspace.root() == project, "real workspace open");
        const auto path = files.path() + "/large.cpp";
        const auto small = QByteArray("int main() { return 42; }\n");
        const int longLineLength = 2 * 1024 * 1024;
        const auto large = QByteArray(longLineLength, 'x') + '\n' + (QByteArray(127, 'x') + '\n').repeated(11 * 8192);
        put(path, large);
        auto* doc = documents.open(path);
        require(doc && !doc->isReadOnly() && doc->languageName() == "纯文本", "editable plain large");
        auto* view = doc->view();
        require(view->sci(SCI_ISDISKDOCUMENT), "large document uses disk-backed storage");
        require(view->sci(SCI_GETLENGTH) == large.size() && (view->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE), "no styles large");
        require(view->sci(SCI_LINEFROMPOSITION, longLineLength) == 0 &&
                view->sci(SCI_POSITIONFROMLINE, 1) == longLineLength + 1, "sparse lookup inside long line");
        view->sci(SCI_SETTARGETRANGE, longLineLength + 120, longLineLength + 140);
        require(view->sci(SCI_SEARCHINTARGET, 2, sptr_t("x\n")) == longLineLength + 127, "disk-backed cross-line search");
        view->sci(SCI_INSERTTEXT, 0, sptr_t("z"));
        require(doc->isModified(), "editable large");
        view->sci(SCI_UNDO);
        require(!doc->isModified() && view->sci(SCI_GETLENGTH) == large.size(), "large undo save point");
        checks.append("可编辑大文件不分配样式，输入撤销恢复保存点");
        const auto insertAt = 262143;
        const auto emoji = QByteArray::fromHex("f09f9880");
        view->sci(SCI_SETSEL, insertAt, insertAt);
        view->sci(SCI_ADDTEXT, emoji.size(), sptr_t(emoji.constData()));
        auto streamed = large;
        streamed.insert(insertAt, emoji);
        require(documents.save(doc), "stream large save");
        QFile saved(path);
        require(saved.open(QIODevice::ReadOnly), "read streamed UTF-8 save");
        const auto savedBytes = saved.readAll();
        saved.close();
        require(savedBytes == streamed, "streamed UTF-8 save bytes");
        view->sci(SCI_UNDO);
        require(view->sci(SCI_GETLENGTH) == large.size() && doc->isModified(), "large streamed save undo");
        view->sci(SCI_REDO);
        require(view->sci(SCI_GETLENGTH) == streamed.size() && !doc->isModified(), "large streamed save redo point");
        checks.append("磁盘大文件分块保存保留非 BMP 字节、撤销和保存点");
        // 失败的另存不能改原件或保存点；有效的另存按片段序输出同一正文。
        view->sci(SCI_INSERTTEXT, 0, sptr_t("z"));
        require(!documents.saveAs(doc, files.path() + "/missing/failed.cpp"), "large save-as rejects missing directory");
        require(doc->path() == path && doc->isModified() && saved.open(QIODevice::ReadOnly), "failed save preserves target");
        require(saved.readAll() == streamed, "failed save leaves destination bytes unchanged");
        saved.close();
        view->sci(SCI_UNDO);
        const auto copyPath = files.path() + "/large-copy.cpp";
        require(documents.saveAs(doc, copyPath), "large save-as");
        QFile copy(copyPath);
        require(copy.open(QIODevice::ReadOnly) && copy.readAll() == streamed, "large save-as streams exact bytes");
        copy.close();
        require(documents.saveAs(doc, path), "restore original test target");
        checks.append("大文件另存保留字节，失败保留原件、路径及未保存状态");
        view->sci(SCI_SETTARGETRANGE, 0, streamed.size());
        view->sci(SCI_REPLACETARGET, small.size(), sptr_t(small.constData()));
        require(documents.save(doc), "save shrunken document");
        require(doc->languageName() == "cpp" && !(view->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE), "save restores styles");
        view->sci(SCI_COLOURISE, 0, -1);
        require(view->sci(SCI_GETSTYLEAT, 0) != 0, "restored lexer colours keyword");
        view->sci(SCI_UNDO);
        require(view->sci(SCI_GETLENGTH) == streamed.size() && doc->isModified(), "undo survived style allocation");
        view->sci(SCI_REDO);
        require(view->sci(SCI_GETLENGTH) == small.size() && !doc->isModified(), "redo restores savepoint");
        checks.append("大文件编辑缩小保存恢复实际着色，并保留撤销重做");
        put(path, large);
        documents.reload(doc);
        require(view == doc->view() && (view->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE), "reload large styles");
        put(path, small);
        documents.reload(doc);
        view->sci(SCI_COLOURISE, 0, -1);
        require(view == doc->view() && !(view->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE) && view->sci(SCI_GETSTYLEAT, 0) != 0, "reload small colours");
        checks.append("跨阈值重载复用窗口并恢复着色");
        documents.close(doc);
        doc = documents.open(path, Documents::Mode::ForceReadOnly);
        require(doc && doc->isReadOnly() && (doc->view()->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE), "forced readonly");
        doc->view()->sci(SCI_INSERTTEXT, 0, sptr_t("z"));
        require(doc->view()->sci(SCI_GETLENGTH) == small.size() && !documents.save(doc), "readonly rejects edits save");
        doc->view()->sci(SCI_SETTARGETRANGE, 0, small.size());
        require(doc->view()->sci(SCI_SEARCHINTARGET, 6, sptr_t("return")) == 13, "readonly search");
        checks.append("确认只读保留查找，拒绝写入和保存");
        const auto mixedPath = files.path() + "/mixed.txt";
        const auto boundary = (1 << 20) - 1;
        // CR 和 LF 分属两个映射窗口，并让独立 CR、LF 也进入同一个索引。
        const auto mixed = QByteArray(boundary, 'x') + "\r\nleft\rright\n" + (QByteArray(127, 'y') + '\n').repeated(81920);
        put(mixedPath, mixed);
        auto* mixedDoc = documents.open(mixedPath);
        require(mixedDoc != nullptr, "open mixed fixture");
        auto* mixedView = mixedDoc->view();
        require(mixedView->sci(SCI_POSITIONFROMLINE, 1) == boundary + 2 &&
                mixedView->sci(SCI_LINEFROMPOSITION, boundary + 1) == 0 &&
                mixedView->sci(SCI_LINEFROMPOSITION, boundary + 2) == 1 &&
                mixedView->sci(SCI_POSITIONFROMLINE, 2) == boundary + 7 &&
                mixedView->sci(SCI_POSITIONFROMLINE, 3) == boundary + 13, "mixed sparse boundaries");
        mixedView->sci(SCI_INSERTTEXT, boundary + 4, sptr_t("A\nB"));
        mixedView->sci(SCI_SETSEARCHFLAGS, SCFIND_REGEXP | SCFIND_CXX11REGEX);
        mixedView->sci(SCI_SETTARGETRANGE, boundary + 13, boundary + 2);
        require(mixedView->sci(SCI_SEARCHINTARGET, 3, sptr_t("leA")) == boundary + 2, "backward regex crosses added piece");
        mixedView->sci(SCI_UNDO);
        require(mixedView->sci(SCI_POSITIONFROMLINE, 3) == boundary + 13, "undo restores mixed sparse lines");
        checks.append("窗口边界 CRLF、混合换行、跨片段反向正则和撤销");
        documents.close(mixedDoc);
        // 用同样的 104 MiB 夹具对比磁盘文档优化前后。
        if (qEnvironmentVariableIsSet("KESTREL_DISK_BENCH")) {
            const auto bigPath = files.path() + "/bench.txt";
            constexpr int rows = 106496;
            auto row = QByteArray(1023, 'x') + '\n';
            row[0] = 'N';
            auto data = row.repeated(rows);
            for (int line = 0; line < rows; line += 64) data.replace(line * 1024, 6, "Needle");
            put(bigPath, data);
            data = {};
            QElapsedTimer timer;
            timer.start();
            auto* big = documents.open(bigPath, Documents::Mode::ForceReadOnly);
            require(big && big->view()->sci(SCI_ISDISKDOCUMENT), "benchmark disk document");
            auto* sci = big->view();
            const auto opened = timer.restart();
            const auto size = sci->sci(SCI_GETLENGTH);
            int found = 0;
            sci->sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE);
            for (sptr_t at = 0; at < size;) {
                sci->sci(SCI_SETTARGETRANGE, at, size);
                const auto match = sci->sci(SCI_SEARCHINTARGET, 6, sptr_t("Needle"));
                if (match < 0) break;
                require(match == sptr_t(found) * 65536, "match position");
                ++found;
                at = match + 6;
            }
            require(found == rows / 64, "match count");
            const auto search = timer.restart();
            for (int i = 0; i < 1024; ++i) {
                const int line = (i * 7919) % rows;
                require(sci->sci(SCI_LINEFROMPOSITION, line * 1024 + 511) == line, "position to line");
            }
            const auto lookup = timer.restart();
            for (int i = 0; i < 128; ++i) {
                const int line = (i * 7919) % rows;
                sci->sci(SCI_GOTOLINE, line);
                require(sci->sci(SCI_GETCURRENTPOS) == line * 1024, "jump position");
            }
            const auto jump = timer.restart();
            for (int i = 0; i < 128; ++i) sci->sci(SCI_SETFIRSTVISIBLELINE, i * 727);
            const auto scroll = timer.restart();
            // 只为测量共享索引的撤销路径，在夹具控件中解开只读。
            sci->sci(SCI_SETREADONLY, false);
            sci->sci(SCI_SELECTALL);
            sci->sci(SCI_CLEAR);
            require(sci->sci(SCI_GETLENGTH) == 0, "select all and delete");
            sci->sci(SCI_UNDO);
            const auto undo = timer.restart();
            require(sci->sci(SCI_GETLENGTH) == size, "full undo size");
            for (int i = 0; i < 1024; ++i) {
                const int line = (i * 7919) % rows;
                require(sci->sci(SCI_POSITIONFROMLINE, line) == line * 1024, "full undo line position");
            }
            checks.append(QJsonObject{{"size", int(size)}, {"matches", found},
                {"openMs", opened}, {"searchMs", search}, {"lookupMs", lookup},
                {"jumpMs", jump}, {"scrollDispatchMs", scroll}, {"deleteUndoMs", undo},
                {"postUndoLookupMs", timer.elapsed()}});
            documents.close(big);
        }
        drain(session);
    } catch (const std::exception& e) { failure = QString::fromUtf8(e.what()); }
    QFile result(app.arguments().at(2));
    const auto bytes = QJsonDocument(QJsonObject{{"project", app.arguments().at(1)}, {"checks", checks}, {"failure", failure}}).toJson();
    require(result.open(QIODevice::WriteOnly) && result.write(bytes) == bytes.size(), "result write");
    return failure.isEmpty() ? 0 : 1;
}
