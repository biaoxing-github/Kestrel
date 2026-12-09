#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>

class QWidget;

// cxx 运行时必须先于生成的桥接声明。
#include "rust/cxx.h"

#include "kestrel_bridge/bridge.h"

namespace kestrel {
class Session;
class Settings;
class Documents;
class SingleInstance;
class Tasks;
class Lsp;

// 工作区保存根目录、最近列表和文件排除缓存；标签状态由 Documents 保存。
class Workspace : public QObject {
    Q_OBJECT
public:
    explicit Workspace(Session& session, const Settings& settings, QObject* parent = nullptr);
    QString root() const { return m_root; }
    // 纯内存读取最近路径；不探测离线目录，也不改变顺序或持久化记录。
    QStringList recent() const;
    // 仅用户点击最近条目时删除失效记录；普通打开和启动恢复不清理。
    enum class SwitchSource { Folder, Recent };
    // 统一未保存确认和异步回收；结果与提示只由switchFinished交付一次。
    void switchTo(const QString& path, Documents& documents, QWidget* parent, SwitchSource source);
    // main注入真实窗口锁与后台回收；非窗口数据消费者也经switchTo切换。
    void bindWindows(SingleInstance&, Tasks&, Lsp&);
    // 项目锁已由main取得；初始MRU提交成功后才恢复根和显示首帧。
    void initialize(std::function<void(const QString&)> completed);
    enum class SwitchOutcome { Switched, Unchanged, ActivatedOther, Cancelled, Failed };
    // 文件树逐层查询相对路径；不读盘，也不在每次判断时重新编译规则。
    bool isExcluded(const QString& relPath, bool isDir) const;

signals:
    void rootChanged(const QString& root);
    void switchFinished(SwitchOutcome outcome, const QString& message);
    void recentChanged();

private:
    // 仅供统一切换入口提交根；目录无效时保留当前工作区且不发rootChanged。
    bool open(const QString& dir);
    rust::Box<Excludes> compileExcludes() const;
    Session& m_session;
    const Settings& m_settings; // 复用 main 创建的设置实例，变化后重建缓存。
    QString m_root;
    rust::Box<Excludes> m_excludes;
    SingleInstance* m_windows = nullptr;
    Tasks* m_tasks = nullptr;
    Lsp* m_lsp = nullptr;
    bool m_switching = false;
    quint64 touchRecent(const QString& root, std::function<void()> atCommit = {});
};
} // namespace kestrel
