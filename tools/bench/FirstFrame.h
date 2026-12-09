#pragma once

#include <QApplication>
#include <QEvent>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QWidget>
#include <functional>
#include <qt_windows.h>

namespace kestrel::bench {
// 两个可执行程序共用起止时钟；不用脚本启动开销或 QApplication 构造之后的时刻代替进程创建。
inline double processAgeMs()
{
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        return -1;
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = [](FILETIME t) { return (quint64(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return double(ticks(now) - ticks(created)) / 10000.0;
}

inline bool writeJson(const QString& path, const QJsonObject& value)
{
    QFile file(path);
    const auto bytes = QJsonDocument(value).toJson(QJsonDocument::Indented);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

// 排队回调只在首个主窗口 Paint 已经返回后运行，包含本轮事件队列延迟；不声称测到了显示器呈现。
class FirstFrame final : public QObject {
public:
    FirstFrame(QWidget& window, std::function<void(double)> finished)
        : QObject(&window), m_finished(std::move(finished))
    {
        window.installEventFilter(this);
    }
protected:
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (!m_queued && event->type() == QEvent::Paint) {
            m_queued = true;
            QTimer::singleShot(0, this, [this] { m_finished(processAgeMs()); });
        }
        return false;
    }
private:
    std::function<void(double)> m_finished;
    bool m_queued = false;
};
} // namespace kestrel::bench
