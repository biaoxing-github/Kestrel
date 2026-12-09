#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <ScintillaEditBase.h>
#include <string>

#include "theme/Theme.h"

namespace kestrel {

struct Language;
class Document;
class Settings;
struct FindOptions {
    bool caseSensitive = false, wholeWord = false, regex = false;
};

// 每个标签页一个编辑器实例。只封装实际用到的 Scintilla 消息，不生成全量包装。
class EditorView : public ScintillaEditBase {
    Q_OBJECT

public:
    explicit EditorView(const Theme& theme, QWidget* parent = nullptr);

    sptr_t sci(unsigned int msg, uptr_t w = 0, sptr_t l = 0) { return send(msg, w, l); }
    // Qt 浮层、输入事件继续使用逻辑像素，Scintilla 的绘制度量按当前技术换算。
    QPoint popupAnchor(int bytePosition);
    int logicalLineHeight(int line);

    void applyTheme(const Theme& theme);
    void applySettings(const Settings& settings);
    int highlightAll(const QString& text, const FindOptions& o);
    int findNext(const QString& text, const FindOptions& o, bool backward);
    bool replaceCurrent(const QString& text, const QString& replacement, const FindOptions& o);
    int replaceAll(const QString& text, const QString& replacement, const FindOptions& o);
    void clearHighlights();
    void toggleComment();
    // hunks 是 HEAD 与当前缓冲区的差异；空数组清除标记。
    void setGitHunks(const QJsonArray& hunks);
    // LSP只使用UTF-16坐标；转换不复制整个缓冲区，非法服务端范围返回-1。
    QJsonObject lspPosition(int bytePosition);
    sptr_t lspBytePosition(const QJsonObject& position);
    void setDiagnostics(const QJsonArray& diagnostics);
    void setLspTriggers(const QStringList& triggers) { m_lspTriggers = triggers; }
    void setLspEligible(bool eligible) { m_lspEligible = eligible; }

signals:
    void message(const QString& text);
    void lspCompletionRequested(int bytePosition);
    void lspHoverRequested(int bytePosition);
    void lspDefinitionRequested(int bytePosition);
    void lspCancelRequested();
    // 鼠标离开悬停区域只关闭悬停，不取消补全或定义。
    void lspHoverCancelRequested();

protected:
    bool event(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    friend class Document;
    void setLanguage(const Language* lang);
    void applyColors();
    void updatePaintScale();
    void indentNewLine(int ch);
    QList<QPair<sptr_t, sptr_t>> matches(const QByteArray& text, const FindOptions& o);

    Theme m_theme;
    const Language* m_lang = nullptr;
    QByteArray m_fontFamily = "NSimSun";
    int m_fontSize = 975;
    qreal m_editorScale = 1.0;
    QStringList m_lspTriggers;
    bool m_lspEligible = false; // 由门面统一判定，合格文档的Ctrl+单击不再进入Scintilla多光标路径。
};

} // namespace kestrel
