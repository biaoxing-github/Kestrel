#pragma once

#include <QHash>
#include <QList>
#include <QPointer>
#include <QString>
#include <QWidget>

#include "theme/Theme.h"

class QCheckBox;
class QComboBox;
class QJsonValue;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QSpinBox;
class QToolButton;

namespace kestrel {

class Documents;
class Settings;
class ThemeManager;

// 主窗口内图形设置浮层卡片（4.9）：
// - 与 CommandPalette 共用覆盖层 + 居中圆角卡片 + PopoverShadow 9-slice 阴影，不侵入 Documents 标签体系
// - 覆盖常用顶层标量键与主题；改动即时写回，恢复默认删除对应用户键
// - 设置文件有语法/加载错误或写回失败时在顶部原样展示错误并锁定 JSON 控件为只读，主题仍可切换
class SettingsOverlay : public QWidget {
    Q_OBJECT

public:
    SettingsOverlay(Settings& settings, Documents& documents, ThemeManager& themes, const Theme& theme,
                    QWidget* parent = nullptr);

    void open();
    void closeOverlay();
    bool isOpen() const { return isVisible(); }

    void applyTheme(const Theme& theme);
    void syncFromSettings();

signals:
    void closed();
    void openJsonRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool focusNextPrevChild(bool next) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    struct ScalarRow {
        QWidget* indicator = nullptr;
        QWidget* control = nullptr;
        QToolButton* resetBtn = nullptr;
    };

    void buildUi();
    void rebuildThemeOptions();
    void rebuildScaleOptions(int currentScale);
    void repositionCard();
    void updateIcons();
    void updateBannerAndReadOnly();
    void updateRowOverrideState(const QString& key, bool readOnly);
    void writeScalar(const QString& key, const QJsonValue& value);

    Settings& m_settings;
    Documents& m_documents;
    ThemeManager& m_themes;
    Theme m_theme;

    QWidget* m_card = nullptr;
    QPushButton* m_jsonBtn = nullptr;
    QToolButton* m_closeBtn = nullptr;

    QWidget* m_errorBanner = nullptr;
    QLabel* m_errorIcon = nullptr;
    QLabel* m_errorText = nullptr;
    QPushButton* m_bannerJsonBtn = nullptr;

    QWidget* m_restartBanner = nullptr;
    QLabel* m_restartText = nullptr;

    QScrollArea* m_scroll = nullptr;
    QComboBox* m_themeCombo = nullptr;
    QComboBox* m_scaleCombo = nullptr;
    QLineEdit* m_fontFamilyEdit = nullptr;
    QSpinBox* m_fontSizeSpin = nullptr;
    QSpinBox* m_tabSizeSpin = nullptr;
    QCheckBox* m_insertSpacesCheck = nullptr;
    QCheckBox* m_wordWrapCheck = nullptr;
    QCheckBox* m_formatOnSaveCheck = nullptr;
    QLineEdit* m_terminalShellEdit = nullptr;
    QSpinBox* m_largeFileSpin = nullptr;

    QHash<QString, ScalarRow> m_rows;
    QList<QWidget*> m_focusOrder;
    QPointer<QWidget> m_previousFocus;
    QString m_writeError;
    bool m_syncing = false;
};

} // namespace kestrel
