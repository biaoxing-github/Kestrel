#include "shell/SettingsOverlay.h"

#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonValue>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStyle>
#include <QStyleOptionSpinBox>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <array>
#include <functional>
#include <limits>

#include "core/Settings.h"
#include "editor/Documents.h"
#include "shell/PopoverShadow.h"
#include "theme/Icons.h"
#include "theme/ThemeManager.h"

namespace kestrel {

namespace {

constexpr int kCardRadius = 10;

// 带主题色下拉箭头的组合框；仅在获焦时响应滚轮，避免滚动页面时误改值或切换主题。
class SettingsComboBox : public QComboBox {
public:
    explicit SettingsComboBox(const Theme& theme, QWidget* parent = nullptr)
        : QComboBox(parent)
        , m_theme(theme)
    {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
    }

protected:
    void wheelEvent(QWheelEvent* event) override
    {
        if (!hasFocus()) {
            event->ignore();
            return;
        }
        QComboBox::wheelEvent(event);
    }

    void paintEvent(QPaintEvent* event) override
    {
        QComboBox::paintEvent(event);
        QPainter p(this);
        const QColor fg = m_theme.color(isEnabled() ? "icon-secondary" : "fg-muted");
        const QPixmap pm = icons::pixmap(QStringLiteral("chevron-down"), fg, 12);
        const int x = width() - 20;
        const int y = (height() - 12) / 2;
        p.drawPixmap(x, y, pm);
    }

private:
    const Theme& m_theme;
};

// 步进点击/上下键即时提交，手动键入仅在实际编辑后由 editingFinished 写回；未获焦时忽略滚轮。
class SettingsSpinBox : public QSpinBox {
public:
    SettingsSpinBox(const Theme& theme, std::function<void(int)> onStep, QWidget* parent = nullptr)
        : QSpinBox(parent)
        , m_theme(theme)
        , m_onStep(std::move(onStep))
    {
        setFocusPolicy(Qt::StrongFocus);
        connect(lineEdit(), &QLineEdit::textEdited, this, [this] { m_userEdited = true; });
    }

    void resetEdited() { m_userEdited = false; }

    bool consumeEdited()
    {
        const bool edited = m_userEdited;
        m_userEdited = false;
        return edited;
    }

    void stepBy(int steps) override
    {
        const int before = value();
        QSpinBox::stepBy(steps);
        m_userEdited = false;
        if (value() != before && m_onStep)
            m_onStep(value());
    }

protected:
    void wheelEvent(QWheelEvent* event) override
    {
        if (!hasFocus()) {
            event->ignore();
            return;
        }
        QSpinBox::wheelEvent(event);
    }

    void paintEvent(QPaintEvent* event) override
    {
        QSpinBox::paintEvent(event);
        QStyleOptionSpinBox opt;
        initStyleOption(&opt);
        const QRect upRect = style()->subControlRect(QStyle::CC_SpinBox, &opt, QStyle::SC_SpinBoxUp, this);
        const QRect downRect = style()->subControlRect(QStyle::CC_SpinBox, &opt, QStyle::SC_SpinBoxDown, this);
        const QColor fg = m_theme.color(isEnabled() ? "icon-secondary" : "fg-muted");
        const QPixmap upPm = icons::pixmap(QStringLiteral("chevron-up"), fg, 9);
        const QPixmap downPm = icons::pixmap(QStringLiteral("chevron-down"), fg, 9);
        QPainter p(this);
        p.drawPixmap(upRect.center().x() - 4, upRect.center().y() - 4, upPm);
        p.drawPixmap(downRect.center().x() - 4, downRect.center().y() - 4, downPm);
    }

private:
    const Theme& m_theme;
    std::function<void(int)> m_onStep;
    bool m_userEdited = false;
};

// shadcn 风格开关控件（继承 QCheckBox，原生支持键盘 Tab/Space 焦点、isChecked 与 click）。
class SettingsToggle : public QCheckBox {
public:
    explicit SettingsToggle(const Theme& theme, QWidget* parent = nullptr)
        : QCheckBox(parent)
        , m_theme(theme)
    {
        setCursor(Qt::PointingHandCursor);
        setFixedSize(36, 20);
    }

    QSize sizeHint() const override { return {36, 20}; }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        if (!isEnabled())
            p.setOpacity(0.45);

        const QRectF track(1.0, 1.0, width() - 2.0, height() - 2.0);
        const qreal radius = track.height() / 2.0;
        const bool on = isChecked();

        p.setPen(hasFocus() ? QPen(m_theme.color("border-focused"), 1.5)
                            : (on ? Qt::NoPen : QPen(m_theme.color("border-strong"), 1.0)));
        p.setBrush(on ? m_theme.color("accent-bg") : m_theme.color("bg-subtle"));
        p.drawRoundedRect(track, radius, radius);

