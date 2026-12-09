#include "shell/LspInstallToast.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "shell/PopoverShadow.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

constexpr int kToastMaxWidth = 392;
constexpr int kToastMinWidth = 280;
constexpr int kToastMargin = 12;

// 紧贴提示卡片后方的同级软阴影层；设为鼠标事件透传，点击阴影边距直达下方编辑区。
class ToastShadowOverlay : public QWidget {
public:
    explicit ToastShadowOverlay(bool dark, QWidget* parent)
        : QWidget(parent)
        , m_dark(dark)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

    void setDark(bool dark)
    {
        if (m_dark == dark)
            return;
        m_dark = dark;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        const QRect card(kShadowLeft, kShadowTop, width() - kShadowLeft - kShadowRight,
                         height() - kShadowTop - kShadowBottom);
        drawPopoverShadow(p, card, 8, m_dark);
    }

private:
    bool m_dark = true;
};

QPushButton* makeActionBtn(const char* objectName, const QString& text, QWidget* parent)
{
    auto* btn = new QPushButton(text, parent);
    btn->setObjectName(objectName);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFixedHeight(26);
    return btn;
}

QString phaseDisplayText(const QString& phase)
{
    if (phase == QStringLiteral("preparing"))
        return QStringLiteral("准备环境中…");
    if (phase == QStringLiteral("downloading"))
        return QStringLiteral("正在下载安装包…");
    if (phase == QStringLiteral("verifying"))
        return QStringLiteral("正在校验完整性…");
    if (phase == QStringLiteral("extracting"))
        return QStringLiteral("正在解压并部署…");
    return QStringLiteral("正在安装…");
}

} // namespace

LspInstallToast::LspInstallToast(const Theme& theme, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
    , m_shadow(new ToastShadowOverlay(theme.dark, parent))
{
    setObjectName("LspInstallToast");
    setAttribute(Qt::WA_StyledBackground);
    setFocusPolicy(Qt::NoFocus);
    hide();

    // 标题行：状态圆点 + 标题 + 等宽进度指标（百分比或已下载大小）+ 关闭按钮
    auto* header = new QHBoxLayout;
    header->setContentsMargins(0, 0, 0, 0);
    header->setSpacing(6);

    m_dot = new QWidget(this);
    m_dot->setObjectName("LspToastDot");
    m_dot->setAttribute(Qt::WA_StyledBackground);
    m_dot->setFixedSize(7, 7);

    m_title = new QLabel(this);
    m_title->setObjectName("LspToastTitle");
    m_title->setWordWrap(true);
    m_title->setFocusPolicy(Qt::NoFocus);

    m_metric = new QLabel(this);
    m_metric->setObjectName("LspToastMetric");
    m_metric->setFocusPolicy(Qt::NoFocus);
    m_metric->hide();

    m_closeBtn = new QToolButton(this);
    m_closeBtn->setObjectName("FindIconButton");
    m_closeBtn->setAutoRaise(true);
    m_closeBtn->setFocusPolicy(Qt::NoFocus);
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setFixedSize(22, 22);
    m_closeBtn->setIconSize({11, 11});
    m_closeBtn->setToolTip(QStringLiteral("关闭提示"));

    header->addWidget(m_dot, 0, Qt::AlignVCenter);
    header->addWidget(m_title, 1);
    header->addWidget(m_metric, 0, Qt::AlignVCenter);
    header->addWidget(m_closeBtn, 0, Qt::AlignTop);

    m_body = new QLabel(this);
    m_body->setObjectName("LspToastBody");
    m_body->setWordWrap(true);
    m_body->setFocusPolicy(Qt::NoFocus);

    m_progress = new QProgressBar(this);
    m_progress->setObjectName("LspToastProgress");
    m_progress->setTextVisible(false);
    m_progress->setFocusPolicy(Qt::NoFocus);
    m_progress->setFixedHeight(4);
    m_progress->hide();

    m_actionsRow = new QWidget(this);
    m_actionsRow->setFocusPolicy(Qt::NoFocus);
    auto* actions = new QHBoxLayout(m_actionsRow);
    actions->setContentsMargins(0, 2, 0, 0);
    actions->setSpacing(6);

    m_installBtn = makeActionBtn("PrimaryButton", QStringLiteral("安装"), m_actionsRow);
    m_specifyPathBtn = makeActionBtn("GhostButton", QStringLiteral("指定路径"), m_actionsRow);
    m_dismissForeverBtn = makeActionBtn("GhostButton", QStringLiteral("不再提示"), m_actionsRow);
    m_retryBtn = makeActionBtn("PrimaryButton", QStringLiteral("重试"), m_actionsRow);
    m_viewLogBtn = makeActionBtn("GhostButton", QStringLiteral("查看日志"), m_actionsRow);

    actions->addStretch();
    actions->addWidget(m_installBtn);
    actions->addWidget(m_retryBtn);
    actions->addWidget(m_specifyPathBtn);
    actions->addWidget(m_viewLogBtn);
    actions->addWidget(m_dismissForeverBtn);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 10, 10);
    root->setSpacing(6);
    root->addLayout(header);
    root->addWidget(m_body);
    root->addWidget(m_progress);
    root->addWidget(m_actionsRow);

    connect(m_closeBtn, &QToolButton::clicked, this, [this] {
        const QString lang = m_language;
        dismiss();
        emit closedByUser(lang);
    });
    connect(m_installBtn, &QPushButton::clicked, this, [this] { emit installRequested(m_language); });
    connect(m_specifyPathBtn, &QPushButton::clicked, this, [this] { emit specifyPathRequested(m_language); });
    connect(m_dismissForeverBtn, &QPushButton::clicked, this, [this] {
        const QString lang = m_language;
        dismiss();
        emit dismissForeverRequested(lang);
    });
    connect(m_retryBtn, &QPushButton::clicked, this, [this] { emit retryRequested(m_language); });
    connect(m_viewLogBtn, &QPushButton::clicked, this, [this] { emit viewLogRequested(m_language); });

    if (parent)
        parent->installEventFilter(this);

    applyTheme(theme);
}

