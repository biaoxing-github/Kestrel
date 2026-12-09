#pragma once

#include "panels/TerminalDecorations.h"
#include "panels/TerminalLinks.h"
#include "theme/Theme.h"
#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>
#include <memory>

namespace kestrel {
class CoreBridge;
class Settings;
struct TermFrame;

// 终端输入、选择和链接命中共用 Rust 可见帧，不复制终端状态。
class TerminalView : public QWidget {
    Q_OBJECT
public:
    explicit TerminalView(CoreBridge& bridge, const Theme& theme, QWidget* parent = nullptr);
    ~TerminalView() override;

    // 首次展开时调用；失败保留错误供状态栏显示，下次展开可重试。
    // shellArgs 原样拼在 shell 命令行后（自检用它传 -NoProfile 等）；正常使用为空。
    bool start(const QString& cwd, const QString& shellArgs = {});
    // 接管任务已创建的 PTY；重跑先关闭旧 ID，不再启动第二个 shell。
    void attachTerminal(quint64 id, const QString& cwd);
    void applyTheme(const Theme& theme);
    // 字体使用逻辑像素；更新已有PTY行列，但不重启shell或丢弃输出。
    void applySettings(const Settings& settings);
    quint64 terminalId() const { return m_id; }
    QSize gridSize() const;
    void setWorkspaceRoot(const QString& root);
    bool hasSelection() const;
    void copySelection();
    void pasteClipboard();

signals:
    void message(const QString& text);
    void selectionChanged(bool selected);
    // 列单位由链接解析器决定，原样传给界面定位入口。
    void fileLinkActivated(const QString& path, int line, int column, bool fileNameOnly, TerminalColumnUnit columnUnit);

protected:
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void inputMethodEvent(QInputMethodEvent* event) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    CoreBridge& m_bridge;
    Theme m_theme;
    quint64 m_id = 0;
    bool m_exited = false;
    // 逻辑像素，Qt 自动处理显示器 DPI；网格原点含 8px 内边距。
    qreal m_cellWidth = 0;
    qreal m_cellHeight = 0;
    QRectF m_cursorRect;
    QString m_preedit;
    QString m_workspace;
    bool m_selecting = false;
    // 无选区时不再逐次构造上游文本；只在选择/输出可能改变结果时同步。
    bool m_hasSelection = false;
    // 精密滚轮不足一行的角度留给后续事件累加。
    int m_wheelRemainder = 0;
    QPointF m_pointer;
    QTimer m_autoScroll;
    // 保存本次选择的文本；短时占用期间仍让界面处理事件，新复制会替换旧请求。
    QString m_pendingCopy;
    QTimer m_copyRetry;
    QElapsedTimer m_copyElapsed;
    TerminalLink m_hover;
    QList<QRectF> m_hoverRects;
    // 只保存最近一次派生可见帧；终端状态仍由 Rust 独占，内容变化后按需重新获取。
    std::unique_ptr<TermFrame> m_frame;
    bool m_frameDirty = true;
    const TermFrame& frame();
    void selectAt(const QPointF& point, bool begin);
    void updateLink(const QPointF& point, bool control);
    void notifySelection(bool selected);
    void writeClipboard();
};
} // namespace kestrel