        const qreal thumbD = 14.0;
        const qreal thumbX = on ? (track.right() - thumbD - 2.0) : (track.left() + 2.0);
        const qreal thumbY = track.top() + (track.height() - thumbD) / 2.0;
        p.setPen(Qt::NoPen);
        p.setBrush(on ? m_theme.color("accent-fg") : m_theme.color("fg-muted"));
        p.drawEllipse(QRectF(thumbX, thumbY, thumbD, thumbD));
    }

private:
    const Theme& m_theme;
};

void repolish(QWidget& widget)
{
    widget.style()->unpolish(&widget);
    widget.style()->polish(&widget);
    widget.update();
}

} // namespace

SettingsOverlay::SettingsOverlay(Settings& settings, Documents& documents, ThemeManager& themes, const Theme& theme,
                                 QWidget* parent)
    : QWidget(parent)
    , m_settings(settings)
    , m_documents(documents)
    , m_themes(themes)
    , m_theme(theme)
{
    Q_ASSERT(parent);
    setObjectName(QStringLiteral("SettingsOverlay"));
    hide();

    buildUi();

    connect(&m_settings, &Settings::changed, this, [this] {
        if (m_settings.lastError().isEmpty())
            m_writeError.clear();
        syncFromSettings();
    });

    parent->installEventFilter(this);

    applyTheme(theme);
    syncFromSettings();
}

