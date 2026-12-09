#pragma once

#include <QString>
#include <QStringList>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QProgressBar;
class QPushButton;
class QToolButton;

namespace kestrel {

// 浮在编辑区右下角的非模态 LSP 安装提示卡片（4.17 界面）：
// - 参考 VS Code notificationsToasts 与 vscode-go 缺工具提示的设计（只读设计，未拷贝代码）：
//   支持缺失可安装、缺前置环境、显式命令缺失、安装进度与安装失败五种展示形态
// - 作为 m_editorHost 子控件 + 鼠标透传 9-slice 软阴影层（同 FindBar），全控件 Qt::NoFocus，
//   不抢占编辑器焦点，且 Z 序天然低于独立顶层窗口 CompletionPopup / HoverPopup
class LspInstallToast : public QWidget {
    Q_OBJECT

public:
    enum class Mode {
        Hidden,
        MissingInstallable,
        MissingPrerequisite,
        MissingExplicit,
        Installing,
        Failed,
    };

    explicit LspInstallToast(const Theme& theme, QWidget* parent);

    void showMissing(const QString& language, const QString& serverName, bool installable,
                     const QString& missingPrerequisite, const QString& detailMessage,
                     const QStringList& sharedLanguages = {});
    // totalBytes < 0 表示总大小未知，界面改为显示已下载大小与不确定进度条
    void showInstalling(const QString& language, const QString& serverName, const QString& phase,
                        quint64 downloadedBytes, qint64 totalBytes, const QString& detailMessage,
                        const QStringList& sharedLanguages = {});
    void showFailed(const QString& language, const QString& serverName, const QString& errorMessage,
                    const QStringList& sharedLanguages = {});
    void dismiss();
    void reposition();
    void applyTheme(const Theme& theme);

    Mode mode() const { return m_mode; }
    QString language() const { return m_language; }
    QStringList languages() const { return m_languages; }
    bool coversLanguage(const QString& language) const
    {
        return m_language == language || m_languages.contains(language);
    }
    QString serverName() const { return m_serverName; }
    QString titleText() const;
    QString bodyText() const;

    QPushButton* installButton() const { return m_installBtn; }
    QPushButton* specifyPathButton() const { return m_specifyPathBtn; }
    QPushButton* dismissForeverButton() const { return m_dismissForeverBtn; }
    QPushButton* retryButton() const { return m_retryBtn; }
    QPushButton* viewLogButton() const { return m_viewLogBtn; }
    QToolButton* closeButton() const { return m_closeBtn; }

    static QString formatBytes(quint64 bytes);
    static QString languageDisplayName(const QString& language);
    static QString languagesDisplayName(const QStringList& languages);

signals:
    void installRequested(const QString& language);
    void specifyPathRequested(const QString& language);
    void dismissForeverRequested(const QString& language);
    void retryRequested(const QString& language);
    void viewLogRequested(const QString& language);
    void closedByUser(const QString& language);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void updateVisuals();
    void refreshDotColor();
    void present();

    Theme m_theme;
    Mode m_mode = Mode::Hidden;
    QString m_language;
    QStringList m_languages;
    QString m_serverName;

    QWidget* m_shadow = nullptr;
    QWidget* m_dot = nullptr;
    QLabel* m_title = nullptr;
    QLabel* m_metric = nullptr;
    QToolButton* m_closeBtn = nullptr;
    QLabel* m_body = nullptr;
    QProgressBar* m_progress = nullptr;
    QWidget* m_actionsRow = nullptr;
    QPushButton* m_installBtn = nullptr;
    QPushButton* m_specifyPathBtn = nullptr;
    QPushButton* m_dismissForeverBtn = nullptr;
    QPushButton* m_retryBtn = nullptr;
    QPushButton* m_viewLogBtn = nullptr;
};

} // namespace kestrel
