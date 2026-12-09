#pragma once

#include <QPoint>
#include <QPointer>
#include <QString>

#include "shell/LspPopoverFrame.h"

class QEnterEvent;
class QTextBrowser;
class QTimer;

namespace kestrel {

class Document;
class Settings;

// LSP 悬停文档浮层：
// - 与 CompletionPopup 共用 LspPopoverFrame 外框组件
// - 使用 QTextDocument::setMarkdown 渲染文档内容，绝不抢占编辑器焦点
// - 借鉴 microsoft/vscode contentHoverController.ts（MIT License, Copyright (c) Microsoft Corporation）的隐藏时机：
//   鼠标向浮层移动或进入浮层时保持显示，离开浮层后延迟收起；滚动、点击、按键、Esc 或打开补全时立即收起
class HoverPopup : public LspPopoverFrame {
    Q_OBJECT

public:
    explicit HoverPopup(const Theme& theme, QWidget* parent = nullptr);

    void showHover(quint64 reqId, Document* doc, const QString& markdown, const QPoint& globalAnchor, int lineHeight);
    void hidePopup(bool emitCancel = false);

    // 编辑器 dwellEnd 触发延迟隐藏；若鼠标随后向浮层移动或进入浮层则取消隐藏
    void scheduleHide(const QPoint& globalMousePos);
    void handleEditorMouseMove(const QPoint& globalMousePos);

    quint64 requestId() const { return m_reqId; }
    Document* document() const { return m_doc; }
    QString markdownText() const { return m_markdown; }
    QString plainText() const;

    void applyTheme(const Theme& theme) override;
    void applySettings(const Settings& settings);

signals:
    void cancelled(quint64 reqId);

protected:
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    void applyDocumentStyle();
    void updateContentAndPlace(const QPoint& globalAnchor, int lineHeight);

    QTextBrowser* m_browser = nullptr;
    QTimer* m_hideTimer = nullptr;
    quint64 m_reqId = 0;
    QPointer<Document> m_doc;
    QString m_markdown;
    QPoint m_lastAnchor;
    int m_lastLineHeight = 18;
    QPoint m_lastMousePos;
    bool m_mouseInside = false;
    QString m_fontFamily;
    int m_fontSize = 0;
};

} // namespace kestrel
