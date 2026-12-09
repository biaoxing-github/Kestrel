#include "shell/NotificationBar.h"

#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>

#include "theme/Icons.h"

namespace kestrel {

NotificationBar::NotificationBar(const Theme& theme, QWidget* parent)
    : QWidget(parent)
{
    setObjectName("NotificationBar");
    setAttribute(Qt::WA_StyledBackground);
    setFixedHeight(34);
    hide();

    m_icon = new QLabel(this);
    m_text = new QLabel(QStringLiteral("磁盘上的文件已更改"), this);
    m_text->setObjectName("NotificationText");

    m_reload = new QPushButton(QStringLiteral("重新加载"), this);
    m_reload->setObjectName("PrimaryButton");
    m_reload->setCursor(Qt::PointingHandCursor);
    m_reload->setFixedHeight(24);
    connect(m_reload, &QPushButton::clicked, this, [this] {
        hide();
        emit reloadRequested();
    });

    m_keep = new QPushButton(QStringLiteral("保留我的版本"), this);
    m_keep->setObjectName("GhostButton");
    m_keep->setCursor(Qt::PointingHandCursor);
    m_keep->setFixedHeight(24);
    connect(m_keep, &QPushButton::clicked, this, [this] {
        hide();
        emit keepMineRequested();
    });

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(14, 0, 12, 0);
    layout->setSpacing(8);
    layout->addWidget(m_icon);
    layout->addWidget(m_text, 1);
    layout->addWidget(m_reload);
    layout->addWidget(m_keep);

    applyTheme(theme);
}

void NotificationBar::showExternalChange(const QString& fileName)
{
    m_text->setText(fileName.isEmpty() ? QStringLiteral("磁盘上的文件已更改")
                                       : QStringLiteral("磁盘上的文件“%1”已更改").arg(fileName));
    show();
}

void NotificationBar::applyTheme(const Theme& theme)
{
    m_icon->setPixmap(icons::pixmap("triangle-alert", theme.color("status-modified"), 14));
}

namespace dialogs {

bool confirmLargeFile(QWidget* parent, const QString& path, qint64 bytes)
{
    const double mib = double(bytes) / (1024.0 * 1024.0);
    QMessageBox box(parent);
    box.setWindowTitle(QStringLiteral("打开大文件"));
    box.setIcon(QMessageBox::Warning);
    box.setText(
        QStringLiteral("文件“%1”大小为 %2 MiB（超过 50 MiB）。").arg(QFileInfo(path).fileName()).arg(mib, 0, 'f', 1));
    box.setInformativeText(QStringLiteral("继续打开将关闭语法高亮并以只读纯文本方式显示。"));
    QPushButton* openBtn = box.addButton(QStringLiteral("只读打开"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    box.setDefaultButton(openBtn);
    box.exec();
    return box.clickedButton() == openBtn;
}

UnsavedChoice confirmCloseUnsaved(QWidget* parent, const QString& fileName)
{
    QMessageBox box(parent);
    box.setWindowTitle(QStringLiteral("保存更改"));
    box.setIcon(QMessageBox::Question);
    box.setText(QStringLiteral("文件“%1”有未保存的修改，是否保存？").arg(fileName));
    QPushButton* saveBtn = box.addButton(QStringLiteral("保存"), QMessageBox::AcceptRole);
    QPushButton* discardBtn = box.addButton(QStringLiteral("不保存"), QMessageBox::DestructiveRole);
    box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    box.setDefaultButton(saveBtn);
    box.exec();
    if (box.clickedButton() == saveBtn)
        return UnsavedChoice::Save;
    if (box.clickedButton() == discardBtn)
        return UnsavedChoice::Discard;
    return UnsavedChoice::Cancel;
}

} // namespace dialogs
} // namespace kestrel
