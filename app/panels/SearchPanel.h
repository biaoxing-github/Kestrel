#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QLineEdit;
class QStandardItemModel;
class QTimer;
class QToolButton;
class QTreeView;

namespace kestrel {

class FileIcons;
class SearchResultDelegate;

// 项目搜索面板（U5）：
// 输入停止 150ms 后触发 searchRequested；接收带 gen 的流式命中批次（非当前 gen 直接丢弃），
// 按文件分组展示并在行文本上按 UTF-16 ranges 高亮匹配区间。
class SearchPanel : public QWidget {
    Q_OBJECT

public:
    SearchPanel(const Theme& theme, const FileIcons& fileIcons, QWidget* parent = nullptr);

    void focusInput();
    void setActiveGeneration(quint64 gen);
    void appendHits(quint64 gen, const QJsonArray& files);
    void finishSearch(quint64 gen, const QJsonObject& stats);
    void clearResults(const QString& hint = {});
    void applyTheme(const Theme& theme);

signals:
    // options：{regex, caseSensitive, wholeWord, include, exclude}，与 4.11 startSearch 一致
    void searchRequested(const QString& query, const QJsonObject& options);
    // path 为相对工作区路径；line 从 1 开始；byteColumn / byteLength 供 Documents::openAt 使用
    void hitActivated(const QString& relativePath, int line, int byteColumn, int byteLength);

private:
    void scheduleSearch();
    void emitSearchNow();

    Theme m_theme;
    const FileIcons& m_fileIcons;
    QLineEdit* m_query;
    QToolButton* m_caseBtn;
    QToolButton* m_wordBtn;
    QToolButton* m_regexBtn;
    QLineEdit* m_include;
    QLineEdit* m_exclude;
    QLabel* m_summary;
    QTreeView* m_tree;
    QStandardItemModel* m_model;
    SearchResultDelegate* m_delegate;
    QTimer* m_debounce;
    quint64 m_activeGen = 0;
    QHash<QString, int> m_fileRows;
};

} // namespace kestrel
