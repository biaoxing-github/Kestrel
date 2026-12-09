#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QWidget>

#include "theme/Theme.h"

class QFileSystemModel;
class QLabel;
class QStackedWidget;
class QTreeView;

namespace kestrel {

class ExcludeFilterModel;
class FileIcons;
class FileTreeDelegate;
class Workspace;

// 文件树面板（U4 / 4.14）：
// 模型自创建起永久设置 QFileSystemModel::DontWatchForChanges，不启用 Qt 原生目录监听；
// 消费 FileEvents::changed 批次，仅在已加载父目录发生 create/remove/rename 或收到 rescan 时，
// 按 500 ms 限频与末批补刷异步重建模型并按路径恢复展开、选中和滚动位置。
class FileTreePanel : public QWidget {
    Q_OBJECT

public:
    FileTreePanel(const Theme& theme, FileIcons& fileIcons, const Workspace& workspace, QWidget* parent = nullptr);

    void setRootPath(const QString& rootPath);
    QString rootPath() const { return m_rootPath; }
    void refreshFilter();
    void setCurrentFile(const QString& absolutePath);
    void setGitStatus(const QJsonObject& status);
    void onFileChanges(const QJsonObject& batch);
    QString gitBadgeForPath(const QString& absolutePath) const;
    bool hasDirtyDotForPath(const QString& absolutePath) const;
    const QFileSystemModel* fileSystemModel() const { return m_fsModel; }
    void applyTheme(const Theme& theme);

signals:
    void fileActivated(const QString& absolutePath);
    void openFolderRequested();
    void modelRebuilt(qint64 elapsedMs);

private:
    QFileSystemModel* createFsModel();
    void cancelPendingRebuild();
    void scheduleRebuild();
    void startRebuild();
    void queueLoadedChildren(const QString& loadedPath);
    void onPendingDirectoryLoaded(quint64 gen, const QString& loadedPath);
    void commitRebuild();

    QString m_rootPath;
    FileIcons& m_fileIcons;
    QStackedWidget* m_stack;
    QLabel* m_headerTitle;
    QTreeView* m_tree;
    QFileSystemModel* m_fsModel;
    QFileSystemModel* m_pendingModel = nullptr;
    ExcludeFilterModel* m_proxy;
    FileTreeDelegate* m_delegate;

    // 路径键统一为规范斜杠分隔小写绝对路径；不跨模型保存 QModelIndex
    QHash<QString, QString> m_expandedDirs;
    QSet<QString> m_loadedDirs;
    QString m_desiredCurrentPath;
    bool m_restoringView = false;

    quint64 m_rebuildGen = 0;
    QElapsedTimer m_lastRebuildTimer;
    QElapsedTimer m_rebuildMeasureTimer;
    QTimer m_rebuildTimer;
    bool m_rebuildTrailing = false;
    QSet<QString> m_pendingDirs;
    QStringList m_remainingExpanded;
};

} // namespace kestrel