void SettingsOverlay::buildUi()
{
    m_card = new QWidget(this);
    m_card->setObjectName(QStringLiteral("SettingsCard"));
    m_card->setAttribute(Qt::WA_StyledBackground);

    auto* cardLayout = new QVBoxLayout(m_card);
    // 预留 1px 边距，保证内部区块背景不盖住 #SettingsCard 的 1px 外框
    cardLayout->setContentsMargins(1, 1, 1, 1);
    cardLayout->setSpacing(0);

    // 顶部固定标题栏：标题 + “在 JSON 中编辑” + 关闭按钮
    auto* header = new QWidget(m_card);
    header->setObjectName(QStringLiteral("SettingsHeader"));
    header->setAttribute(Qt::WA_StyledBackground);
    auto* headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(18, 12, 14, 12);
    headerLayout->setSpacing(8);

    auto* titleLbl = new QLabel(QStringLiteral("设置"), header);
    titleLbl->setObjectName(QStringLiteral("SettingsTitle"));

    m_jsonBtn = new QPushButton(QStringLiteral("在 JSON 中编辑"), header);
    m_jsonBtn->setObjectName(QStringLiteral("SettingsJsonBtn"));
    m_jsonBtn->setCursor(Qt::PointingHandCursor);
    m_jsonBtn->setFocusPolicy(Qt::StrongFocus);
    m_jsonBtn->setIconSize({12, 12});
    connect(m_jsonBtn, &QPushButton::clicked, this, [this] {
        closeOverlay();
        emit openJsonRequested();
    });

    m_closeBtn = new QToolButton(header);
    m_closeBtn->setObjectName(QStringLiteral("SettingsCloseBtn"));
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setFocusPolicy(Qt::StrongFocus);
    m_closeBtn->setFixedSize(26, 26);
    m_closeBtn->setIconSize({12, 12});
    m_closeBtn->setToolTip(QStringLiteral("关闭（Esc）"));
    connect(m_closeBtn, &QToolButton::clicked, this, &SettingsOverlay::closeOverlay);

    headerLayout->addWidget(titleLbl);
    headerLayout->addStretch();
    headerLayout->addWidget(m_jsonBtn);
    headerLayout->addWidget(m_closeBtn);
    cardLayout->addWidget(header);

    // 顶部固定错误提示条（滚动区之外，原样显示错误并给出 JSON 入口）
    m_errorBanner = new QWidget(m_card);
    m_errorBanner->setObjectName(QStringLiteral("SettingsErrorBanner"));
    m_errorBanner->setAttribute(Qt::WA_StyledBackground);
    m_errorBanner->hide();
    auto* errLayout = new QHBoxLayout(m_errorBanner);
    errLayout->setContentsMargins(16, 10, 14, 10);
    errLayout->setSpacing(10);

    m_errorIcon = new QLabel(m_errorBanner);
    m_errorIcon->setFixedSize(16, 16);
    m_errorIcon->setAlignment(Qt::AlignTop | Qt::AlignHCenter);

    m_errorText = new QLabel(m_errorBanner);
    m_errorText->setObjectName(QStringLiteral("SettingsErrorText"));
    m_errorText->setWordWrap(true);
    m_errorText->setTextInteractionFlags(Qt::TextSelectableByMouse);

    m_bannerJsonBtn = new QPushButton(QStringLiteral("在 JSON 中编辑"), m_errorBanner);
    m_bannerJsonBtn->setObjectName(QStringLiteral("SettingsBannerJsonBtn"));
    m_bannerJsonBtn->setCursor(Qt::PointingHandCursor);
    m_bannerJsonBtn->setFocusPolicy(Qt::StrongFocus);
    connect(m_bannerJsonBtn, &QPushButton::clicked, this, [this] {
        closeOverlay();
        emit openJsonRequested();
    });

    errLayout->addWidget(m_errorIcon, 0, Qt::AlignTop);
    errLayout->addWidget(m_errorText, 1);
    errLayout->addWidget(m_bannerJsonBtn, 0, Qt::AlignVCenter);
    cardLayout->addWidget(m_errorBanner);

    // 顶部重启生效提示条（仅当已保存 ui.scale 与本次启动生效倍率不同时显示）
    m_restartBanner = new QWidget(m_card);
    m_restartBanner->setObjectName(QStringLiteral("SettingsRestartBanner"));
    m_restartBanner->setAttribute(Qt::WA_StyledBackground);
    m_restartBanner->hide();
    auto* restartLayout = new QHBoxLayout(m_restartBanner);
    restartLayout->setContentsMargins(16, 8, 16, 8);
    restartLayout->setSpacing(8);

    m_restartText = new QLabel(QStringLiteral("界面缩放将在下次启动后生效"), m_restartBanner);
    m_restartText->setObjectName(QStringLiteral("SettingsRestartText"));
    m_restartText->setWordWrap(true);
    restartLayout->addWidget(m_restartText, 1);
    cardLayout->addWidget(m_restartBanner);

    // 主体纵向滚动区
    m_scroll = new QScrollArea(m_card);
    m_scroll->setObjectName(QStringLiteral("SettingsScroll"));
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* body = new QWidget(m_scroll);
    body->setObjectName(QStringLiteral("SettingsBody"));
    auto* bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(18, 14, 18, 18);
    bodyLayout->setSpacing(14);

    auto addGroup = [&](const QString& title) -> QVBoxLayout* {
        auto* sec = new QWidget(body);
        auto* secLayout = new QVBoxLayout(sec);
        secLayout->setContentsMargins(0, 0, 0, 0);
        secLayout->setSpacing(6);

        auto* lbl = new QLabel(title, sec);
        lbl->setObjectName(QStringLiteral("SettingsGroupTitle"));
        secLayout->addWidget(lbl);

        auto* box = new QWidget(sec);
        box->setObjectName(QStringLiteral("SettingsGroupBox"));
        box->setAttribute(Qt::WA_StyledBackground);
        auto* boxLayout = new QVBoxLayout(box);
        boxLayout->setContentsMargins(0, 2, 0, 2);
        boxLayout->setSpacing(0);
        secLayout->addWidget(box);
        bodyLayout->addWidget(sec);
        return boxLayout;
    };

    auto addRow = [&](QVBoxLayout* groupLayout, const QString& key, const QString& title, const QString& meta,
                      QWidget* control, bool withReset, bool addTopDivider) {
        if (addTopDivider) {
            auto* div = new QFrame(groupLayout->parentWidget());
            div->setObjectName(QStringLiteral("SettingsRowDivider"));
            div->setFixedHeight(1);
            groupLayout->addWidget(div);
        }

        auto* row = new QWidget(groupLayout->parentWidget());
        row->setObjectName(QStringLiteral("SettingsRow"));
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(10, 8, 10, 8);
        rowLayout->setSpacing(10);

        auto* bar = new QWidget(row);
        bar->setObjectName(QStringLiteral("SettingsModifiedBar"));
        bar->setAttribute(Qt::WA_StyledBackground);
        bar->setFixedWidth(2);
        bar->setProperty("modified", false);

        auto* textCol = new QVBoxLayout;
        textCol->setContentsMargins(0, 0, 0, 0);
        textCol->setSpacing(2);
        auto* titleLabel = new QLabel(title, row);
        titleLabel->setObjectName(QStringLiteral("SettingsItemTitle"));
        titleLabel->setWordWrap(true);
        auto* metaLabel = new QLabel(meta, row);
        metaLabel->setObjectName(QStringLiteral("SettingsItemMeta"));
        metaLabel->setWordWrap(true);
        textCol->addWidget(titleLabel);
        textCol->addWidget(metaLabel);

        auto* resetBtn = new QToolButton(row);
        resetBtn->setObjectName(QStringLiteral("SettingsResetBtn"));
        resetBtn->setCursor(Qt::PointingHandCursor);
        resetBtn->setFocusPolicy(Qt::StrongFocus);
        resetBtn->setFixedSize(24, 24);
        resetBtn->setIconSize({12, 12});
        resetBtn->setToolTip(QStringLiteral("恢复默认（从 settings.json 移除该项）"));
        resetBtn->setProperty("settingKey", key);
        // 隐藏时保留占位宽度，保证所有行的控件右边缘齐平。
        QSizePolicy sp = resetBtn->sizePolicy();
        sp.setRetainSizeWhenHidden(true);
        resetBtn->setSizePolicy(sp);
        resetBtn->setVisible(false);

        rowLayout->addWidget(bar);
        rowLayout->addLayout(textCol, 1);
        rowLayout->addWidget(control, 0, Qt::AlignRight | Qt::AlignVCenter);
        rowLayout->addWidget(resetBtn, 0, Qt::AlignVCenter);
        groupLayout->addWidget(row);

        m_focusOrder.append(control);
        if (withReset) {
            m_focusOrder.append(resetBtn);
            connect(resetBtn, &QToolButton::clicked, this,
                    [this, key] { writeScalar(key, QJsonValue(QJsonValue::Undefined)); });
            m_rows.insert(key, ScalarRow{bar, control, resetBtn});
        }
    };

    // 1. 外观
    QVBoxLayout* appearanceGroup = addGroup(QStringLiteral("外观"));

    m_themeCombo = new SettingsComboBox(m_theme, body);
    m_themeCombo->setObjectName(QStringLiteral("SettingsThemeCombo"));
    m_themeCombo->setFixedWidth(200);
    m_themeCombo->setMinimumHeight(28);
    connect(m_themeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_syncing || index < 0)
            return;
        const QString id = m_themeCombo->itemData(index, Qt::UserRole).toString();
        if (!id.isEmpty() && id != m_themes.current().id)
            m_themes.setCurrent(id);
    });
    addRow(appearanceGroup, {}, QStringLiteral("主题"), QStringLiteral("即时生效 · 保存在会话状态中"), m_themeCombo,
           false, false);

    m_scaleCombo = new SettingsComboBox(m_theme, body);
    m_scaleCombo->setObjectName(QStringLiteral("SettingsScaleCombo"));
    m_scaleCombo->setFixedWidth(200);
    m_scaleCombo->setMinimumHeight(28);
    connect(m_scaleCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_syncing || index < 0)
            return;
        const QVariant v = m_scaleCombo->itemData(index, Qt::UserRole);
        if (!v.isValid())
            return;
        const int next = v.toInt();
        if (next != m_settings.value(QStringLiteral("ui.scale")).toInt())
            writeScalar(QStringLiteral("ui.scale"), next);
    });
    addRow(appearanceGroup, QStringLiteral("ui.scale"), QStringLiteral("界面缩放"),
           QStringLiteral("默认：%1% · 重启后生效").arg(m_settings.defaultValue(QStringLiteral("ui.scale")).toInt()),
           m_scaleCombo, true, true);

    // 2. 编辑器
    QVBoxLayout* editorGroup = addGroup(QStringLiteral("编辑器"));

    m_fontFamilyEdit = new QLineEdit(body);
    m_fontFamilyEdit->setObjectName(QStringLiteral("SettingsFontFamilyEdit"));
    m_fontFamilyEdit->setFixedWidth(200);
    m_fontFamilyEdit->setMinimumHeight(28);
    connect(m_fontFamilyEdit, &QLineEdit::editingFinished, this, [this] {
        if (m_syncing || !m_fontFamilyEdit->isEnabled() || !m_fontFamilyEdit->isModified())
            return;
        m_fontFamilyEdit->setModified(false);
        const QString next = m_fontFamilyEdit->text();
        if (next != m_settings.value(QStringLiteral("editor.fontFamily")).toString())
            writeScalar(QStringLiteral("editor.fontFamily"), next);
    });
    addRow(editorGroup, QStringLiteral("editor.fontFamily"), QStringLiteral("字体"),
           QStringLiteral("默认：%1").arg(m_settings.defaultValue(QStringLiteral("editor.fontFamily")).toString()),
           m_fontFamilyEdit, true, false);

    // 正整数范围与 Settings 校验保持一致，不在界面另设较窄上限覆盖用户合法值。
    constexpr int kMaxInt = (std::numeric_limits<int>::max)();

    auto* fontSizeSpin = new SettingsSpinBox(
        m_theme,
        [this](int val) {
            if (!m_syncing && val != m_settings.value(QStringLiteral("editor.fontSize")).toInt())
                writeScalar(QStringLiteral("editor.fontSize"), val);
        },
        body);
    m_fontSizeSpin = fontSizeSpin;
    m_fontSizeSpin->setObjectName(QStringLiteral("SettingsFontSizeSpin"));
    m_fontSizeSpin->setRange(1, kMaxInt);
    m_fontSizeSpin->setSuffix(QStringLiteral(" px"));
    m_fontSizeSpin->setFixedWidth(120);
    m_fontSizeSpin->setMinimumHeight(28);
    connect(m_fontSizeSpin, &QSpinBox::editingFinished, this, [this, fontSizeSpin] {
        if (m_syncing || !m_fontSizeSpin->isEnabled() || !fontSizeSpin->consumeEdited())
            return;
        const int next = m_fontSizeSpin->value();
        if (next != m_settings.value(QStringLiteral("editor.fontSize")).toInt())
            writeScalar(QStringLiteral("editor.fontSize"), next);
    });
    addRow(editorGroup, QStringLiteral("editor.fontSize"), QStringLiteral("字号"),
           QStringLiteral("默认：%1 px").arg(m_settings.defaultValue(QStringLiteral("editor.fontSize")).toInt()),
           m_fontSizeSpin, true, true);

    auto* tabSizeSpin = new SettingsSpinBox(
        m_theme,
        [this](int val) {
            if (!m_syncing && val != m_settings.value(QStringLiteral("editor.tabSize")).toInt())
                writeScalar(QStringLiteral("editor.tabSize"), val);
        },
        body);
    m_tabSizeSpin = tabSizeSpin;
    m_tabSizeSpin->setObjectName(QStringLiteral("SettingsTabSizeSpin"));
    m_tabSizeSpin->setRange(1, kMaxInt);
    m_tabSizeSpin->setFixedWidth(120);
    m_tabSizeSpin->setMinimumHeight(28);
    connect(m_tabSizeSpin, &QSpinBox::editingFinished, this, [this, tabSizeSpin] {
        if (m_syncing || !m_tabSizeSpin->isEnabled() || !tabSizeSpin->consumeEdited())
            return;
        const int next = m_tabSizeSpin->value();
        if (next != m_settings.value(QStringLiteral("editor.tabSize")).toInt())
            writeScalar(QStringLiteral("editor.tabSize"), next);
    });
    addRow(editorGroup, QStringLiteral("editor.tabSize"), QStringLiteral("Tab 宽度"),
           QStringLiteral("默认：%1").arg(m_settings.defaultValue(QStringLiteral("editor.tabSize")).toInt()),
           m_tabSizeSpin, true, true);

    auto makeBoolMeta = [this](const QString& key) {
        return QStringLiteral("默认：%1")
            .arg(m_settings.defaultValue(key).toBool() ? QStringLiteral("开启") : QStringLiteral("关闭"));
    };

    m_insertSpacesCheck = new SettingsToggle(m_theme, body);
    m_insertSpacesCheck->setObjectName(QStringLiteral("SettingsInsertSpacesCheck"));
    connect(m_insertSpacesCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (!m_syncing && checked != m_settings.value(QStringLiteral("editor.insertSpaces")).toBool())
            writeScalar(QStringLiteral("editor.insertSpaces"), checked);
    });
    addRow(editorGroup, QStringLiteral("editor.insertSpaces"), QStringLiteral("用空格缩进"),
           makeBoolMeta(QStringLiteral("editor.insertSpaces")), m_insertSpacesCheck, true, true);

    m_wordWrapCheck = new SettingsToggle(m_theme, body);
    m_wordWrapCheck->setObjectName(QStringLiteral("SettingsWordWrapCheck"));
    connect(m_wordWrapCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (!m_syncing && checked != m_settings.value(QStringLiteral("editor.wordWrap")).toBool())
            writeScalar(QStringLiteral("editor.wordWrap"), checked);
    });
    addRow(editorGroup, QStringLiteral("editor.wordWrap"), QStringLiteral("自动换行"),
           makeBoolMeta(QStringLiteral("editor.wordWrap")), m_wordWrapCheck, true, true);

    m_formatOnSaveCheck = new SettingsToggle(m_theme, body);
    m_formatOnSaveCheck->setObjectName(QStringLiteral("SettingsFormatOnSaveCheck"));
    connect(m_formatOnSaveCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (!m_syncing && checked != m_settings.value(QStringLiteral("editor.formatOnSave")).toBool())
            writeScalar(QStringLiteral("editor.formatOnSave"), checked);
    });
    addRow(editorGroup, QStringLiteral("editor.formatOnSave"), QStringLiteral("保存时格式化"),
           makeBoolMeta(QStringLiteral("editor.formatOnSave")), m_formatOnSaveCheck, true, true);

    // 3. 终端
    QVBoxLayout* terminalGroup = addGroup(QStringLiteral("终端"));

    m_terminalShellEdit = new QLineEdit(body);
    m_terminalShellEdit->setObjectName(QStringLiteral("SettingsTerminalShellEdit"));
    m_terminalShellEdit->setFixedWidth(200);
    m_terminalShellEdit->setMinimumHeight(28);
    connect(m_terminalShellEdit, &QLineEdit::editingFinished, this, [this] {
        if (m_syncing || !m_terminalShellEdit->isEnabled() || !m_terminalShellEdit->isModified())
            return;
        m_terminalShellEdit->setModified(false);
        const QString next = m_terminalShellEdit->text();
        if (next != m_settings.value(QStringLiteral("terminal.shell")).toString())
            writeScalar(QStringLiteral("terminal.shell"), next);
    });
    addRow(terminalGroup, QStringLiteral("terminal.shell"), QStringLiteral("Shell"),
           QStringLiteral("默认：%1 · 新建终端生效")
               .arg(m_settings.defaultValue(QStringLiteral("terminal.shell")).toString()),
           m_terminalShellEdit, true, false);

    // 4. 文件
    QVBoxLayout* filesGroup = addGroup(QStringLiteral("文件"));

    auto* largeFileSpin = new SettingsSpinBox(
        m_theme,
        [this](int val) {
            if (!m_syncing && val != m_settings.value(QStringLiteral("files.largeFileMB")).toInt())
                writeScalar(QStringLiteral("files.largeFileMB"), val);
        },
        body);
    m_largeFileSpin = largeFileSpin;
    m_largeFileSpin->setObjectName(QStringLiteral("SettingsLargeFileSpin"));
    m_largeFileSpin->setRange(1, kMaxInt);
    m_largeFileSpin->setSuffix(QStringLiteral(" MB"));
    m_largeFileSpin->setFixedWidth(120);
    m_largeFileSpin->setMinimumHeight(28);
    connect(m_largeFileSpin, &QSpinBox::editingFinished, this, [this, largeFileSpin] {
        if (m_syncing || !m_largeFileSpin->isEnabled() || !largeFileSpin->consumeEdited())
            return;
        const int next = m_largeFileSpin->value();
        if (next != m_settings.value(QStringLiteral("files.largeFileMB")).toInt())
            writeScalar(QStringLiteral("files.largeFileMB"), next);
    });
    addRow(filesGroup, QStringLiteral("files.largeFileMB"), QStringLiteral("大文件阈值"),
           QStringLiteral("默认：%1 MB").arg(m_settings.defaultValue(QStringLiteral("files.largeFileMB")).toInt()),
           m_largeFileSpin, true, false);

    // 按 4.9 第 4 节契约排列 Tab 顺序：各控件 → 恢复默认 → 在 JSON 中编辑 → 关闭
    m_focusOrder.append(m_bannerJsonBtn);
    m_focusOrder.append(m_jsonBtn);
    m_focusOrder.append(m_closeBtn);
    for (int i = 0; i + 1 < m_focusOrder.size(); ++i)
        QWidget::setTabOrder(m_focusOrder[i], m_focusOrder[i + 1]);

    bodyLayout->addStretch();
    m_scroll->setWidget(body);
    cardLayout->addWidget(m_scroll, 1);
}

