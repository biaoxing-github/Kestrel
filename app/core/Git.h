#pragma once
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <optional>

namespace kestrel {
class CoreBridge;
class Workspace;
class Documents;
class Document;

// Git 是工作区请求代号及 HEAD/缓冲区差异的唯一主人，界面消费已过滤快照。
class Git : public QObject {
    Q_OBJECT
public:
    explicit Git(CoreBridge& bridge, Workspace& workspace, Documents& documents, QObject* parent = nullptr);
    ~Git() override;
    // 只把启动时首次仓库探测留到主窗口显示后；切换项目仍立即探测。
    void deferStartupScan();
    void finishStartupScan();
    QString root() const { return m_root; }
    QJsonObject status() const { return m_status; }
    bool busy() const { return m_operation != 0; }
    quint64 refresh();
    quint64 stage(const QStringList& paths, bool staged);
    quint64 commit(const QString& message);
    // ignored 与元数据过滤只由 Rust 做；这里仅判断批次是否影响当前仓库。
    void consumeFileChanges(const QJsonObject& batch);
signals:
    // 只有净统计需要第二条 Git 命令时，先发布同代的分支和文件。
    void statusPreview(quint64 gen, const QJsonObject& status);
    void statusChanged(quint64 gen, const QJsonObject& status);
    void diffChanged(quint64 gen, const QJsonObject& diff);
    void operationFinished(quint64 operation, const QJsonObject& result);
    void busyChanged(bool busy);
    void message(const QString& text);

private:
    void open(const QString& workspace);
    void attach(Document* doc);
    void requestDiff();
    void submitDiff(Document* doc, qint32 version);
    void detachDiff();
    bool prepareDiff();
    QJsonObject diffIdentity() const; // 当前status与当前标签的共同基准身份，status/正文提交共用。
    void invalidateDiff();
    quint64 requestStatus(bool echoCheck);
    void beginOperation();
    bool canWrite();
    // 无值时正常探测；有值时保存首窗显示前收到的项目根。
    std::optional<QString> m_startupRoot;
    CoreBridge& m_bridge;
    Documents& m_documents;
    // status 仍为 200 ms；正文版本防抖属于 Document，Git/LSP 共用。
    QTimer m_refreshTimer;
    QMetaObject::Connection m_syncConnection;
    QString m_root, m_gitDir, m_commonDir, m_diffPath, m_diffEncoding;
    QJsonObject m_status;
    QPointer<Document> m_diffDoc;
    quint64 m_next = 1, m_repo = 0, m_statusGen = 0, m_diffGen = 0, m_operation = 0;
    quint64 m_contextGen = 0;
    qint32 m_diffVersion = -1;
    bool m_statusReady = false; // 状态读取失败时保留面板快照，但暂停基准计算。
    // 当前文档的基准相关 status 摘要，非当前路径变化不重复请求 diff。
    QJsonObject m_diffIdentity;
    // 写操作回声抑制持续到操作后状态返回；新操作会重置该状态代号。
    quint64 m_operationStatusGen = 0;
    bool m_operationWindow = false;
    // 工作区/rescan 必须保留；纯元数据批次合并时，强制读取优先于指纹核对。
    bool m_pendingFullRefresh = false, m_pendingEchoCheck = true;
};
} // namespace kestrel
