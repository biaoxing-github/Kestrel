#pragma once

#include <QAbstractItemView>
#include <QHash>
#include <QIcon>
#include <QJsonArray>
#include <QList>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QWidget>
#include <functional>
#include <memory>
#include <utility>

#include "theme/Theme.h"

class QLabel;
class QLineEdit;
class QListView;

namespace kestrel {

class CoreBridge;
class FileIcons;
struct FuzzyLocationData;
struct FuzzyPageData;
struct FuzzySnapshotData;
class PaletteDelegate;
class PaletteModel;

// 命令面板条目：合并命令、工作区文件、主题三类数据源（U9 / 4.13.5）。
struct PaletteItem {
    QString id;
    QString kind; // "command" | "theme" | "file"
    QString group;
    QString title;
    QString path; // 仅 kind == "file" 的显式条目填写绝对路径
    QString shortcut;
    QIcon icon;
    std::function<void()> run;
    QString description;                // 行内次要描述（如任务完整命令预览，超宽时右端省略）
    QString detail;                     // 选中项底部的只读详情预览（空时不显示）
    std::function<void()> runSecondary; // 可选次要动作（Ctrl+Enter，例如在新窗口打开最近项目）
};

// 主窗口内浮层命令面板（U9，Ctrl+K）：
// 由 QLineEdit + QListView 组成，经 CoreBridge 后台分页模糊会话按 128 行页懒加载（最多缓存 6 页），
// 并以 UTF-16 下标高亮命中字符。
class CommandPalette : public QWidget {
    Q_OBJECT

public:
    static constexpr quint32 kPageSize = 128;
    static constexpr int kMaxCachedPages = 6;

    CommandPalette(CoreBridge& core, const Theme& theme, QWidget* parent = nullptr, QWidget* anchor = nullptr);
    ~CommandPalette() override;

    // root 为空时仅匹配显式条目；非空时在后台合并扫描工作区文件。
    void open(QList<PaletteItem> items, const QString& root = {});
    // 全量替换显式条目；面板可见时以当前查询发起新 gen，不重开会话。
    void setItems(QList<PaletteItem> items);
    // 工作区或 exclude 配置变化时关闭旧会话并以新 root/excludes 重开，保留当前输入查询。
    void reopenSession(const QString& root, QList<PaletteItem> items);
    void closePalette();
    bool isOpen() const { return isVisible(); }

    void setQuery(const QString& text);
    int visibleCount() const;
    int cachedPageCount() const;
    QString currentDetailText() const;
    void triggerSelected(bool secondary = false);
    void applyTheme(const Theme& theme);

signals:
    void closed();
    void fileActivated(const QString& absolutePath);
    void message(const QString& text);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    enum class LocateKind { Selection, ViewportAnchor };

    struct PendingPage {
        quint64 snapshot = 0;
        quint32 pageIndex = 0;
    };

    struct PendingLocate {
        quint64 snapshot = 0;
        LocateKind kind = LocateKind::Selection;
        QString id;
    };

    struct PendingActivation {
        bool active = false;
        quint64 session = 0;
        quint64 gen = 0;
        quint64 snapshot = 0;
        int row = -1;
        bool fromSelection = false;
        bool secondary = false;
    };

    void replaceExplicitItems(QList<PaletteItem> items);
    void resetQueryState();
    void onFuzzySnapshot(const FuzzySnapshotData& snapshot);
    void onFuzzyRows(const FuzzyPageData& page);
    void onFuzzyLocated(const FuzzyLocationData& location);
    std::pair<quint32, quint32> visiblePageRange() const;
    void ensurePageRequested(quint32 pageIndex);
    void requestVisiblePages(int scrollDirection);
    void setCurrentRowProgrammatically(int row, bool scroll);
    void scrollToRowProgrammatically(int row, QAbstractItemView::ScrollHint hint);
    void repositionDialog();
    void updateDetailPreview();
    void moveSelection(int delta);
    void activateRow(int row, bool fromSelection, bool secondary = false);
    void tryCompletePendingActivation();

    CoreBridge& m_core;
    Theme m_theme;
    std::unique_ptr<FileIcons> m_fileIcons;
    QWidget* m_dialog;
    QLabel* m_searchIcon;
    QLineEdit* m_input;
    QListView* m_list;
    QLabel* m_detailLabel;
    QLabel* m_hintLabel;
    PaletteModel* m_model;
    PaletteDelegate* m_delegate;
    QPointer<QWidget> m_anchor;
    QPointer<QWidget> m_previousFocus;
    quint64 m_session = 0;
    quint64 m_queryGen = 0;
    quint64 m_snapshot = 0;
    quint32 m_total = 0;
    bool m_hasSnapshotForGen = false;
    bool m_errorShownForSession = false;
    bool m_userChangedSelection = false;
    bool m_userScrolledViewport = false;
    bool m_programmaticSelection = false;
    bool m_programmaticScroll = false;
    int m_lastScrollValue = 0;
    quint64 m_selectionLocateRequest = 0;
    quint64 m_anchorLocateRequest = 0;
    QString m_selectedId;
    QString m_viewportAnchorId;
    QHash<quint64, PendingPage> m_pageRequests;
    QSet<quint32> m_requestedPagesForSnapshot;
    QHash<quint64, PendingLocate> m_locateRequests;
    PendingActivation m_pendingActivate;
    QList<PaletteItem> m_explicitItems;
    QHash<QString, int> m_explicitIndexById;
    QJsonArray m_explicitEntriesJson;
};

} // namespace kestrel