QString LspInstallToast::formatBytes(quint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024ULL * 1024ULL)
        return QStringLiteral("%1 KB").arg(double(bytes) / 1024.0, 0, 'f', 1);
    if (bytes < 1024ULL * 1024ULL * 1024ULL)
        return QStringLiteral("%1 MB").arg(double(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(double(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

QString LspInstallToast::languageDisplayName(const QString& language)
{
    if (language == QStringLiteral("go"))
        return QStringLiteral("Go");
    if (language == QStringLiteral("python"))
        return QStringLiteral("Python");
    if (language == QStringLiteral("java"))
        return QStringLiteral("Java");
    if (language == QStringLiteral("c"))
        return QStringLiteral("C");
    if (language == QStringLiteral("cpp"))
        return QStringLiteral("C++");
    return language;
}

QString LspInstallToast::languagesDisplayName(const QStringList& languages)
{
    QStringList unique;
    for (const QString& lang : languages) {
        if (!lang.isEmpty() && !unique.contains(lang))
            unique.append(lang);
    }
    if (unique.size() == 2 && unique.contains(QStringLiteral("c")) && unique.contains(QStringLiteral("cpp")))
        return QStringLiteral("C/C++");
    QStringList names;
    names.reserve(unique.size());
    for (const QString& lang : unique)
        names.append(languageDisplayName(lang));
    return names.join(QLatin1Char('/'));
}

void LspInstallToast::showMissing(const QString& language, const QString& serverName, bool installable,
                                  const QString& missingPrerequisite, const QString& detailMessage,
                                  const QStringList& sharedLanguages)
{
    m_language = language;
    m_languages = sharedLanguages.isEmpty() ? QStringList{language} : sharedLanguages;
    m_serverName = serverName;
    // 共享安装包缺失（如 clangd 同时服务 C/C++）展示“C/C++”，显式单语言配置错误仅展示该语言名。
    const QString langLabel =
        (installable && m_languages.size() > 1) ? languagesDisplayName(m_languages) : languageDisplayName(language);
    const QString srv = serverName.isEmpty() ? langLabel : serverName;

    if (installable) {
        m_mode = Mode::MissingInstallable;
        m_title->setText(QStringLiteral("缺少 %1 语言服务（%2）").arg(langLabel, srv));
        m_body->setText(QStringLiteral("未检测到可用的 %1，是否按需下载安装到应用目录？").arg(srv));
    } else if (missingPrerequisite == QStringLiteral("go") || missingPrerequisite == QStringLiteral("java")) {
        m_mode = Mode::MissingPrerequisite;
        m_title->setText(QStringLiteral("缺少 %1 语言服务（%2）").arg(langLabel, srv));
        const QString reqText = missingPrerequisite == QStringLiteral("go")
                                    ? QStringLiteral("需要先安装 Go 后才能安装 %1。").arg(srv)
                                    : QStringLiteral("需要先安装 JDK 21 以上后才能安装 %1。").arg(srv);
        m_body->setText(detailMessage.isEmpty() ? reqText : QStringLiteral("%1\n%2").arg(reqText, detailMessage));
    } else {
        m_mode = Mode::MissingExplicit;
        m_title->setText(QStringLiteral("缺少 %1 语言服务（%2）").arg(langLabel, srv));
        m_body->setText(detailMessage.isEmpty() ? QStringLiteral("配置的 %1 路径不可用，请重新指定路径。").arg(srv)
                                                : detailMessage);
    }

    m_metric->clear();
    m_metric->hide();
    updateVisuals();
    present();
}

void LspInstallToast::showInstalling(const QString& language, const QString& serverName, const QString& phase,
                                     quint64 downloadedBytes, qint64 totalBytes, const QString& detailMessage,
                                     const QStringList& sharedLanguages)
{
    m_language = language;
    m_languages = sharedLanguages.isEmpty() ? QStringList{language} : sharedLanguages;
    m_serverName = serverName;
    m_mode = Mode::Installing;

    const QString srv = serverName.isEmpty() ? languageDisplayName(language) : serverName;
    m_title->setText(QStringLiteral("正在安装 %1…").arg(srv));

    QString metricText;
    if (totalBytes > 0) {
        const int pct = std::clamp(int((downloadedBytes * 100ULL) / quint64(totalBytes)), 0, 100);
        m_progress->setRange(0, 100);
        m_progress->setValue(pct);
        metricText = QStringLiteral("%1%").arg(pct);
    } else {
        m_progress->setRange(0, 0);
        if (downloadedBytes > 0)
            metricText = formatBytes(downloadedBytes);
    }
    m_metric->setText(metricText);
    m_metric->setVisible(!metricText.isEmpty());

    QString body = phaseDisplayText(phase);
    if (totalBytes > 0 && downloadedBytes > 0)
        body =
            QStringLiteral("%1（%2 / %3）").arg(body, formatBytes(downloadedBytes), formatBytes(quint64(totalBytes)));
    else if (downloadedBytes > 0)
        body = QStringLiteral("%1（已下载 %2）").arg(body, formatBytes(downloadedBytes));
    if (!detailMessage.isEmpty())
        body = QStringLiteral("%1 · %2").arg(body, detailMessage);
    m_body->setText(body);

    updateVisuals();
    present();
}

void LspInstallToast::showFailed(const QString& language, const QString& serverName, const QString& errorMessage,
                                 const QStringList& sharedLanguages)
{
    m_language = language;
    m_languages = sharedLanguages.isEmpty() ? QStringList{language} : sharedLanguages;
    m_serverName = serverName;
    m_mode = Mode::Failed;

    const QString srv = serverName.isEmpty() ? languageDisplayName(language) : serverName;
    m_title->setText(QStringLiteral("安装 %1 失败").arg(srv));
    m_body->setText(errorMessage.isEmpty() ? QStringLiteral("安装过程中发生错误，请查看日志。") : errorMessage);
    m_metric->clear();
    m_metric->hide();

    updateVisuals();
    present();
}

void LspInstallToast::dismiss()
{
    m_mode = Mode::Hidden;
    hide();
    m_shadow->hide();
}

void LspInstallToast::reposition()
{
    QWidget* host = parentWidget();
    if (!host || !isVisible())
        return;

    const int maxW = std::max(220, host->width() - kToastMargin * 2);
    const int targetW = std::clamp(kToastMaxWidth, std::min(kToastMinWidth, maxW), maxW);
    setFixedWidth(targetW);
    layout()->activate();
    const int targetH = std::max(heightForWidth(targetW), sizeHint().height());
    resize(targetW, targetH);

    const int x = std::max(kToastMargin, host->width() - width() - kToastMargin);
    const int y = std::max(kToastMargin, host->height() - height() - kToastMargin);
    move(x, y);

    m_shadow->setGeometry(x - kShadowLeft, y - kShadowTop, width() + kShadowLeft + kShadowRight,
                          height() + kShadowTop + kShadowBottom);
    m_shadow->show();
    m_shadow->raise();
    raise();
}

void LspInstallToast::applyTheme(const Theme& theme)
{
    m_theme = theme;
    static_cast<ToastShadowOverlay*>(m_shadow)->setDark(theme.dark);
    m_closeBtn->setIcon(icons::make("x", theme.color("icon-secondary"), theme.color("fg-primary"), 11));
    refreshDotColor();
}

QString LspInstallToast::titleText() const
{
    return m_title->text();
}

QString LspInstallToast::bodyText() const
{
    return m_body->text();
}

bool LspInstallToast::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible())
        reposition();
    return QWidget::eventFilter(watched, event);
}

void LspInstallToast::updateVisuals()
{
    const bool isMissingInstallable = (m_mode == Mode::MissingInstallable);
    const bool isMissingAny =
        (m_mode == Mode::MissingInstallable || m_mode == Mode::MissingPrerequisite || m_mode == Mode::MissingExplicit);
    const bool isInstalling = (m_mode == Mode::Installing);
    const bool isFailed = (m_mode == Mode::Failed);

    m_progress->setVisible(isInstalling);
    m_actionsRow->setVisible(isMissingAny || isFailed);

    m_installBtn->setVisible(isMissingInstallable);
    m_specifyPathBtn->setVisible(isMissingAny);
    m_dismissForeverBtn->setVisible(isMissingAny);
    m_retryBtn->setVisible(isFailed);
    m_viewLogBtn->setVisible(isFailed);

    refreshDotColor();
}

void LspInstallToast::refreshDotColor()
{
    const char* token = "status-info";
    if (m_mode == Mode::Failed)
        token = "status-error";
    else if (m_mode == Mode::MissingInstallable || m_mode == Mode::MissingPrerequisite ||
             m_mode == Mode::MissingExplicit)
        token = "status-modified";
    m_dot->setStyleSheet(QStringLiteral("background: %1; border-radius: 3px;").arg(m_theme.color(token).name()));
}

void LspInstallToast::present()
{
    show();
    reposition();
}

} // namespace kestrel
