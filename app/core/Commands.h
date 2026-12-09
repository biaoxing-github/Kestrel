#pragma once

#include <QJsonObject>
#include <QKeySequence>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QWidget>
#include <functional>

class QAction;

namespace kestrel {
struct Command {
    QString id, title, group;
    QKeySequence key;
    std::function<void()> run;
};

// 菜单、快捷键、命令面板共享动作；all() 返回当前生效的快捷键。
class Commands : public QObject {
    Q_OBJECT
public:
    explicit Commands(QWidget* window);
    void bindWindow(QWidget* window);
    void applyOverrides(const QJsonObject& keys);
    void add(Command c);
    void run(const QString& id);
    const QList<Command>& all() const { return m_commands; }

private:
    void updateKeys();
    QPointer<QWidget> m_window;
    QList<Command> m_commands;
    QList<QKeySequence> m_defaults;
    QList<QAction*> m_actions;
    QJsonObject m_overrides;
};
} // namespace kestrel
