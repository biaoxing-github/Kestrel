#pragma once

#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QLabel;
class QLineEdit;
class QToolButton;

namespace kestrel {

// 浮在编辑区右上角的文件内查找 / 替换栏（U10，Ctrl+F / Ctrl+H）：
// 仅管理输入交互与计数显示，实际查找/替换经信号交给当前 EditorView。
class FindBar : public QWidget {
    Q_OBJECT

public:
    explicit FindBar(const Theme& theme, QWidget* parent);

    void openFind();
    void openReplace();
    void closeBar();
    void setMatchStatus(int current, int total);
    void reposition();
    void applyTheme(const Theme& theme);

    QString query() const;
    bool caseSensitive() const;
    bool wholeWord() const;
    bool regex() const;

signals:
    void queryChanged(const QString& text, bool caseSensitive, bool wholeWord, bool regex);
    void findNextRequested(bool backward);
    void replaceRequested(const QString& replacement);
    void replaceAllRequested(const QString& replacement);
    void closed();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void setReplaceVisible(bool visible);
    void emitQuery();

    Theme m_theme;
    QWidget* m_shadow;
    QToolButton* m_expandBtn;
    QLineEdit* m_findInput;
    QToolButton* m_caseBtn;
    QToolButton* m_wordBtn;
    QToolButton* m_regexBtn;
    QLabel* m_countLabel;
    QToolButton* m_prevBtn;
    QToolButton* m_nextBtn;
    QToolButton* m_closeBtn;

    QWidget* m_replaceRow;
    QLineEdit* m_replaceInput;
    QToolButton* m_replaceBtn;
    QToolButton* m_replaceAllBtn;
};

} // namespace kestrel
