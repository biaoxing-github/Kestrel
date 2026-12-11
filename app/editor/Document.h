#pragma once

#include <QDateTime>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include "core/BackupStore.h"

class QWidget;

namespace kestrel {
struct Core;
class EditorView;
class Documents;
struct Theme;

// 文档元数据唯一所有者；Scintilla 拥有编辑正文，未激活的恢复标签不读文件。
class Document : public QObject {
    Q_OBJECT
public:
    ~Document() override;
    quint64 id() const { return m_id; }
    QString path() const { return m_path; }
    EditorView* view() const;
    bool isModified() const;
    bool isLoaded() const { return m_loaded; }
    bool isReadOnly() const;
    bool isDeleted() const { return m_deleted; }
    QString encoding() const { return m_encoding; }
    bool bom() const { return m_bom; }
    QString eol() const;
    QString languageName() const;
    // Git/LSP 共用镜像和防抖时钟；首个消费者初始化，最后一个释放。
    qint32 textVersion() const { return m_textVersion; }
    QByteArray snapshotUtf8();
    void retainTextMirror(const Core& core);
    void releaseTextMirror();
    bool flushTextSync();

signals:
    void modifiedChanged(bool modified);
    void cursorMoved(int line, int column);
    void externalChange();
    void stateChanged();
    void textChanged(qint32 version);
    void textSyncReady(qint32 version);

private:
    friend class Documents;
    Document(quint64 id, QString path, const Theme& theme, QWidget* parking, Documents* owner);
    QString load(bool forceReadOnly);
    QString write(const QString& path);
    void rememberDisk();
    // 装入快照不恢复旧撤销史；恢复正文即使为空也必须保持 dirty。
    void restore(const BackupSnapshot& snapshot);
    // 大文件纯文本跳过逐字节样式缓冲；阈值切换会在重新装入正文时恢复。
    void installText(QByteArrayView data, bool readOnly, bool recovered, bool withoutStyles);
    quint64 m_id;
    QString m_path;
    QPointer<EditorView> m_view;
    QString m_encoding;
    QString m_saveWarning; // 保存已提交后的清理警告，由Documents与成功消息合并，避免随后被覆盖。
    bool m_bom = false;
    bool m_deleted = false;
    bool m_loaded = false;
    bool m_forceReadOnly = false;
    bool m_externalChangePending = false; // 用户处理冲突前，文件/目录重复事件只提示一次。
    QDateTime m_savedMtime;
    qint64 m_savedSize = -1;
    int m_restoreCursor = 0;
    int m_restoreLine = 0;
    int m_cursorLine = -1, m_cursorColumn = -1;
    QTimer m_textTimer;
    const Core* m_textCore = nullptr;
    int m_textConsumers = 0;
    qint32 m_textVersion = 0;
    bool m_loading = false;
    // 备份身份跨重启稳定；待恢复标签未加载时也参与未保存确认。
    QString m_backupId, m_backupWorkspace;
    std::optional<BackupMeta> m_recovery;
    QTimer m_backupDelay, m_backupLimit;
    bool m_backupTooLarge = false;
};
} // namespace kestrel
