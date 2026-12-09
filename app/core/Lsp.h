#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <functional>

namespace kestrel {
class CoreBridge;
class Workspace;
class Documents;
class Document;
class Settings;

// 文档同步、服务实例和UI结果的唯一门面；所有成员仅在UI线程访问。
class Lsp : public QObject {
    Q_OBJECT
public:
    enum class JavaCatalog { Immediate, AfterFirstFrame };
    Lsp(CoreBridge&, Workspace&, Documents&, Settings&, JavaCatalog = JavaCatalog::Immediate,
        QObject* parent = nullptr);
    ~Lsp() override;
    quint64 completion(Document*, int bytePosition);
    quint64 hover(Document*, int bytePosition);
    quint64 definition(Document*, int bytePosition);
    quint64 format(Document*);
    void cancel(quint64 request);
    void restart(Document*);
    void install(const QString& language);
    void refreshServers();
    void finishStartup();
    void closeSession(std::function<void()> completed);
    // 切换或退出的状态提交失败后，由协调者重新接续原项目。
    void resumeSession();
    // 配置结果是小对象；磁盘核对和对应根的重启由Rust处理。
    void setCmakeContexts(const QJsonArray& contexts);
    QJsonArray servers() const { return m_catalog; }
    bool applyEdits(Document*, int version, const QJsonArray& edits);

signals:
    void statusChanged(const QJsonObject& status);
    void diagnosticsChanged(const QString& path, Document* doc, const QJsonArray& diagnostics);
    void completionReady(quint64 req, Document*, int version, const QJsonObject& result);
    void hoverReady(quint64 req, Document*, int version, const QJsonObject& result);
    void definitionReady(quint64 req, Document*, int version, const QJsonArray& locations);
    void message(const QString& text);
    void installProgress(const QJsonObject& progress);
    void serversChanged(const QJsonArray& servers);

private:
    struct Synced {
        QString path, language, root;
        QStringList triggers;
        qint32 version = -1;
        quint64 server = 0;
        QMetaObject::Connection sync;
    };
    struct Pending {
        QPointer<Document> doc;
        qint32 version;
        QString kind;
    };
    void configure();
    QJsonObject configuration() const;
    void attach(Document*);
    void synchronize(Document*);
    void close(Document*);
    void flush(Document*);
    quint64 request(Document*, const QString& kind, const QJsonObject& params);
    void receive(quint64, const QJsonObject&);
    void clearDiagnostics(Document*);
    QString rootFor(const QString& path, const QString& language) const;
    CoreBridge& m_bridge;
    Workspace& m_workspace;
    Documents& m_documents;
    Settings& m_settings;
    QJsonObject m_config;
    QJsonArray m_catalog; // 只读快照；查询不会在UI线程启动Go/Java或做磁盘IO。
    QJsonArray m_cmakeContexts;
    QString m_workspaceRoot; // 只在工作区切换时换session；语言设置变化只回收受影响实例。
    QHash<Document*, Synced> m_synced;
    QHash<quint64, Pending> m_pending;
    QHash<QString, quint64> m_latest;
    QHash<QString, QJsonArray> m_diagnostics;
    QHash<QString, quint64> m_diagnosticServers;
    QHash<QString, quint64> m_servers;
    QHash<QString, QStringList> m_serverTriggers;
    QSet<QString> m_missing;
    quint64 m_session = 0, m_next = 1;
    bool m_waitingForCmakeContexts = false; // 新会话先接收Tasks上下文，再同步C/C++文档。
    bool m_deferJavaCatalog; // 首帧前仅略过自动清单探测，不阻止打开 Java 或显式安装。
    bool m_closed = false; // 回收期间文档/设置通知不能重新启动旧服务。
    // 有界格式化保存的内部完成状态不向界面引入第二套编辑应用。
    void finishFormat(quint64 request, bool success);
    quint64 m_waitingFormat = 0;
    bool m_formatFinished = false, m_formatSuccess = false;
};
} // namespace kestrel
