#include "shell/StatusBar.h"

#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QStringList>
#include <algorithm>

#include "shell/LspInstallToast.h"
#include "theme/Icons.h"

namespace kestrel {

namespace {

QLabel* makeSep(QWidget* parent)
{
    auto* sep = new QLabel(QStringLiteral("·"), parent);
    sep->setObjectName("StatusMuted");
    return sep;
}

QStringList extractLanguages(const QJsonObject& obj, const QString& fallback)
{
    QStringList out;
    for (const QJsonValue& v : obj.value(QStringLiteral("languages")).toArray()) {
        const QString s = v.toString();
        if (!s.isEmpty() && !out.contains(s))
            out.append(s);
    }
    if (!fallback.isEmpty() && !out.contains(fallback))
        out.append(fallback);
    return out;
}

} // namespace

StatusBar::StatusBar(const Theme& theme, QWidget* parent)
    : QWidget(parent)
    , m_theme(theme)
{
    setObjectName("StatusBar");
    setAttribute(Qt::WA_StyledBackground);
    setFixedHeight(24);

    // 左侧 Git 状态区：分支（detached 为短提交号）+ ahead/behind + (+N −M 或 —)
    m_gitGroup = new QWidget(this);
    m_gitGroup->setObjectName("StatusGitGroup");
    auto* gitLayout = new QHBoxLayout(m_gitGroup);
    gitLayout->setContentsMargins(0, 0, 0, 0);
    gitLayout->setSpacing(6);

    m_gitBranch = new QPushButton(m_gitGroup);
    m_gitBranch->setObjectName("StatusGitBranch");
    m_gitBranch->setFlat(true);
    m_gitBranch->setFocusPolicy(Qt::NoFocus);
    m_gitBranch->setCursor(Qt::PointingHandCursor);
    m_gitBranch->setIconSize({11, 11});
    m_gitBranch->setToolTip(QStringLiteral("打开 Git 面板（Ctrl+Shift+G）"));
    connect(m_gitBranch, &QPushButton::clicked, this, &StatusBar::gitClicked);

    m_gitAdded = new QLabel(m_gitGroup);
    m_gitAdded->setObjectName("StatusGitAdded");
    m_gitDeleted = new QLabel(m_gitGroup);
    m_gitDeleted->setObjectName("StatusGitDeleted");
    m_gitDash = new QLabel(QStringLiteral("—"), m_gitGroup);
    m_gitDash->setObjectName("StatusGitDash");
    m_gitDash->hide();

    gitLayout->addWidget(m_gitBranch);
    gitLayout->addWidget(m_gitAdded);
    gitLayout->addWidget(m_gitDeleted);
    gitLayout->addWidget(m_gitDash);
    m_gitGroup->hide();

    m_gitSep = new QLabel(QStringLiteral("·"), this);
    m_gitSep->setObjectName("StatusMuted");
    m_gitSep->hide();

    // 诊断错误 / 警告计数按钮（点击打开底部 Problems 面板）
    m_problemsBtn = new QPushButton(QStringLiteral("0 错误 · 0 警告"), this);
    m_problemsBtn->setObjectName("StatusProblemsBtn");
    m_problemsBtn->setFlat(true);
    m_problemsBtn->setFocusPolicy(Qt::NoFocus);
    m_problemsBtn->setCursor(Qt::PointingHandCursor);
    m_problemsBtn->setIconSize({11, 11});
    m_problemsBtn->setToolTip(QStringLiteral("打开诊断面板（Problems）"));
    connect(m_problemsBtn, &QPushButton::clicked, this, &StatusBar::problemsClicked);

    m_problemsSep = new QLabel(QStringLiteral("·"), this);
    m_problemsSep->setObjectName("StatusMuted");

    m_message = new QLabel(this);
    m_message->setObjectName("StatusMessage");
    m_message->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    // 任务状态区（4.18 R1：显示活动任务终端运行状态/退出码或运行总数）
    m_taskGroup = new QWidget(this);
    m_taskGroup->setObjectName("StatusTaskGroup");
    auto* taskLayout = new QHBoxLayout(m_taskGroup);
    taskLayout->setContentsMargins(0, 0, 0, 0);
    taskLayout->setSpacing(5);

    m_taskDot = new QWidget(m_taskGroup);
    m_taskDot->setObjectName("StatusTaskDot");
    m_taskDot->setAttribute(Qt::WA_StyledBackground);
    m_taskDot->setFixedSize(6, 6);

    m_taskBtn = new QPushButton(m_taskGroup);
    m_taskBtn->setObjectName("StatusTaskBtn");
    m_taskBtn->setFlat(true);
    m_taskBtn->setFocusPolicy(Qt::NoFocus);
    m_taskBtn->setCursor(Qt::PointingHandCursor);
    connect(m_taskBtn, &QPushButton::clicked, this, &StatusBar::taskStatusClicked);
    taskLayout->addWidget(m_taskDot);
    taskLayout->addWidget(m_taskBtn);
    m_taskGroup->hide();

    m_taskSep = new QLabel(QStringLiteral("·"), this);
    m_taskSep->setObjectName("StatusMuted");
    m_taskSep->hide();

    // 语言服务状态区（收到 Lsp::statusChanged 后展示）
    m_lspGroup = new QWidget(this);
    m_lspGroup->setObjectName("StatusLspGroup");
    auto* lspLayout = new QHBoxLayout(m_lspGroup);
    lspLayout->setContentsMargins(0, 0, 0, 0);
    lspLayout->setSpacing(5);

    m_lspDot = new QWidget(m_lspGroup);
    m_lspDot->setObjectName("StatusLspDot");
    m_lspDot->setAttribute(Qt::WA_StyledBackground);
    m_lspDot->setFixedSize(6, 6);

    m_lspBtn = new QPushButton(m_lspGroup);
    m_lspBtn->setObjectName("StatusLspBtn");
    m_lspBtn->setFlat(true);
    m_lspBtn->setFocusPolicy(Qt::NoFocus);
    m_lspBtn->setCursor(Qt::PointingHandCursor);
    connect(m_lspBtn, &QPushButton::clicked, this, &StatusBar::lspStatusClicked);
    lspLayout->addWidget(m_lspDot);
    lspLayout->addWidget(m_lspBtn);
    m_lspGroup->hide();

    m_lspSep = new QLabel(QStringLiteral("·"), this);
    m_lspSep->setObjectName("StatusMuted");
    m_lspSep->hide();

    m_docGroup = new QWidget(this);
    auto* right = new QHBoxLayout(m_docGroup);
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(6);

    m_cursor = new QLabel(QStringLiteral("行 1, 列 1"), m_docGroup);
    m_cursor->setObjectName("StatusMono");

    m_encoding = new QLabel(QStringLiteral("UTF-8"), m_docGroup);
    m_encoding->setObjectName("StatusMono");

    m_eol = new QPushButton(QStringLiteral("LF"), m_docGroup);
    m_eol->setObjectName("StatusEol");
    m_eol->setFlat(true);
    m_eol->setFocusPolicy(Qt::NoFocus);
    m_eol->setCursor(Qt::PointingHandCursor);
    m_eol->setToolTip(QStringLiteral("点击转换换行符"));
    connect(m_eol, &QPushButton::clicked, this, &StatusBar::showEolMenu);

    m_language = new QLabel(QStringLiteral("纯文本"), m_docGroup);
    m_language->setObjectName("StatusItem");

    m_readOnly = new QLabel(QStringLiteral("只读"), m_docGroup);
    m_readOnly->setObjectName("StatusReadOnly");
    m_readOnly->hide();

    right->addWidget(m_cursor);
    right->addWidget(makeSep(m_docGroup));
    right->addWidget(m_encoding);
    right->addWidget(makeSep(m_docGroup));
    right->addWidget(m_eol);
    right->addWidget(makeSep(m_docGroup));
    right->addWidget(m_language);
    right->addWidget(m_readOnly);

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(10, 0, 10, 0);
    layout->setSpacing(8);
    layout->addWidget(m_gitGroup, 0);
    layout->addWidget(m_gitSep, 0);
    layout->addWidget(m_problemsBtn, 0);
    layout->addWidget(m_problemsSep, 0);
    layout->addWidget(m_message, 1);
    layout->addWidget(m_taskGroup, 0);
    layout->addWidget(m_taskSep, 0);
    layout->addWidget(m_lspGroup, 0);
    layout->addWidget(m_lspSep, 0);
    layout->addWidget(m_docGroup, 0);

    applyTheme(theme);
}

void StatusBar::showMessage(const QString& text)
{
    m_message->setText(text);
    m_message->setToolTip(text);
    // 保存失败不能与普通状态同样弱化；继续使用现有主题错误色和完整提示文本。
    m_message->setStyleSheet(
        text.startsWith(QStringLiteral("保存失败："))
            ? QStringLiteral("color: %1; font-weight: 600;").arg(m_theme.color("status-error").name())
            : QString());
}

QString StatusBar::message() const
{
    return m_message->text();
}

void StatusBar::setGitStatus(const QJsonObject& status)
{
    if (status.value(QStringLiteral("state")).toString() != QStringLiteral("ready")) {
        clearGitStatus();
        return;
    }

    const QString branch = status.value(QStringLiteral("branch")).toString();
    const bool detached = status.value(QStringLiteral("detached")).toBool();
    const qint64 ahead = status.value(QStringLiteral("ahead")).toInteger();
    const qint64 behind = status.value(QStringLiteral("behind")).toInteger();

    QString label = branch;
    if (ahead > 0)
        label += QStringLiteral(" ↑%1").arg(ahead);
    if (behind > 0)
        label += QStringLiteral(" ↓%1").arg(behind);
    m_gitBranch->setText(label);
    m_gitBranch->setToolTip(detached ? QStringLiteral("分离头指针：%1（点击打开 Git 面板）").arg(branch)
                                     : QStringLiteral("当前分支：%1（点击打开 Git 面板）").arg(branch));

    const QJsonValue added = status.value(QStringLiteral("added"));
    const QJsonValue deleted = status.value(QStringLiteral("deleted"));
    if (added.isNull() || deleted.isNull() || added.isUndefined() || deleted.isUndefined()) {
        m_gitAdded->hide();
        m_gitDeleted->hide();
        m_gitDash->setToolTip(status.value(QStringLiteral("countsPending")).toBool()
                                  ? QStringLiteral("正在统计相对 HEAD 的净行数")
                                  : status.value(QStringLiteral("countsError")).toString());
        m_gitDash->show();
    } else {
        m_gitAdded->setText(QStringLiteral("+%1").arg(added.toInteger()));
        m_gitDeleted->setText(QStringLiteral("−%1").arg(deleted.toInteger()));
        m_gitAdded->show();
        m_gitDeleted->show();
        m_gitDash->hide();
    }

    m_gitGroup->show();
    m_gitSep->show();
}

void StatusBar::clearGitStatus()
{
    m_gitGroup->hide();
    m_gitSep->hide();
}

void StatusBar::setDiagnosticCounts(int errors, int warnings)
{
    m_diagErrors = std::max(0, errors);
    m_diagWarnings = std::max(0, warnings);
    m_problemsBtn->setText(QStringLiteral("%1 错误 · %2 警告").arg(m_diagErrors).arg(m_diagWarnings));
    const QColor iconColor = m_diagErrors > 0     ? m_theme.color("status-error")
                             : m_diagWarnings > 0 ? m_theme.color("status-modified")
                                                  : m_theme.color("icon-secondary");
    m_problemsBtn->setIcon(icons::make("triangle-alert", iconColor, m_theme.color("fg-primary"), 11));
}

void StatusBar::setLspStatus(const QJsonObject& status)
{
    const QString state = status.value(QStringLiteral("state")).toString();
    const QString lang = status.value(QStringLiteral("language")).toString();
    if (state.isEmpty()) {
        if (!m_installingLanguages.isEmpty())
            return;
        m_lspState.clear();
        m_lspGroup->hide();
        m_lspSep->hide();
        m_taskSep->setVisible(m_taskGroup->isVisible() && m_docGroup->isVisible());
        return;
    }

    // 该语言（或共享同包的 C/C++）正在安装时，不让滞后的 missing 覆盖状态栏安装进度；收到 ready/starting 后恢复正常状态
    if (m_installingLanguages.contains(lang) && state == QStringLiteral("missing"))
        return;
    if (m_installingLanguages.contains(lang) &&
        (state == QStringLiteral("ready") || state == QStringLiteral("starting"))) {
        m_installingLanguages.remove(lang);
    }

    m_lspState = state;
    const QString msg = status.value(QStringLiteral("message")).toString();
    const QString root = status.value(QStringLiteral("root")).toString();

    QString stateText = state;
    if (state == QStringLiteral("starting"))
        stateText = QStringLiteral("启动中");
    else if (state == QStringLiteral("ready"))
        stateText = QStringLiteral("就绪");
    else if (state == QStringLiteral("missing"))
        stateText = QStringLiteral("未安装");
    else if (state == QStringLiteral("stopped"))
        stateText = QStringLiteral("已停止");
    else if (state == QStringLiteral("error"))
        stateText = QStringLiteral("错误");

    const QString langLabel = LspInstallToast::languageDisplayName(lang);
    const QString label = langLabel.isEmpty() ? QStringLiteral("LSP %1").arg(stateText)
                                              : QStringLiteral("LSP(%1) %2").arg(langLabel, stateText);
    m_lspBtn->setText(label);
    m_lspBtn->adjustSize();
    m_lspGroup->adjustSize();

    QStringList tipParts;
    tipParts << label;
    if (!root.isEmpty())
        tipParts << QStringLiteral("根目录：%1").arg(root);
    if (!msg.isEmpty())
        tipParts << msg;
    m_lspGroup->setToolTip(tipParts.join(QLatin1Char('\n')));
    m_lspBtn->setToolTip(m_lspGroup->toolTip());

    refreshLspDot();
    m_lspGroup->show();
    m_lspSep->setVisible(m_docGroup->isVisible());
    m_taskSep->setVisible(m_taskGroup->isVisible() && (m_lspGroup->isVisible() || m_docGroup->isVisible()));
}

void StatusBar::setLspInstallProgress(const QJsonObject& progress)
{
    const QString phase = progress.value(QStringLiteral("phase")).toString();
    const QString lang = progress.value(QStringLiteral("language")).toString();
    const QStringList langs = extractLanguages(progress, lang);
    const QString name = progress.value(QStringLiteral("name")).toString();
    const QString srv = name.isEmpty() ? LspInstallToast::languagesDisplayName(langs) : name;

    if (phase == QStringLiteral("completed")) {
        for (const QString& l : langs)
            m_installingLanguages.remove(l);
        m_lspState = QStringLiteral("starting");
        m_lspBtn->setText(QStringLiteral("LSP(%1) 启动中").arg(LspInstallToast::languagesDisplayName(langs)));
        m_lspBtn->adjustSize();
        m_lspGroup->adjustSize();
        m_lspGroup->setToolTip(QStringLiteral("%1 安装完成，正在启动语言服务").arg(srv));
        m_lspBtn->setToolTip(m_lspGroup->toolTip());
        refreshLspDot();
        m_lspGroup->show();
        m_lspSep->setVisible(m_docGroup->isVisible());
        m_taskSep->setVisible(m_taskGroup->isVisible() && (m_lspGroup->isVisible() || m_docGroup->isVisible()));
        return;
    }

    if (phase == QStringLiteral("failed")) {
        for (const QString& l : langs)
            m_installingLanguages.remove(l);
        m_lspState = QStringLiteral("error");
        const QString errMsg =
            progress.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString();
        const QString detail = errMsg.isEmpty() ? progress.value(QStringLiteral("message")).toString() : errMsg;
        m_lspBtn->setText(QStringLiteral("安装 %1 失败").arg(srv));
        m_lspBtn->adjustSize();
        m_lspGroup->adjustSize();
        m_lspGroup->setToolTip(detail.isEmpty() ? QStringLiteral("安装 %1 失败（点击查看详情）").arg(srv) : detail);
        m_lspBtn->setToolTip(m_lspGroup->toolTip());
        refreshLspDot();
        m_lspGroup->show();
        m_lspSep->setVisible(m_docGroup->isVisible());
        m_taskSep->setVisible(m_taskGroup->isVisible() && (m_lspGroup->isVisible() || m_docGroup->isVisible()));
        return;
    }

    for (const QString& l : langs)
        m_installingLanguages.insert(l);
    m_lspState = QStringLiteral("installing");
    const quint64 downloaded =
        quint64(std::max<qint64>(0, progress.value(QStringLiteral("downloadedBytes")).toInteger()));
    const QJsonValue totalVal = progress.value(QStringLiteral("totalBytes"));
    const qint64 total = (totalVal.isNull() || totalVal.isUndefined()) ? -1 : totalVal.toInteger(-1);

    QString label = QStringLiteral("正在安装 %1…").arg(srv);
    if (total > 0) {
        const int pct = std::clamp(int((downloaded * 100ULL) / quint64(total)), 0, 100);
        label = QStringLiteral("正在安装 %1… %2%").arg(srv).arg(pct);
    } else if (downloaded > 0) {
        label = QStringLiteral("正在安装 %1… %2").arg(srv, LspInstallToast::formatBytes(downloaded));
    }
    m_lspBtn->setText(label);
    m_lspBtn->adjustSize();
    m_lspGroup->adjustSize();
    const QString msg = progress.value(QStringLiteral("message")).toString();
    m_lspGroup->setToolTip(msg.isEmpty() ? label : QStringLiteral("%1\n%2").arg(label, msg));
    m_lspBtn->setToolTip(m_lspGroup->toolTip());

    refreshLspDot();
    m_lspGroup->show();
    m_lspSep->setVisible(m_docGroup->isVisible());
    m_taskSep->setVisible(m_taskGroup->isVisible() && (m_lspGroup->isVisible() || m_docGroup->isVisible()));
}

QString StatusBar::lspStatusText() const
{
    return m_lspGroup->isVisible() ? m_lspBtn->text() : QString();
}

void StatusBar::setTaskStatus(const QString& text, const QString& tone, const QString& tooltip)
{
    if (text.isEmpty()) {
        clearTaskStatus();
        return;
    }
    m_taskTone = tone;
    m_taskBtn->setText(text);
    m_taskBtn->adjustSize();
    m_taskGroup->adjustSize();
    m_taskGroup->setToolTip(tooltip);
    m_taskBtn->setToolTip(tooltip);
    refreshTaskDot();
    m_taskGroup->show();
    m_taskSep->setVisible(m_lspGroup->isVisible() || m_docGroup->isVisible());
}

void StatusBar::clearTaskStatus()
{
    m_taskTone.clear();
    m_taskBtn->clearFocus();
    m_taskBtn->setText({});
    m_taskGroup->hide();
    m_taskSep->hide();
}

QString StatusBar::taskStatusText() const
{
    return m_taskGroup->isVisible() ? m_taskBtn->text() : QString();
}

QString StatusBar::problemsText() const
{
    return m_problemsBtn->text();
}

void StatusBar::setCursorPosition(int line, int column)
{
    m_cursor->setText(QStringLiteral("行 %1, 列 %2").arg(line).arg(column));
}

void StatusBar::setDocumentInfo(const QString& encoding, bool bom, const QString& eol, const QString& language,
                                bool readOnly)
{
    m_docGroup->show();
    m_lspSep->setVisible(m_lspGroup->isVisible());
    m_taskSep->setVisible(m_taskGroup->isVisible() && (m_lspGroup->isVisible() || m_docGroup->isVisible()));
    m_encoding->setText(bom ? QStringLiteral("%1 BOM").arg(encoding) : encoding);
    m_currentEol = eol;
    m_eol->setText(eol);
    m_language->setText(language);
    m_readOnly->setVisible(readOnly);
}

void StatusBar::clearDocumentInfo()
{
    m_docGroup->hide();
    m_lspSep->hide();
    m_taskSep->setVisible(m_taskGroup->isVisible() && m_lspGroup->isVisible());
}

void StatusBar::applyTheme(const Theme& theme)
{
    m_theme = theme;
    m_gitBranch->setIcon(icons::make("git-branch", theme.color("icon-secondary"), theme.color("fg-primary"), 11));
    setDiagnosticCounts(m_diagErrors, m_diagWarnings);
    refreshLspDot();
    refreshTaskDot();
    showMessage(m_message->text());
}

void StatusBar::refreshTaskDot()
{
    const QColor dotColor = m_taskTone == QStringLiteral("running")   ? m_theme.color("status-info")
                            : m_taskTone == QStringLiteral("ok")      ? m_theme.color("status-added")
                            : m_taskTone == QStringLiteral("error")   ? m_theme.color("status-error")
                            : m_taskTone == QStringLiteral("stopped") ? m_theme.color("status-modified")
                                                                      : m_theme.color("fg-muted");
    m_taskDot->setStyleSheet(QStringLiteral("background: %1; border-radius: 3px;").arg(dotColor.name()));
}

void StatusBar::refreshLspDot()
{
    const QColor dotColor = m_lspState == QStringLiteral("ready")        ? m_theme.color("status-added")
                            : m_lspState == QStringLiteral("installing") ? m_theme.color("status-info")
                            : m_lspState == QStringLiteral("starting")   ? m_theme.color("status-modified")
                            : (m_lspState == QStringLiteral("error") || m_lspState == QStringLiteral("missing"))
                                ? m_theme.color("status-error")
                                : m_theme.color("fg-muted");
    m_lspDot->setStyleSheet(QStringLiteral("background: %1; border-radius: 3px;").arg(dotColor.name()));
}

void StatusBar::showEolMenu()
{
    QMenu menu(this);
    menu.setWindowFlags(menu.windowFlags() | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    menu.setAttribute(Qt::WA_TranslucentBackground);

    QAction* lf = menu.addAction(QStringLiteral("转换为 LF"));
    lf->setCheckable(true);
    lf->setChecked(m_currentEol == QStringLiteral("LF"));
    connect(lf, &QAction::triggered, this, [this] { emit eolChangeRequested(QStringLiteral("LF")); });

    QAction* crlf = menu.addAction(QStringLiteral("转换为 CRLF"));
    crlf->setCheckable(true);
    crlf->setChecked(m_currentEol == QStringLiteral("CRLF"));
    connect(crlf, &QAction::triggered, this, [this] { emit eolChangeRequested(QStringLiteral("CRLF")); });

    const QPoint pos = m_eol->mapToGlobal(QPoint(0, -menu.sizeHint().height() - 4));
    menu.exec(pos);
}

} // namespace kestrel