void SettingsOverlay::open()
{
    if (isVisible()) {
        raise();
        m_themeCombo->setFocus();
        return;
    }
    QWidget* fw = parentWidget()->focusWidget();
    if (fw && !isAncestorOf(fw))
        m_previousFocus = fw;
    setGeometry(parentWidget()->rect());
    // 打开时按当前能否安全写回决定是否锁定或解锁，不无条件清掉既有写入错误。
    m_writeError = m_settings.writeError(m_documents);
    syncFromSettings();
    repositionCard();
    show();
    raise();
    m_themeCombo->setFocus();
}

void SettingsOverlay::closeOverlay()
{
    if (!isVisible())
        return;
    hide();
    if (m_previousFocus && m_previousFocus->isVisible())
        m_previousFocus->setFocus();
    m_previousFocus.clear();
    emit closed();
}

void SettingsOverlay::applyTheme(const Theme& theme)
{
    m_theme = theme;
    updateIcons();
    rebuildThemeOptions();
    update();
}

void SettingsOverlay::syncFromSettings()
{
    m_syncing = true;
    const QSignalBlocker bTheme(m_themeCombo);
    const QSignalBlocker bScale(m_scaleCombo);
    const QSignalBlocker bFont(m_fontFamilyEdit);
    const QSignalBlocker bSize(m_fontSizeSpin);
    const QSignalBlocker bTab(m_tabSizeSpin);
    const QSignalBlocker bSpaces(m_insertSpacesCheck);
    const QSignalBlocker bWrap(m_wordWrapCheck);
    const QSignalBlocker bFmt(m_formatOnSaveCheck);
    const QSignalBlocker bShell(m_terminalShellEdit);
    const QSignalBlocker bLarge(m_largeFileSpin);

    rebuildThemeOptions();

    const int scale = m_settings.value(QStringLiteral("ui.scale")).toInt();
    rebuildScaleOptions(scale);

    m_fontFamilyEdit->setText(m_settings.value(QStringLiteral("editor.fontFamily")).toString());
    m_fontFamilyEdit->setModified(false);
    m_fontSizeSpin->setValue(m_settings.value(QStringLiteral("editor.fontSize")).toInt());
    static_cast<SettingsSpinBox*>(m_fontSizeSpin)->resetEdited();
    m_tabSizeSpin->setValue(m_settings.value(QStringLiteral("editor.tabSize")).toInt());
    static_cast<SettingsSpinBox*>(m_tabSizeSpin)->resetEdited();
    m_insertSpacesCheck->setChecked(m_settings.value(QStringLiteral("editor.insertSpaces")).toBool());
    m_wordWrapCheck->setChecked(m_settings.value(QStringLiteral("editor.wordWrap")).toBool());
    m_formatOnSaveCheck->setChecked(m_settings.value(QStringLiteral("editor.formatOnSave")).toBool());
    m_terminalShellEdit->setText(m_settings.value(QStringLiteral("terminal.shell")).toString());
    m_terminalShellEdit->setModified(false);
    m_largeFileSpin->setValue(m_settings.value(QStringLiteral("files.largeFileMB")).toInt());
    static_cast<SettingsSpinBox*>(m_largeFileSpin)->resetEdited();

    m_syncing = false;
    updateBannerAndReadOnly();
}

