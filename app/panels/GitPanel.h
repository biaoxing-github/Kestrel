#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QToolButton;

namespace kestrel {

class FileIcons;
class Git;
class GitListDelegate;

// 侧栏 Git 面板（4.12 节）：
// 仅消费 AppContext::git 门面信号，不直接连接 CoreBridge 原始事件。
// 提供提交框（局部 Ctrl+Enter 提交）、暂存区与工作区两个文件列表、操作中状态与原样错误展示。
class GitPanel : public QWidget {
    Q_OBJECT

public:
    GitPanel(const Theme& theme, FileIcons& fileIcons, Git& git, QWidget* parent = nullptr);

    QStringList selectedWorkingPaths() const;
    QStringList selectedStagedPaths() const;
    QString commitMessage() const;
    void clearCommitMessage();
    void focusCommitInput();
    void applyTheme(const Theme& theme);

signals:
    void refreshRequested();
    void stageRequested();
    void unstageRequested();
    void commitRequested();
    void fileActivated(const QString& absolutePath);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void onStatusChanged(quint64 gen, const QJsonObject& status);
    void onOperationFinished(quint64 operation, const QJsonObject& result);
    void onBusyChanged(bool busy);
    void onGitMessage(const QString& text);
    void updateActionStates();
    void showError(const QString& text);
    void clearError();
    void populateList(QListWidget* list, const QList<QJsonObject>& entries, bool staged);
    void activateItem(QListWidget* list, int row);

    FileIcons& m_fileIcons;
    Git& m_git;
    QString m_repoRoot;
    bool m_busy = false;

    QStackedWidget* m_stack;
    QLabel* m_emptyLabel;
    QToolButton* m_refreshBtn;
    QPlainTextEdit* m_commitInput;
    QPushButton* m_commitBtn;
    QLabel* m_busyLabel;
    QLabel* m_errorLabel;
    QLabel* m_stagedCount;
    QToolButton* m_unstageBtn;
    QListWidget* m_stagedList;
    QLabel* m_changesCount;
    QToolButton* m_stageBtn;
    QListWidget* m_changesList;
    GitListDelegate* m_stagedDelegate;
    GitListDelegate* m_changesDelegate;
};

} // namespace kestrel
