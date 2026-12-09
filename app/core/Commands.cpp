#include "core/Commands.h"

#include <QAction>
#include <algorithm>

namespace kestrel {
Commands::Commands(QWidget* window)
{
    bindWindow(window);
}

void Commands::bindWindow(QWidget* window)
{
    if (m_window)
        for (auto* action : m_actions)
            m_window->removeAction(action);
    m_window = window;
    if (window)
        window->addActions(m_actions);
}

void Commands::applyOverrides(const QJsonObject& keys)
{
    m_overrides = keys;
    updateKeys();
}

void Commands::updateKeys()
{
    for (qsizetype i = 0; i < m_commands.size(); ++i) {
        auto& c = m_commands[i];
        c.key = m_overrides.contains(c.id)
                    ? QKeySequence::fromString(m_overrides.value(c.id).toString(), QKeySequence::PortableText)
                    : m_defaults[i];
        m_actions[i]->setShortcut(c.key);
    }
}

void Commands::add(Command c)
{
    Q_ASSERT(std::none_of(m_commands.begin(), m_commands.end(), [&](const Command& old) { return old.id == c.id; }));
    auto* action = new QAction(c.title, this);
    action->setObjectName(c.id);
    connect(action, &QAction::triggered, this, [this, id = c.id] { run(id); });
    m_defaults.append(c.key);
    m_commands.append(std::move(c));
    m_actions.append(action);
    updateKeys();
    if (m_window)
        m_window->addAction(action);
}

void Commands::run(const QString& id)
{
    for (const auto& c : std::as_const(m_commands)) {
        if (c.id == id) {
            c.run();
            return;
        }
    }
    qWarning().noquote() << "未注册命令：" << id;
}
} // namespace kestrel