void SettingsOverlay::rebuildThemeOptions()
{
    const bool prevSync = m_syncing;
    m_syncing = true;
    const QSignalBlocker blocker(m_themeCombo);

    auto* model = new QStandardItemModel(m_themeCombo);
    const QString currentId = m_themes.current().id;
    int selectedRow = -1;

    auto appendSection = [&](const QString& label, auto pred) {
        QList<Theme> items;
        for (const Theme& t : m_themes.themes()) {
            if (pred(t))
                items.append(t);
        }
        if (items.isEmpty())
            return;
        auto* hdr = new QStandardItem(label);
        hdr->setEnabled(false);
        hdr->setSelectable(false);
        hdr->setForeground(m_theme.color("fg-muted"));
        model->appendRow(hdr);

        for (const Theme& t : items) {
            auto* row = new QStandardItem(icons::swatch(t, 14), t.name);
            row->setData(t.id, Qt::UserRole);
            if (t.id == currentId)
                selectedRow = model->rowCount();
            model->appendRow(row);
        }
    };

    appendSection(QStringLiteral("已导入"), [](const Theme& t) { return t.imported; });
    appendSection(QStringLiteral("亮色"), [](const Theme& t) { return !t.imported && !t.dark; });
    appendSection(QStringLiteral("深色"), [](const Theme& t) { return !t.imported && t.dark; });

    m_themeCombo->setModel(model);
    if (selectedRow >= 0)
        m_themeCombo->setCurrentIndex(selectedRow);
    m_syncing = prevSync;
}

