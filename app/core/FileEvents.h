#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QTimer>

namespace kestrel {
class CoreBridge;
class Workspace;
class Settings;
class Documents;
class Document;
class Git;

// 原生监听的唯一 UI 门面：合并目录集合、分配代号，消费者不接原始桥接信号。
class FileEvents : public QObject {
    Q_OBJECT
public:
    FileEvents(CoreBridge&, Workspace&, const Settings&, Documents&, Git&, QObject* parent = nullptr);
    ~FileEvents() override;
signals:
    void changed(const QJsonObject& batch);
private:
    void attach(Document* doc);
    void update();
    CoreBridge& m_bridge;
    Workspace& m_workspace;
    const Settings& m_settings;
    Documents& m_documents;
    Git& m_git;
    QTimer m_update;
    QByteArray m_last; // 相同监听集合不换代，正文/光标变化不会丢掉待送通知。
    quint64 m_gen = 0;
};
} // namespace kestrel
