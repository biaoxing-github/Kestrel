#pragma once

#include <QJsonObject>
#include <QPoint>
#include <QPointer>
#include <QString>

#include "shell/LspPopoverFrame.h"

class QListView;
class QTextBrowser;

namespace kestrel {

class CompletionDelegate;
class CompletionModel;
class Document;
class Settings;

// LSP 补全浮层：
// - 与 HoverPopup 共用 LspPopoverFrame 外框组件，不抢占编辑器焦点
// - 左侧展示候选项列表（标签 + 详情），右侧展示当前选中项的 doc_md（Markdown 渲染）
// - 布局、翻页循环与确认流程借鉴 microsoft/vscode suggestWidget.ts（MIT License, Copyright (c) Microsoft Corporation）
// - 继续输入时本地复用 CoreBridge::fuzzyScore 按 filter/label 过滤；仅在 incomplete=true 时由主窗口重新请求
class CompletionPopup : public LspPopoverFrame {
    Q_OBJECT

public:
    explicit CompletionPopup(const Theme& theme, QWidget* parent = nullptr);

    void showCompletion(quint64 reqId, Document* doc, int baseVersion, int anchorLine, int anchorStartByte,
                        const QJsonObject& result, const QPoint& globalAnchor, int lineHeight,
                        const QString& initialPrefix);
    void updateFilter(const QString& prefix);
    void updateAnchor(const QPoint& globalAnchor, int lineHeight);
    void hidePopup(bool emitCancel = false);

    void selectNext();
    void selectPrevious();
    void selectNextPage();
    void selectPreviousPage();
    void acceptCurrent();

    bool isIncomplete() const { return m_incomplete; }
    quint64 requestId() const { return m_reqId; }
    Document* document() const { return m_doc; }
    int baseVersion() const { return m_baseVersion; }
    int anchorLine() const { return m_anchorLine; }
    int anchorStartByte() const { return m_anchorStartByte; }
    int visibleCount() const;
    QString selectedLabel() const;

    void applyTheme(const Theme& theme) override;
    void applySettings(const Settings& settings);

signals:
    void accepted(Document* doc, int baseVersion, const QJsonObject& item);
    void cancelled(quint64 reqId);

private:
    void moveSelection(int delta, bool wrap);
    void syncDocPane();
    void updateGeometryForContent();
    void applyDocStyle();

    QListView* m_list = nullptr;
    QWidget* m_divider = nullptr;
    QTextBrowser* m_docView = nullptr;
    CompletionModel* m_model = nullptr;
    CompletionDelegate* m_delegate = nullptr;

    quint64 m_reqId = 0;
    QPointer<Document> m_doc;
    int m_baseVersion = -1;
    int m_anchorLine = -1;
    int m_anchorStartByte = 0;
    bool m_incomplete = false;
    QPoint m_lastAnchor;
    int m_lastLineHeight = 18;
    QString m_fontFamily;
    int m_fontSize = 0;
};

} // namespace kestrel
