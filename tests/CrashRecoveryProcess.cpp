#include <QApplication>
#include <QDir>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextCodec>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <cstdio>
#include <functional>

#include "core/BackupStore.h"
#include "core/Session.h"
#include "core/Settings.h"
#include "core/SingleInstance.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "theme/ThemeManager.h"

using namespace kestrel;
namespace {

bool waitUntil(const std::function<bool()>& ready, int timeout = 15000)
{
    QElapsedTimer clock;
    clock.start();
    while (!ready()) {
        if (clock.elapsed() >= timeout)
            return false;
        QEventLoop loop;
        QTimer::singleShot(1, Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}

void output(const QJsonObject& result)
{
    const auto bytes = QJsonDocument(result).toJson(QJsonDocument::Compact) + '\n';
    fwrite(bytes.constData(), 1, size_t(bytes.size()), stdout);
    fflush(stdout);
}

bool put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
QByteArray get(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
void replace(Document* doc, const QByteArray& bytes)
{
    doc->view()->sci(SCI_CLEARALL);
    doc->view()->sci(SCI_ADDTEXT, uptr_t(bytes.size()), sptr_t(bytes.constData()));
}

QByteArray sizedText(qsizetype length)
{
    // 字节边界夹具使用短行，避免把超长单行排版混进备份验收耗时。
    QByteArray bytes(length, 'a');
    for (qsizetype i = 127; i < length; i += 128)
        bytes[i] = '\n';
    return bytes;
}

// 所有可写材料都来自父进程的临时目录；工作区始终打开真实项目。
struct Environment {
    Settings settings;
    Session session;
    ThemeManager themes;
    Workspace workspace;
    Documents documents;
    BackupStore* store;
    int externalChanges = 0;

    Environment(const QString& directory, const QString& project, const QString& state = "state.json",
                const QString& backupDirectory = {})
        : session(directory + '/' + state)
        , themes(session)
        , workspace(session, settings)
        , documents(themes, settings, workspace, session,
                    backupDirectory.isEmpty() ? directory + "/backup" : backupDirectory)
    {
        themes.load();
        store = documents.findChild<BackupStore*>();
        Q_ASSERT(store);
        QObject::connect(&documents, &Documents::opened, &documents, [this](Document* doc, int) {
            QObject::connect(doc, &Document::externalChange, &documents, [this] { ++externalChanges; });
        });
        workspace.switchTo(project, documents, nullptr, Workspace::SwitchSource::Folder);
        if (workspace.root() != project)
            qFatal("恢复夹具无法打开指定项目");
    }
};

bool chooseConfirmation(Documents& documents, const QString& title)
{
    QTimer::singleShot(0, qApp, [title] {
        auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        Q_ASSERT(dialog);
        for (auto* button : dialog->buttons())
            if (button->text() == title) {
                button->click();
                return;
            }
        Q_ASSERT(false);
    });
    return documents.confirmModified(nullptr);
}

QJsonObject checks(const QString& directory, const QString& project)
{
    QElapsedTimer phases;
    phases.start();
    struct Row {
        QString name, encoding, eol;
        QByteArray original, text;
        bool bom = false, readOnly = false, eligible = true;
    };
    const QByteArray text = QStringLiteral("head\r\n中文😀\nend\r").toUtf8();
    QList<Row> rows{{"lf", "UTF-8", "LF", "base\n", text},
                    {"crlf", "UTF-8", "CRLF", "base\r\n", text},
                    {"cr", "UTF-8", "CR", "base\r", text},
                    {"mixed", "UTF-8", "CRLF", "a\r\nb\nc\r", text},
                    {"empty", "UTF-8", "LF", "base", {}},
                    {"bom", "UTF-8", "LF", QByteArray::fromHex("efbbbf626173650a"), text, true},
                    {"utf16", "UTF-16LE", "CRLF", QByteArray::fromHex("fffe62006100730065000d000a00"), text, true},
                    {"gbk", "GBK", "LF", QByteArray::fromHex("d6d0cec4b2e2cad4") + '\n', text},
                    {"limit", "UTF-8", "LF", "base", sizedText(10 * 1024 * 1024)},
                    {"large", "UTF-8", "LF", "base", sizedText(10 * 1024 * 1024 + 1), false, false, false},
                    {"readonly", "UTF-8", "LF", "base", text, false, true, false}};
    QStringList errors;
    auto require = [&](bool ok, const QString& name) {
        if (!ok)
            errors << name;
    };
    int expectedCount = 0;
    {
        Environment env(directory, project);
        int writes = 0;
        QObject::connect(env.store, &BackupStore::written, &env.documents, [&](const QString&, qint32) { ++writes; });
        for (const auto& row : rows) {
            const auto path = directory + '/' + row.name + ".txt";
            require(put(path, row.original), row.name + "/create");
            auto* doc = env.documents.open(path);
            require(doc && doc->encoding() == row.encoding, row.name + "/encoding");
            if (!doc)
                continue;
            replace(doc, row.text);
            doc->view()->sci(SCI_GOTOPOS, std::min<qsizetype>(2, row.text.size()));
            if (row.readOnly)
                doc->view()->sci(SCI_SETREADONLY, 1);
            expectedCount += row.eligible;
        }
        require(waitUntil([&] { return writes == expectedCount; }), "table/commit");
        env.store->finish();
        const auto saved = env.store->scan(project);
        require(saved.size() == expectedCount, "table/eligibility");
        for (const auto& row : rows) {
            const auto found = std::find_if(saved.begin(), saved.end(), [&](const BackupMeta& m) {
                return m.path == directory + '/' + row.name + ".txt";
            });
            if (!row.eligible) {
                require(found == saved.end(), row.name + "/skipped");
                continue;
            }
            if (found == saved.end()) {
                require(false, row.name + "/missing");
                continue;
            }
            // 直接解析磁盘首行和正文，期望来自上方手工字节，不用存储器生成期望。
            const auto files = QDir(directory + "/backup").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            const auto raw = get(directory + "/backup/" + files.first() + '/' + found->backupId + ".bak");
            const auto newline = raw.indexOf('\n');
            const auto header = QJsonDocument::fromJson(raw.left(newline)).object();
            require(raw.mid(newline + 1) == row.text && header["encoding"] == row.encoding &&
                        header["bom"] == row.bom && header["eol"] == row.eol &&
                        header["textBytes"].toInteger() == row.text.size() &&
                        header["disk"].toObject()["size"].toInteger() == row.original.size(),
                    row.name + "/raw");
        }
    }
    {
        // 刻意不用旧state，证明备份可补回尚未来得及写入会话的标签。
        Environment env(directory, project, "empty-session.json");
        require(env.documents.all().size() == expectedCount, "table/orphans");
        for (const auto& row : rows) {
            if (!row.eligible)
                continue;
            Document* doc = nullptr;
            for (auto* d : env.documents.all())
                if (d->path() == directory + '/' + row.name + ".txt")
                    doc = d;
            require(doc && doc->isModified(), row.name + "/lazy-dirty");
            if (!doc)
                continue;
            env.documents.setCurrent(doc);
            require(doc->isLoaded() && doc->snapshotUtf8() == row.text && doc->isModified() &&
                        doc->encoding() == row.encoding && doc->bom() == row.bom && doc->eol() == row.eol &&
                        doc->view()->sci(SCI_GETCURRENTPOS) == std::min<qsizetype>(2, row.text.size()) &&
                        !doc->view()->sci(SCI_CANUNDO),
                    row.name + "/restored");
        }
        require(!chooseConfirmation(env.documents, "取消"), "table/cancel");
        require(env.store->scan(project).size() == expectedCount, "table/cancel-retains");
        require(chooseConfirmation(env.documents, "不保存"), "table/discard");
        env.store->finish();
        require(env.store->scan(project).isEmpty(), "table/discard-clean");
    }
    const bool table = errors.isEmpty();
    const auto tableMs = phases.restart();
    const auto tableErrors = errors;
    errors.clear();
    {
        const auto location = directory + "/workspace-header";
        QDir().mkpath(location);
        BackupStore store(location + "/backup");
        const auto path = location + "/header.txt";
        put(path, "base");
        const BackupMeta meta{1, "header", project, path, "UTF-8", "LF", false,
                              {true, {}, 4}, 0, 0, 1, 4};
        store.write({meta, "mine"});
        store.finish();
        const auto folders = QDir(location + "/backup").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        const auto backup = location + "/backup/" + folders.first() + "/header.bak";
        const auto bytes = get(backup);
        const auto newline = bytes.indexOf('\n');
        auto header = QJsonDocument::fromJson(bytes.left(newline)).object();
        header["workspace"] = QDir::toNativeSeparators(project.toUpper() + "/.");
        put(backup, QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n' + "mine");
        const bool equivalentAccepted = store.scan(project).size() == 1 && store.read(project, "header").has_value();
        header["workspace"] = project + "/not-this-workspace";
        const auto mismatched = QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n' + "mine";
        put(backup, mismatched);
        Environment env(location, project);
        bool restoredMismatch = false;
        for (auto* doc : env.documents.all())
            restoredMismatch |= doc->path() == path;
        require(equivalentAccepted && store.scan(project).isEmpty() && !store.read(project, "header") &&
                    !restoredMismatch && get(backup) == mismatched,
                "life/workspace-header-mismatch-preserved-not-restored");
    }
    {
        Environment env(directory, project, "lifecycle.json");
        QList<Document*> docs;
        int writes = 0;
        QObject::connect(env.store, &BackupStore::written, &env.documents, [&](const QString&, qint32) { ++writes; });
        for (int i = 0; i < 5; ++i) {
            const auto path = directory + QString("/life-%1.txt").arg(i);
            put(path, "base");
            auto* doc = env.documents.open(path);
            replace(doc, "edited");
            docs << doc;
        }
        require(waitUntil([&] { return writes == 5; }), "life/commit");
        require(!env.documents.saveAs(docs[0], directory), "life/save-fails");
        require(env.store->scan(project).size() == 5, "life/save-failure-retains");
        env.documents.save(docs[0]);
        env.documents.reload(docs[1]);
        env.documents.close(docs[2]);
        docs[3]->view()->sci(SCI_UNDO);
        docs[3]->view()->sci(SCI_UNDO);
        env.store->finish();
        require(!docs[3]->isModified() && env.store->scan(project).size() == 1, "life/undo-clean");
        env.documents.close(docs[3]);
        env.documents.keepMine(docs[4]);
        env.store->finish();
        require(env.store->scan(project).size() == 1 && docs[4]->isModified(), "life/clean-events-keepMine");
        auto last = env.store->read(project, env.store->scan(project).first().backupId);
        const auto backupDir = QDir(directory + "/backup").entryList(QDir::Dirs | QDir::NoDotAndDotDot).first();
        const auto backupFile = directory + "/backup/" + backupDir + '/' + last->meta.backupId + ".bak";
        const auto previous = get(backupFile);
        bool failed = false;
        const auto failure = QObject::connect(
            env.store, &BackupStore::failed, &env.documents,
            [&](const QString&, const QString& operation, const QString&) { failed |= operation == "写入"; });
        const auto permissions = QFile::permissions(backupFile);
        require(QFile::setPermissions(backupFile, permissions & ~(QFileDevice::WriteOwner | QFileDevice::WriteUser |
                                                                  QFileDevice::WriteGroup | QFileDevice::WriteOther)),
                "life/lock-backup");
        auto next = *last;
        next.utf8 = "next";
        next.meta.textBytes = 4;
        env.store->write(next);
        require(waitUntil([&] { return failed; }) && get(backupFile) == previous, "life/write-failure-preserves");
        env.store->finish();
        QFile::setPermissions(backupFile, permissions);
        QObject::disconnect(failure);
        QFile::remove(docs[4]->path());
        env.documents.reload(docs[4]);
        require(docs[4]->isModified() && env.store->scan(project).size() == 1, "life/reload-failure-retains");
        env.documents.close(docs[4]);
        env.store->finish();
        require(env.store->scan(project).isEmpty(), "life/close-order");
        env.store->write(*last);
        env.store->discard(project, last->meta.backupId);
        env.store->write(next);
        env.store->finish();
        require(env.store->read(project, last->meta.backupId)->utf8 == "next", "life/write-delete-write");
        put(backupFile, "{broken header}\nbody");
        require(!env.store->read(project, last->meta.backupId) && get(backupFile) == "{broken header}\nbody",
                "life/corrupt-preserved");
        env.store->discard(project, last->meta.backupId);
        env.store->finish();
    }
    {
        const auto location = directory + "/duplicate-backups";
        QDir().mkpath(location);
        const auto path = location + "/same.txt", tiedPath = location + "/tied.txt";
        put(path, "disk");
        put(tiedPath, "disk");
        BackupStore store(location + "/backup");
        for (const auto& id : {QStringLiteral("a-new"), QStringLiteral("z-old"),
                               QStringLiteral("tie-a"), QStringLiteral("tie-b")}) {
            const auto text = id.toUtf8();
            store.write({{1, id, project, id.startsWith("tie") ? tiedPath : path, "UTF-8", "LF",
                          false, {true, {}, 4}, 0, 0, 1, text.size()}, text});
        }
        store.finish();
        const auto folder = QDir(location + "/backup").entryList(QDir::Dirs | QDir::NoDotAndDotDot).first();
        const auto root = location + "/backup/" + folder + '/';
        bool timesSet = true;
        for (const auto& id : {QStringLiteral("a-new"), QStringLiteral("z-old"),
                               QStringLiteral("tie-a"), QStringLiteral("tie-b")}) {
            QFile file(root + id + ".bak");
            timesSet &= file.open(QIODevice::ReadWrite) &&
                        file.setFileTime(QDateTime::fromMSecsSinceEpoch(id == "z-old" ? 100000 : 200000),
                                         QFileDevice::FileModificationTime);
        }
        int conflicts = 0;
        QObject::connect(&store, &BackupStore::failed, &store,
                         [&](const QString&, const QString& operation, const QString&) {
                             conflicts += operation == "恢复";
                         });
        const auto selected = store.scan(project);
        store.finish();
        Environment env(location, project);
        auto* doc = env.documents.current();
        const bool recovered = doc && doc->path() == path && doc->snapshotUtf8() == "a-new";
        if (doc)
            env.documents.close(doc);
        env.store->finish();
        Environment restarted(location, project, "restart.json");
        require(timesSet && selected.size() == 1 && selected.first().backupId == "a-new" && conflicts == 1 &&
                    recovered && restarted.documents.all().isEmpty() && !QFileInfo::exists(root + "z-old.bak") &&
                    !QFileInfo::exists(root + "a-new.bak") && QFileInfo::exists(root + "tie-a.bak") &&
                    QFileInfo::exists(root + "tie-b.bak"),
                "life/latest-backup-recovers-old-discarded-ties-preserved");
    }
    // 两个实例共享同一个工作区和备份根；关闭B不能读走或删掉A的未保存正文。
    const auto isolation = directory + "/instances";
    QDir().mkpath(isolation);
    const auto sharedPath = isolation + "/same.txt";
    put(sharedPath, "disk-base");
    const auto backupA = BackupStore::instanceDirectory(isolation + "/backup", SingleInstance::serverName("A"));
    const auto backupB = BackupStore::instanceDirectory(isolation + "/backup", SingleInstance::serverName("B"));
    {
        Environment a(isolation, project, "a.json", backupA);
        auto* doc = a.documents.open(sharedPath);
        replace(doc, "unsaved-from-A");
        a.documents.keepMine(doc);
        a.store->finish();
    }
    bool unseenByB = false;
    {
        Environment b(isolation, project, "b.json", backupB);
        unseenByB = b.documents.all().isEmpty() && b.store->scan(project).isEmpty();
        auto* doc = b.documents.open(sharedPath);
        replace(doc, "unsaved-from-B");
        b.documents.keepMine(doc);
        b.store->finish();
        b.documents.close(doc);
        b.store->finish();
    }
    {
        Environment a(isolation, project, "restart-a.json", backupA);
        auto* doc = a.documents.current();
        require(unseenByB && doc && doc->snapshotUtf8() == "unsaved-from-A" && doc->isModified() &&
                    get(sharedPath) == "disk-base",
                "life/instance-backups-isolated-and-restart-recovers");
    }
    const bool lifecycle = errors.isEmpty();
    const auto lifecycleErrors = errors;
    errors.clear();
    const auto lifecycleMs = phases.restart();
    {
        Environment env(directory, project, "conflict-write.json");
        auto* a = env.documents.open(directory + "/lf.txt");
        auto* b = env.documents.open(directory + "/cr.txt");
        auto* c = env.documents.open(directory + "/crlf.txt");
        replace(a, "mine-a");
        replace(b, "mine-b");
        replace(c, "mine-c");
        int writes = 0;
        QObject::connect(env.store, &BackupStore::written, &env.documents, [&](const QString&, qint32) { ++writes; });
        require(waitUntil([&] { return writes == 3; }), "conflict/commit");
    }
    put(directory + "/lf.txt", "external-changed-size");
    QFile::remove(directory + "/cr.txt");
    put(directory + "/conflict-read.json",
        QJsonDocument(
            QJsonObject{
                {"workspace.tabs",
                 QJsonObject{{project, QJsonObject{{"tabs", QJsonArray{QJsonObject{{"path", directory + "/lf.txt"}}}},
                                                   {"active", 0}}}}}})
            .toJson());
    {
        Environment env(directory, project, "conflict-read.json");
        auto* pending = env.documents.all().last();
        for (auto* candidate : env.documents.all())
            if (candidate->path() == directory + "/crlf.txt")
                pending = candidate;
        const auto renamed = directory + "/renamed.txt";
        QFile::rename(directory + "/crlf.txt", renamed);
        env.documents.consumeFileChanges(
            {{"changes",
              QJsonArray{QJsonObject{{"kind", "rename"}, {"oldPath", directory + "/crlf.txt"}, {"path", renamed}}}}});
        env.store->finish();
        const auto renamedMeta = env.store->scan(project);
        const auto found = std::find_if(renamedMeta.begin(), renamedMeta.end(),
                                        [&](const BackupMeta& m) { return m.path == renamed; });
        require(!pending->isLoaded() && pending->path() == renamed && found != renamedMeta.end() &&
                    env.store->read(project, found->backupId)->utf8 == "mine-c",
                "conflict/lazy-rename");
        env.documents.close(pending);
        env.store->finish();
        // opened 中已订阅外改；首次载入必须通知一次，重复文件事件不能再次通知。
        auto* a = env.documents.open(directory + "/lf.txt");
        auto* b = env.documents.open(directory + "/cr.txt");
        const int firstChanges = env.externalChanges;
        env.documents.consumeFileChanges({{"rescan", true}});
        require(a->snapshotUtf8() == "mine-a" && b->snapshotUtf8() == "mine-b" && b->isDeleted() && firstChanges == 1 &&
                    env.externalChanges == 1,
                "conflict/restored-and-not-repeated");
        env.documents.keepMine(a);
        env.store->finish();
        const auto saved = env.store->scan(project);
        for (const auto& meta : saved)
            if (meta.path == a->path())
                require(meta.disk.size == QByteArray("external-changed-size").size(), "conflict/keep-baseline");
        env.documents.reload(a);
        env.documents.close(b);
        env.store->finish();
        require(a->snapshotUtf8() == "external-changed-size" && !a->isModified() && env.store->scan(project).isEmpty(),
                "conflict/reload");
    }
    // 非活动恢复标签在全部保存时才首次加载，不能绕过磁盘基线冲突。
    const auto lazyDirectory = directory + "/lazy-save";
    QDir().mkpath(lazyDirectory);
    const auto lazyPath = lazyDirectory + "/changed.txt";
    const auto cleanPath = lazyDirectory + "/clean.txt";
    put(lazyPath, "original");
    put(cleanPath, "clean");
    {
        Environment env(lazyDirectory, project);
        env.documents.open(cleanPath);
        auto* doc = env.documents.open(lazyPath);
        replace(doc, "recovered-mine");
        env.documents.keepMine(doc);
        env.documents.setCurrent(env.documents.all().first());
        env.session.setValue("workspace.tabs",
                             QJsonObject{{project, QJsonObject{{"tabs", QJsonArray{QJsonObject{{"path", cleanPath}},
                                                                                   QJsonObject{{"path", lazyPath}}}},
                                                               {"active", 0}}}});
        env.store->finish();
    }
    put(lazyPath, "externally-rewritten");
    {
        Environment env(lazyDirectory, project);
        auto* doc = env.documents.all().last();
        const bool lazy = !doc->isLoaded();
        const bool saved = chooseConfirmation(env.documents, QStringLiteral("全部保存"));
        require(lazy && !saved && doc->isModified() && doc->snapshotUtf8() == "recovered-mine" &&
                    env.externalChanges == 1 && get(lazyPath) == "externally-rewritten",
                "conflict/lazy-save-all-preserves-external");
    }
    return {{"table", table},
            {"tableErrors", QJsonArray::fromStringList(tableErrors)},
            {"tableMs", tableMs},
            {"lifecycleMs", lifecycleMs},
            {"externalMs", phases.elapsed()},
            {"lifecycle", lifecycle},
            {"lifecycleErrors", QJsonArray::fromStringList(lifecycleErrors)},
            {"external", errors.isEmpty()},
            {"externalErrors", QJsonArray::fromStringList(errors)}};
}

const QByteArray restoredText = QStringLiteral("start\r\n中文😀\r\nend").toUtf8();

QJsonObject performance(const QString& directory, const QString& project)
{
    Environment env(directory, project);
    BackupStore measured(directory + "/measured");
    QJsonArray series;
    for (int mib : {1, 5, 10}) {
        for (const auto& edit : {QStringLiteral("append"), QStringLiteral("middle")}) {
            const auto path = directory + QString("/perf-%1-%2.txt").arg(mib).arg(edit);
            const auto initial = sizedText(mib * 1024 * 1024 - 1024);
            put(path, initial);
            auto* doc = env.documents.open(path);
            const QFileInfo baseline(path);
            const auto baselineTime = baseline.lastModified().toMSecsSinceEpoch(), baselineSize = baseline.size();
            QElapsedTimer submitted;
            bool done = false;
            qint64 completedUs = 0;
            const auto connection =
                QObject::connect(&measured, &BackupStore::written, &env.documents, [&](const QString&, qint32) {
                    completedUs = submitted.nsecsElapsed() / 1000;
                    done = true;
                });
            for (int trial = 0; trial < 12; ++trial) {
                if (edit == "middle")
                    doc->view()->sci(SCI_INSERTTEXT, doc->view()->sci(SCI_GETLENGTH) / 2, sptr_t("b"));
                else
                    doc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("b"));
                done = false;
                submitted.start();
                // 与正式入口相同的 snapshotUtf8、元数据字段和 write；测量不增加产品分支。
                auto bytes = doc->snapshotUtf8();
                BackupMeta meta{1,
                                QUuid::createUuid().toString(QUuid::Id128),
                                project,
                                path,
                                doc->encoding(),
                                doc->eol(),
                                doc->bom(),
                                {true, baselineTime, baselineSize},
                                doc->view()->sci(SCI_GETCURRENTPOS),
                                int(doc->view()->sci(SCI_GETFIRSTVISIBLELINE)),
                                doc->textVersion(),
                                bytes.size()};
                measured.write({meta, std::move(bytes)});
                const auto uiUs = submitted.nsecsElapsed() / 1000;
                doc->view()->sci(SCI_SETSAVEPOINT);
                const bool ok = waitUntil([&] { return done; });
                series.append(QJsonObject{{"mib", mib},
                                          {"edit", edit},
                                          {"trial", trial},
                                          {"uiUs", uiUs},
                                          {"id", meta.backupId},
                                          {"bytes", meta.textBytes},
                                          {"submitToWrittenUs", completedUs},
                                          {"committed", ok}});
                measured.discard(project, meta.backupId);
            }
            QObject::disconnect(connection);
            env.documents.close(doc);
        }
    }
    measured.finish();
    // 连续输入实测真正的 Documents 时钟；不拿显式 write 的结果替代防抖验收。
    const auto path = directory + "/continuous.txt";
    put(path, sizedText(5 * 1024 * 1024 - 2048));
    auto* doc = env.documents.open(path);
    QElapsedTimer clock;
    clock.start();
    QJsonArray commits;
    qint64 lastInputMs = 0;
    QObject::connect(env.store, &BackupStore::written, &env.documents, [&](const QString&, qint32 version) {
        commits.append(QJsonObject{
            {"ms", clock.elapsed()}, {"version", version}, {"sinceLastInputMs", clock.elapsed() - lastInputMs}});
    });
    QTimer input;
    input.setInterval(100);
    input.setTimerType(Qt::PreciseTimer);
    QObject::connect(&input, &QTimer::timeout, &env.documents, [&] {
        if (clock.elapsed() >= 6500) {
            input.stop();
            return;
        }
        doc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
        lastInputMs = clock.elapsed();
    });
    input.start();
    const bool completed = waitUntil([&] { return !input.isActive() && commits.size() >= 2; });
    env.documents.close(doc);
    env.store->finish();
    return {{"series", series},
            {"continuous", commits},
            {"completed", completed},
            {"scope",
             "UI=snapshotUtf8+metadata+write enqueue; submitToWritten includes background I/O and signal delivery"}};
}
} // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("Kestrel");
    QStandardPaths::setTestModeEnabled(true);
    const auto args = app.arguments();
    if (args.size() != 4)
        return 2;
    const auto mode = args[1];
    const auto directory = QDir::fromNativeSeparators(args[2]), project = QDir::fromNativeSeparators(args[3]);
    if (mode == "checks") {
        output(checks(directory, project));
        return 0;
    }
    if (mode == "performance") {
        output(performance(directory, project));
        return 0;
    }
    Environment env(directory, project, "state.json",
                    BackupStore::instanceDirectory(directory + "/backup", SingleInstance::serverName("crash-probe")));
    if (mode == "write") {
        auto* doc = env.documents.open(directory + "/original.txt");
        if (!doc)
            return 3;
        QObject::connect(env.store, &BackupStore::written, &env.documents, [&, doc](const QString&, qint32 version) {
            if (version != doc->textVersion())
                return;
            // 写入未提交尾部后暂停事件循环，避免父进程来不及强杀时，下一轮防抖又提交了尾部。
            doc->view()->sci(SCI_APPENDTEXT, 14, sptr_t("-not-committed"));
            output({{"stage", "written"}});
            std::getchar();
            app.exit(5);
        });
        replace(doc, restoredText);
        doc->view()->sci(SCI_GOTOPOS, 7);
        return app.exec();
    }
    if (mode == "read") {
        auto* doc = env.documents.current();
        const auto original = QByteArray::fromHex("fffe62006100730065000d000a00");
        bool ok = doc && doc->isLoaded() && doc->snapshotUtf8() == restoredText && doc->isModified() &&
                  doc->encoding() == "UTF-16LE" && doc->bom() && doc->eol() == "CRLF" &&
                  doc->view()->sci(SCI_GETCURRENTPOS) == 7 && !doc->view()->sci(SCI_CANUNDO) &&
                  get(directory + "/original.txt") == original;
        if (doc) {
            doc->view()->sci(SCI_APPENDTEXT, 1, sptr_t("x"));
            doc->view()->sci(SCI_UNDO);
            ok &= doc->snapshotUtf8() == restoredText && doc->isModified();
        }
        output({{"ok", ok}});
        return ok ? 0 : 4;
    }
    return 2;
}