void SettingsOverlay::rebuildScaleOptions(int currentScale)
{
    const int defaultScale = m_settings.defaultValue(QStringLiteral("ui.scale")).toInt();
    constexpr std::array<int, 4> kPresets{100, 110, 125, 150};

    QList<int> options;
    for (int p : kPresets)
        options.append(p);
    const bool isPreset = std::find(kPresets.begin(), kPresets.end(), currentScale) != kPresets.end();
    if (!isPreset && currentScale >= 100 && currentScale <= 150) {
        options.append(currentScale);
        std::sort(options.begin(), options.end());
    }

    m_scaleCombo->clear();
    int activeIdx = 0;
    for (int i = 0; i < options.size(); ++i) {
        const int v = options[i];
        QString label = QStringLiteral("%1%").arg(v);
        if (v == defaultScale)
            label += QStringLiteral("（默认）");
        else if (!isPreset && v == currentScale)
            label += QStringLiteral("（自定义）");
        m_scaleCombo->addItem(label, v);
        if (v == currentScale)
            activeIdx = i;
    }
    m_scaleCombo->setCurrentIndex(activeIdx);
}

void SettingsOverlay::updateIcons()
{
    const QColor fg = m_theme.color("icon-secondary");
    const QColor hover = m_theme.color("fg-primary");
    m_jsonBtn->setIcon(icons::make(QStringLiteral("file-json"), fg, hover, 12));
    m_closeBtn->setIcon(icons::make(QStringLiteral("x"), fg, hover, 12));
    m_errorIcon->setPixmap(icons::pixmap(QStringLiteral("triangle-alert"), m_theme.color("status-error"), 14));
    const QIcon resetIcon = icons::make(QStringLiteral("refresh-cw"), fg, hover, 12);
    for (auto it = m_rows.begin(); it != m_rows.end(); ++it)
        it.value().resetBtn->setIcon(resetIcon);
}

