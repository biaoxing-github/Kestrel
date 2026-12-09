#pragma once

#include <QJsonObject>
#include <QObject>

namespace kestrel {
class Documents;

// 用户 JSONC 偏好；缺省值集中维护，保存成功后由 Documents 重新加载。
class Settings : public QObject {
    Q_OBJECT
public:
    explicit Settings(QObject* parent = nullptr);
    QJsonValue value(const QString& key) const;
    // 图形页复用唯一默认表；显式写成默认值仍算用户覆盖，查询不访问磁盘。
    QJsonValue defaultValue(const QString& key) const;
    bool isOverridden(const QString& key) const;
    // 设置文件加载错误保留原文；成功重载后清空，不混入未保存标签/待填值的错误。
    QString lastError() const { return m_lastError; }
    // 图形页打开时检查当前标签阻塞及最新磁盘设置；不改状态、不发信号、不写盘。
    QString writeError(const Documents& documents) const;
    // 单项图形设置写回；Undefined删除用户键，错误/清理警告由Documents::message显示。
    bool setValue(const QString& key, const QJsonValue& value, Documents& documents);
    // 首次在QApplication之前读取并固定本次倍率，后续调用可查询实际启动值。
    static int startupUiScale(QString* error);
    // 只看用户文件，不能把合并后的默认command误认为显式设置。
    bool hasLspCommand(const QString& language) const;

signals:
    void changed();

private:
    friend class Documents;
    QString reload();
    QJsonObject m_values;
    QString m_lastError;
};
} // namespace kestrel
