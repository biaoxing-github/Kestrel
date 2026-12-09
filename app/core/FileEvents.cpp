#include "core/FileEvents.h"
#include "core/CoreBridge.h"
#include "core/Git.h"
#include "core/Settings.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

namespace kestrel {
namespace {
// 一个进程中不同工作台/自检门面也不能复用已排队事件的代号。
quint64 nextGeneration()
{
    static quint64 next = 0;
    return ++next;
}
} // namespace
FileEvents::FileEvents(CoreBridge& bridge, Workspace& workspace, const Settings& settings, Documents& documents,
                       Git& git, QObject* parent)
    : QObject(parent)
    , m_bridge(bridge)
    , m_workspace(workspace)
    , m_settings(settings)
    , m_documents(documents)
    , m_git(git)
{
    m_update.setSingleShot(true);
    // 已注入两个功能消费者，统一在门面连接；工作台只负责创建及文件树接线。
    connect(this, &FileEvents::changed, &documents, &Documents::consumeFileChanges);
    connect(this, &FileEvents::changed, &git, &Git::consumeFileChanges);
    connect(&m_update, &QTimer::timeout, this, &FileEvents::update);
    connect(&workspace, &Workspace::rootChanged, this, [this] {
        // 立即失效旧代；同一事件轮的文档恢复和 Git ready 只提交一次目录集合。
        m_gen = nextGeneration();
        m_last.clear();
        m_update.start();
    });
    connect(&settings, &Settings::changed, this, [this] { m_update.start(); });
    connect(&documents, &Documents::opened, this, [this](Document* doc, int) {
        attach(doc);
        m_update.start();
    });
    connect(&documents, &Documents::closed, this, [this] { m_update.start(); });
    connect(&git, &Git::statusChanged, this, [this] { m_update.start(); });
    connect(&bridge, &CoreBridge::fileChanges, this, [this](quint64 gen, const QJsonObject& batch) {
        if (gen == m_gen)
            emit changed(batch);
    });
    for (auto* doc : documents.all())
        attach(doc);
    m_update.start();
}
FileEvents::~FileEvents()
{
    m_bridge.core().watch_set(nextGeneration(), "", "[]", "[]", "[]");
}
void FileEvents::attach(Document* doc)
{
    connect(doc, &Document::stateChanged, this, [this] { m_update.start(); });
}
void FileEvents::update()
{
    const auto root = QDir::fromNativeSeparators(m_workspace.root());
    QStringList external, gitDirs;
    for (auto* doc : m_documents.all()) {
        const auto path = doc->path();
        if (root.isEmpty() || (!path.startsWith(root + '/', Qt::CaseInsensitive) && path != root))
            external.append(QFileInfo(path).absolutePath());
    }
    const auto status = m_git.status();
    if (status.value("state") == "ready") {
        gitDirs.append(status.value("gitDir").toString());
        gitDirs.append(status.value("gitCommonDir").toString());
    }
    for (auto* paths : {&external, &gitDirs}) {
        paths->removeDuplicates();
        paths->sort();
    }
    const auto excludes = m_settings.value("files.exclude").toArray();
    const auto dirs = QJsonArray::fromStringList(external), git = QJsonArray::fromStringList(gitDirs);
    const auto snapshot = QJsonDocument(QJsonArray{root, dirs, git, excludes}).toJson(QJsonDocument::Compact);
    if (snapshot == m_last)
        return;
    m_last = snapshot;
    m_gen = nextGeneration();
    m_bridge.core().watch_set(m_gen, root.toStdString(),
                              QJsonDocument(dirs).toJson(QJsonDocument::Compact).toStdString(),
                              QJsonDocument(git).toJson(QJsonDocument::Compact).toStdString(),
                              QJsonDocument(excludes).toJson(QJsonDocument::Compact).toStdString());
}
} // namespace kestrel
