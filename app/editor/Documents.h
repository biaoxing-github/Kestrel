#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QTimer>
#include <QWidget>
#include <memory>

namespace kestrel {
class Document;
class Settings;
class Session;
class ThemeManager;
class Workspace;
class BackupStore;

// 文件生命周期、标签顺序和磁盘监听集中在此；界面只负责展示与确认。
class Documents : public QObject {
    Q_OBJECT
public:
    explicit Documents(ThemeManager& themes, Settings& settings, Workspace& workspace, Session& session,
                       QObject* parent = nullptr);
    // 正常存储目录注入；原构造入口保持使用 AppLocalDataLocation/backup。
    Documents(ThemeManager& themes, Settings& settings, Workspace& workspace, Session& session, QString backupDirectory,
              QObject* parent = nullptr);
    ~Documents() override;
    enum class Mode { Normal, ForceReadOnly };
    Document* open(const QString& path, Mode mode = Mode::Normal);
    Document* openAt(const QString& path, int line, int byteColumn, int byteLength);
    bool save(Document* doc);
    bool saveAs(Document* doc, const QString& path);
    // 工作区切换及退出共用；“不保存”重载磁盘内容，仅关闭已删除的文档。
    bool confirmModified(QWidget* parent);
    void close(Document* doc);
    void reload(Document* doc);
    void keepMine(Document* doc);
    void restoreSession();
    // 冻结旧会话的防抖写入并排空备份；新根提交后restoreSession恢复正常记录。
    void prepareWorkspaceChange();
    // FileEvents 已过滤代号；目录改名按路径段前缀保留现有文档状态。
    void consumeFileChanges(const QJsonObject& batch);
    Document* current() const { return m_current; }
    void setCurrent(Document* doc);
    QList<Document*> all() const { return m_docs; }
    void move(int from, int to);

signals:
    // 保存入口允许Lsp在正常配置开启时有界等待格式化；无人订阅时保持原保存契约。
    void saving(Document* doc, bool* accepted);
    void saved(Document* doc);
    void opened(Document* doc, int index);
    void closed(Document* doc);
    void currentChanged(Document* doc);
    void largeFile(const QString& path, qint64 bytes);
    void message(const QString& text);

private:
    friend class Settings;
    // 设置写回前统一检查全部标签，包括未激活的恢复/外改冲突标签。
    QString settingsWriteError(const QString& path) const;
    // 返回标签重载错误，供已落盘的设置写回准确报告结果；公开reload入口保持不变。
    QString reloadError(Document* doc);
    Document* create(const QString& path);
    bool load(Document* doc, Mode mode, bool useBackup = true, QString* error = nullptr);
    bool backupEligible(Document* doc);
    void scheduleBackup(Document* doc);
    void writeBackup(Document* doc);
    void discardBackup(Document* doc);
    void diskChanged(Document* doc, const QJsonArray& changes, bool rescan);
    void saveSession();
    ThemeManager& m_themes;
    Settings& m_settings;
    Workspace& m_workspace;
    Session& m_session;
    BackupStore* m_backups; // QObject 子对象；正文取自 Document，写/删排队到同一个工作者。
    std::unique_ptr<QWidget> m_parking;
    QList<Document*> m_docs;
    Document* m_current = nullptr;
    quint64 m_nextId = 1;
    QTimer m_checkpoint;
    QString m_sessionRoot;
    bool m_restoring = false;
    bool m_sessionActive = false; // 启动恢复之前不能把旧会话覆盖成空标签。
};
} // namespace kestrel