void SettingsOverlay::updateBannerAndReadOnly()
{
    const QString diskError = m_settings.lastError();
    const QString effectiveError = !diskError.isEmpty() ? diskError : m_writeError;
    const bool readOnly = !effectiveError.isEmpty();

    m_errorText->setText(effectiveError);
    m_errorBanner->setVisible(readOnly);

    const int savedScale = m_settings.value(QStringLiteral("ui.scale")).toInt();
    const bool scalePendingRestart = !readOnly && savedScale != Settings::startupUiScale(nullptr);
    m_restartBanner->setVisible(scalePendingRestart);

    // 主题写入 state.json，不随 settings.json 只读态禁用。
    m_themeCombo->setEnabled(true);
    for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it) {
        it.value().control->setEnabled(!readOnly);
        updateRowOverrideState(it.key(), readOnly);
    }
}

void SettingsOverlay::updateRowOverrideState(const QString& key, bool readOnly)
{
    const auto it = m_rows.constFind(key);
    if (it == m_rows.constEnd())
        return;
    const bool overridden = m_settings.isOverridden(key);
    if (it->indicator->property("modified").toBool() != overridden) {
        it->indicator->setProperty("modified", overridden);
        repolish(*it->indicator);
    }
    it->resetBtn->setVisible(overridden);
    it->resetBtn->setEnabled(!readOnly && overridden);
}

