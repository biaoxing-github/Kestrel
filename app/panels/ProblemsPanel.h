#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QStackedWidget;
class QStandardItemModel;
class QTreeView;

namespace kestrel {

class FileIcons;
class ProblemsDelegate;

// 诊断（Problems）面板：
// - 借鉴 microsoft/vscode markersView.ts（MIT License, Copyright (c) Microsoft
// Corporation）按文件分组展示全部诊断（含未打开文件）
// - 区分错误（severity=1）、警告（severity=2）与其他级别，统计并广播错误/警告计数
// - 点击诊断项仅发出原始路径与 LSP UTF-16 range，由主窗口打开文档后交 EditorView::lspBytePosition
// 换算定位，不在界面重复实现坐标换算
class ProblemsPanel : public QWidget {
    Q_OBJECT

public:
    ProblemsPanel(const Theme& theme, const FileIcons& fileIcons, QWidget* parent = nullptr);

    void setWorkspaceRoot(const QString& root);
    void setDiagnostics(const QString& path, const QJsonArray& diagnostics);
    void clearAll();

    int errorCount() const { return m_errorCount; }
    int warningCount() const { return m_warningCount; }
    int totalCount() const { return m_totalCount; }
    QTreeView* treeView() const { return m_tree; }

    void applyTheme(const Theme& theme);

signals:
    void countsChanged(int errors, int warnings);
    void diagnosticActivated(const QString& path, const QJsonObject& range);

private:
    void rebuildModel();
    void activateIndex(const QModelIndex& index);

    Theme m_theme;
    const FileIcons& m_fileIcons;
    QString m_workspaceRoot;
    QMap<QString, QJsonArray> m_byPath;
    int m_errorCount = 0;
    int m_warningCount = 0;
    int m_totalCount = 0;

    QStackedWidget* m_stack = nullptr;
    QLabel* m_emptyLabel = nullptr;
    QTreeView* m_tree = nullptr;
    QStandardItemModel* m_model = nullptr;
    ProblemsDelegate* m_delegate = nullptr;
};

} // namespace kestrel
