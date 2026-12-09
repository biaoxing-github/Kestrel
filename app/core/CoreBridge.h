#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QStringList>
#include <QStringView>

// 完整的 cxx 运行时类型（含 rust::Error）放在生成头之前；空行隔开，防止 clang-format 重排。
#include "rust/cxx.h"

#include "kestrel_bridge/bridge.h"

namespace kestrel {
class Settings;
// 显式资源供离线安装场景复用正常入口；main沿用内置清单。
struct LspInstallResources { QString serversDir; QByteArray manifestJson; };

// 完整排序结果留在Rust；Qt只持元数据及有界页，所有身份必须一起校验。
struct FuzzySnapshotData {
    quint64 session, gen, snapshot;
    quint32 total;
    QString query;
    bool done;
    QString error;
};
struct FuzzyRowData {
    QString id;
    FuzzyKind kind;
    QString title, path;
    QList<int> positions; // 原title的UTF-16下标。
};
struct FuzzyPageData {
    quint64 session, gen, snapshot, request;
    quint32 start, total;
    bool stale;
    QList<FuzzyRowData> rows;
};
struct FuzzyLocationData {
    quint64 session, gen, snapshot, request;
    bool stale, found;
    quint32 row; // 仅found且非stale时有效。
};

// 持有 Rust 核心，并把 Rust 事件转成 Qt 信号。各面板只连接信号，不直接解析事件。
// 约定：Core 析构前，Rust 侧所有会调用 Waker 的后台线程必须已经结束。
class CoreBridge : public QObject {
    Q_OBJECT

public:
    explicit CoreBridge(const QString& logDir, const Settings& settings, QObject* parent = nullptr);
    CoreBridge(const QString& logDir, const Settings& settings, const LspInstallResources&, QObject* parent = nullptr);
    CoreBridge(const QString& logDir, const Settings& settings, const QString& instanceIdentity, QObject* parent = nullptr);
    QString logDirectory() const { return m_logDirectory; }
    QString instanceKey() const { return m_instanceKey; }

    const Core& core() const { return *m_core; }
    void drainEvents();
    quint64 startSearch(const QString& root, const QString& query, const QJsonObject& options);
    quint64 listFiles(const QString& root);
    // 空root仅匹配显式条目；gen仅在新查询或显式源变化时增长。
    quint64 openFuzzy(const QString& root);
    quint64 queryFuzzy(quint64 session, const QString& query, const QJsonArray& entries);
    void closeFuzzy(quint64 session);
    // 只入队；count在Rust结果产生侧限制到128，回复经fuzzyRows/fuzzyLocated。
    quint64 requestFuzzyRows(quint64 session, quint64 gen, quint64 snapshot, quint32 start, quint32 count = 128);
    quint64 locateFuzzyItem(quint64 session, quint64 gen, quint64 snapshot, const QString& id);
    // 补全浮层的同步薄适配，仍调用同一Rust算法；不供命令面板逐条使用。
    static int fuzzyScore(QStringView pattern, QStringView text, QList<int>* positions = nullptr);

signals:
    void coreError(const QString& source, const QString& message);
    void selfTestEvent(quint64 seq);
    void termDirty(quint64 id);
    void termExit(quint64 id, const QJsonValue& code);
    void searchHits(quint64 gen, const QJsonArray& files);
    void searchDone(quint64 gen, const QJsonObject& stats);
    void fileList(quint64 gen, const QStringList& paths, bool done);
    void fuzzySnapshot(const FuzzySnapshotData& snapshot);
    void fuzzyRows(const FuzzyPageData& page);
    void fuzzyLocated(const FuzzyLocationData& location);
    void fileChanges(quint64 gen, const QJsonObject& batch);
    void gitStatus(quint64 gen, const QJsonObject& status);
    void gitDiff(quint64 gen, const QJsonObject& diff);
    void gitOpDone(quint64 operation, const QJsonObject& result);
    void lspStatus(quint64 session, const QJsonObject& status);
    void diagnostics(quint64 session, const QJsonObject& diagnostics);
    void lspResponse(quint64 request, const QJsonObject& response);
    void lspInstallProgress(quint64 session, const QJsonObject& progress);
    void lspServers(quint64 session, const QJsonObject& servers);
    void tasksListed(quint64 session, const QJsonObject& list);
    void taskStateChanged(quint64 session, const QJsonObject& state);
    void tasksClosed(quint64 session);
    void lspSessionClosed(quint64 session);

private:
    friend class TerminalView; // 终端复用已注入的同一Settings，不另建实例或暴露设置服务定位接口。
    rust::Box<Core> m_core;
    const Settings* m_settings;
    QString m_logDirectory, m_instanceKey;
    quint64 m_nextGen = 1;
    quint64 m_fuzzySession = 0; // 关闭立即作废，已排队的旧快照也不能再发出。
    quint64 m_fuzzyGen = 0;
    quint64 m_fuzzySnapshot = 0;
};

} // namespace kestrel

Q_DECLARE_METATYPE(kestrel::FuzzySnapshotData)
Q_DECLARE_METATYPE(kestrel::FuzzyPageData)
Q_DECLARE_METATYPE(kestrel::FuzzyLocationData)