void SettingsOverlay::writeScalar(const QString& key, const QJsonValue& value)
{
    QString capturedError;
    const auto errConn =
        connect(&m_documents, &Documents::message, this, [&capturedError](const QString& msg) { capturedError = msg; });
    const bool ok = m_settings.setValue(key, value, m_documents);
    disconnect(errConn);
    if (!ok) {
        m_writeError = !m_settings.lastError().isEmpty() ? m_settings.lastError() : capturedError;
        updateBannerAndReadOnly();
        return;
    }
    m_writeError.clear();
    // 语义无变化时 Settings::setValue 不重复发 changed，仍同步一次消除潜在滞留提示。
    syncFromSettings();
}

void SettingsOverlay::repositionCard()
{
    const int maxW = std::max(320, width() - 48);
    const int w = std::min(680, std::max(std::min(460, maxW), maxW));
    const int maxH = std::max(240, height() - 72);
    const int h = std::min(620, std::max(std::min(320, maxH), maxH));
    const int x = std::max(8, (width() - w) / 2);
    const int y = std::clamp((height() - h) / 2, 44, std::max(44, height() - h - 16));
    const QRect target(x, y, w, h);
    if (m_card->geometry() != target) {
        m_card->setGeometry(target);
        update();
    }
}

bool SettingsOverlay::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible()) {
        setGeometry(parentWidget()->rect());
        repositionCard();
    }
    return QWidget::eventFilter(watched, event);
}

bool SettingsOverlay::focusNextPrevChild(bool next)
{
    QList<QWidget*> ring;
    ring.reserve(m_focusOrder.size());
    for (QWidget* w : m_focusOrder) {
        if (w->isVisibleTo(this) && w->isEnabled())
            ring.append(w);
    }
    if (ring.isEmpty())
        return true;

    QWidget* fw = focusWidget();
    int idx = -1;
    for (int i = 0; i < ring.size(); ++i) {
        if (fw && (fw == ring[i] || ring[i]->isAncestorOf(fw))) {
            idx = i;
            break;
        }
    }
    const int n = int(ring.size());
    const int targetIdx = idx < 0 ? (next ? 0 : n - 1) : (idx + (next ? 1 : -1) + n) % n;
    QWidget* target = ring[targetIdx];
    if (m_scroll->widget()->isAncestorOf(target))
        m_scroll->ensureWidgetVisible(target);
    target->setFocus(next ? Qt::TabFocusReason : Qt::BacktabFocusReason);
    return true;
}

void SettingsOverlay::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    drawPopoverShadow(p, m_card->geometry(), kCardRadius, m_theme.dark);
}

void SettingsOverlay::mousePressEvent(QMouseEvent* event)
{
    if (!m_card->geometry().contains(event->pos())) {
        closeOverlay();
        return;
    }
    QWidget::mousePressEvent(event);
}

void SettingsOverlay::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        closeOverlay();
        return;
    }
    QWidget::keyPressEvent(event);
}

} // namespace kestrel
