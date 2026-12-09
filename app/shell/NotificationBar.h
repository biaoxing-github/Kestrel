#pragma once

#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QPushButton;

namespace kestrel {

// 位于编辑区顶部的外部修改提示条（U11）：“磁盘上的文件已更改：重新加载 / 保留我的版本”。
class NotificationBar : public QWidget {
    Q_OBJECT

public:
    explicit NotificationBar(const Theme& theme, QWidget* parent = nullptr);

    void showExternalChange(const QString& fileName);
    void applyTheme(const Theme& theme);

signals:
    void reloadRequested();
    void keepMineRequested();

private:
    QLabel* m_icon;
    QLabel* m_text;
    QPushButton* m_reload;
    QPushButton* m_keep;
};

namespace dialogs {

enum class UnsavedChoice { Save, Discard, Cancel };

// 超过 50 MiB 的大文件确认框：返回 true 表示用户同意以只读纯文本打开。
bool confirmLargeFile(QWidget* parent, const QString& path, qint64 bytes);

// 关闭单个未保存标签时的确认框（保存 / 不保存 / 取消）。
UnsavedChoice confirmCloseUnsaved(QWidget* parent, const QString& fileName);

} // namespace dialogs
} // namespace kestrel
