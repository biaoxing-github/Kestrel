#pragma once

#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QPushButton;

namespace kestrel {

// 24px 底部极简状态栏（U8）：
// 左侧显示 Git 分支 / ahead-behind / +N −M（或 —）与状态/错误消息；
// 右侧显示 行列 · 编码（含 BOM）· 换行符（可点击转换）· 语言 · 只读标记。
class StatusBar : public QWidget {
    Q_OBJECT

public:
    explicit StatusBar(const Theme& theme, QWidget* parent = nullptr);

    void showMessage(const QString& text);
    QString message() const;
    void setGitStatus(const QJsonObject& status);
    void clearGitStatus();
    void setDiagnosticCounts(int errors, int warnings);
    void setLspStatus(const QJsonObject& status);
    void setLspInstallProgress(const QJsonObject& progress);
    QString lspStatusText() const;
    void setTaskStatus(const QString& text, const QString& tone, const QString& tooltip);
    void clearTaskStatus();
    QString taskStatusText() const;
    QString problemsText() const;
    void setCursorPosition(int line, int column);
    void setDocumentInfo(const QString& encoding, bool bom, const QString& eol, const QString& language, bool readOnly);
    void clearDocumentInfo();
    void applyTheme(const Theme& theme);

signals:
    // 参数为 "LF" 或 "CRLF"，由上层调用 editor.eolToLf / editor.eolToCrlf
    void eolChangeRequested(const QString& eol);
    void gitClicked();
    void problemsClicked();
    void lspStatusClicked();
    void taskStatusClicked();

private:
    void showEolMenu();
    void refreshLspDot();
    void refreshTaskDot();

    Theme m_theme;
    QWidget* m_gitGroup;
    QPushButton* m_gitBranch;
    QLabel* m_gitAdded;
    QLabel* m_gitDeleted;
    QLabel* m_gitDash;
    QLabel* m_gitSep;
    QPushButton* m_problemsBtn;
    QLabel* m_problemsSep;
    QLabel* m_message;
    QWidget* m_lspGroup;
    QWidget* m_lspDot;
    QPushButton* m_lspBtn;
    QLabel* m_lspSep;
    QWidget* m_taskGroup;
    QWidget* m_taskDot;
    QPushButton* m_taskBtn;
    QLabel* m_taskSep;
    QWidget* m_docGroup;
    QLabel* m_cursor;
    QLabel* m_encoding;
    QPushButton* m_eol;
    QLabel* m_language;
    QLabel* m_readOnly;
    QString m_currentEol;
    QString m_lspState;
    QString m_taskTone;
    QSet<QString> m_installingLanguages;
    int m_diagErrors = 0;
    int m_diagWarnings = 0;
};

} // namespace kestrel
