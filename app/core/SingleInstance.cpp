#include "core/SingleInstance.h"

#include <QApplication>
#include <QDir>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QSaveFile>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QProcess>
#include <QWindow>
#include <QDeadlineTimer>
#include <QtEndian>
#include <filesystem>
#include <memory>
#include <utility>
#include <qt_windows.h>
#include <sddl.h>

#include "core/ExternalOpen.h"
#include "core/BackupStore.h"
#include "core/Session.h"

namespace kestrel {
namespace {
constexpr int kForwardTimeoutMs = 3000;
// 身份查询与构造在同一入口线程连续执行；保留失败详情，不增加公开错误接口。
thread_local QString identityFailure;

// 固定四字节大端长度，正文保持 JSON 的 Unicode 参数边界。
QByteArray frame(const QJsonObject& object)
{
    const auto body = QJsonDocument(object).toJson(QJsonDocument::Compact);
    QByteArray bytes(4, '\0');
    qToBigEndian(quint32(body.size()), bytes.data());
    bytes.append(body);
    return bytes;
}

// 只在完整帧到达后取正文，不因 readyRead 的分段方式改变消息。
bool takeFrame(QByteArray& pending, QByteArray& body)
{
    if (pending.size() < 4)
        return false;
    const auto length = qFromBigEndian<quint32>(pending.constData());
    if (quint64(pending.size() - 4) < length)
        return false;
    body = pending.mid(4, length);
    pending.remove(0, qsizetype(length) + 4);
    return true;
}

QString identityError(const char* operation)
{
    const DWORD error = GetLastError();
    identityFailure = QStringLiteral("%1失败（Win32 %2）").arg(QString::fromLatin1(operation)).arg(error);
    qWarning().noquote() << identityFailure;
    return {};
}
} // namespace

QString SingleInstance::serverName(const QString& instanceName)
{
    identityFailure.clear();
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return identityError("OpenProcessToken");
    const auto closeToken = qScopeGuard([&] { CloseHandle(token); });
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (!size)
        return identityError("GetTokenInformation");
    QByteArray user(size, '\0');
    if (!GetTokenInformation(token, TokenUser, user.data(), size, &size))
        return identityError("GetTokenInformation");
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid))
        return identityError("ConvertSidToStringSidW");
    const auto freeSid = qScopeGuard([&] { LocalFree(sid); });
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session))
        return identityError("ProcessIdToSessionId");
    return QStringLiteral("Kestrel-u%1-s%2-%3").arg(QString::fromWCharArray(sid)).arg(session).arg(instanceName);
}

SingleInstance::SingleInstance(QString serverName, QString lockDirectory, QObject* parent)
    : QObject(parent)
    , m_name(std::move(serverName))
    , m_namespace(m_name)
    , m_lockDirectory(std::move(lockDirectory))
    , m_launcher([](const QString& program, const QStringList& args, const QString& cwd) {
        return QProcess::startDetached(program, args, cwd);
    })
{
    if (m_name.isEmpty())
        m_error = identityFailure;
    m_dispatch.setSingleShot(true);
    connect(&m_dispatch, &QTimer::timeout, this, &SingleInstance::dispatch);
    // 外部唤起也是一次明确使用；即使系统没有授予前台焦点，也应更新路由的最后使用者。
    connect(this, &SingleInstance::activationRequested, this, &SingleInstance::becameActive);
    connect(qApp, &QGuiApplication::focusWindowChanged, this, [this](QWindow* window) {
        if (window && m_ready) becameActive();
    });
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] {
        m_stopping = true;
        m_dispatch.stop();
        if (m_server) m_server->close();
    });
}

SingleInstance::~SingleInstance()
{
    // 声明顺序保证锁最后释放；退出前文档和会话已经完成收尾。
    unregister();
}

QString SingleInstance::projectService(const QString& root) const
{
    return m_namespace + "-w" + BackupStore::workspaceKey(root);
}

QJsonArray SingleInstance::liveInstances()
{
    QJsonArray result;
    const QDir directory(m_lockDirectory);
    for (const auto& file : directory.entryList({m_namespace + "-w*.json"}, QDir::Files)) {
        QFile input(directory.filePath(file));
        if (!input.open(QIODevice::ReadOnly)) {
            m_error = QStringLiteral("不能读取窗口登记：%1：%2").arg(input.fileName(), input.errorString());
            return {};
        }
        const auto object = QJsonDocument::fromJson(input.readAll()).object();
        const auto name = file.chopped(5);
        if (object.value("serverName") != name || !object.value("root").isString() ||
            projectService(object.value("root").toString()) != name) {
            m_error = QStringLiteral("窗口登记无效：%1").arg(input.fileName());
            return {};
        }
        QLockFile lock(directory.filePath(name + ".lock"));
        lock.setStaleLockTime(0);
        if (lock.tryLock(0)) {
            input.close();
            QFile::remove(input.fileName());
        } else if (lock.error() == QLockFile::LockFailedError) {
            result.append(object);
        } else {
            m_error = QStringLiteral("不能核对窗口锁：%1（错误%2）").arg(lock.fileName()).arg(int(lock.error()));
            return {};
        }
    }
    return result;
}

bool SingleInstance::writeRegistration()
{
    return writeRegistration(m_name, m_root);
}

bool SingleInstance::writeRegistration(const QString& name, const QString& root)
{
    const auto bytes = QJsonDocument(QJsonObject{{"pid", QCoreApplication::applicationPid()}, {"root", root},
        {"serverName", name}, {"lastActive", QDateTime::currentMSecsSinceEpoch()}}).toJson(QJsonDocument::Compact);
    QSaveFile file(QDir(m_lockDirectory).filePath(name + ".json"));
    if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit()) return true;
    m_error = QStringLiteral("不能登记项目窗口：%1：%2").arg(file.fileName(), file.errorString());
    return false;
}

void SingleInstance::becameActive()
{
    if (m_lock && m_lock->isLocked() && !writeRegistration()) emit message(m_error);
}

bool SingleInstance::listen()
{
    m_server = std::make_unique<QLocalServer>();
    connect(m_server.get(), &QLocalServer::newConnection, this, &SingleInstance::acceptConnections);
    if (!m_server->listen(m_name)) {
        m_error = QStringLiteral("实例监听失败：%1：%2").arg(m_name, m_server->errorString());
        return false;
    }
    return writeRegistration();
}

void SingleInstance::unregister()
{
    if (m_server) m_server->close();
    if (m_lock && m_lock->isLocked()) {
        QFile::remove(QDir(m_lockDirectory).filePath(m_name + ".json"));
        m_lock->unlock();
    }
}

SingleInstance::StartResult SingleInstance::start(const QString& cwd, const QStringList& args, const QString& fallbackRoot)
{
    Q_ASSERT(!m_started);
    m_started = true;
    if (m_name.isEmpty()) {
        if (m_error.isEmpty())
            m_error = QStringLiteral("无法读取当前用户或登录会话，未启动实例");
        return StartResult::Failed;
    }
    // 两个冷启动进程可同时创建父目录；标准库把竞争者已建好的目录视为成功。
    std::error_code directoryError;
    std::filesystem::create_directories(m_lockDirectory.toStdWString(), directoryError);
    if (directoryError) {
        m_error = QStringLiteral("不能建立实例目录：%1：%2")
                      .arg(m_lockDirectory, QString::fromLocal8Bit(directoryError.message()));
        return StartResult::Failed;
    }
    // 旧版还活着时不能并发改写它不支持合并的state。
    QLockFile legacy(QDir(m_lockDirectory).filePath(m_namespace + ".lock"));
    legacy.setStaleLockTime(0);
    if (QFileInfo::exists(legacy.fileName()) && !legacy.tryLock(0)) {
        m_error = QStringLiteral("请先正常退出旧版Kestrel：%1").arg(m_namespace);
        return StartResult::Failed;
    }
    if (legacy.isLocked()) legacy.unlock();
    const auto path = externalOpenPath(cwd, args);
    const bool emptyWindow = args.contains("--new-window");
    const QDeadlineTimer deadline(kForwardTimeoutMs);
    for (;;) {
        m_error.clear();
        m_root.clear();
        bool routed = false;
        if (!path.isEmpty() && QFileInfo(path).isDir()) {
            m_root = QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath()));
        } else if (!emptyWindow) {
            const auto windows = liveInstances();
            if (!m_error.isEmpty()) return StartResult::Failed;
            QJsonObject best;
            int longest = -1;
            const auto file = Session::workspacePath(path);
            for (const auto& value : windows) {
                const auto window = value.toObject();
                const auto root = Session::workspacePath(window.value("root").toString());
                const bool contains = !path.isEmpty() && !root.isEmpty() &&
                    (file == root || file.startsWith(root.endsWith('/') ? root : root + '/'));
                const int length = contains ? int(root.size()) : 0;
                if (length > longest || (length == longest &&
                    (window.value("lastActive").toInteger() > best.value("lastActive").toInteger() ||
                     (window.value("lastActive") == best.value("lastActive") && window.value("serverName").toString() > best.value("serverName").toString())))) {
                    best = window;
                    longest = length;
                }
            }
            if (!best.isEmpty()) { m_root = best.value("root").toString(); routed = true; }
            else if (path.isEmpty() && QFileInfo(fallbackRoot).isDir()) m_root = QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(fallbackRoot).absoluteFilePath()));
        }
        m_name = projectService(m_root);
        m_lock = std::make_unique<QLockFile>(QDir(m_lockDirectory).filePath(m_name + ".lock"));
        m_lock->setStaleLockTime(0);
        const QJsonObject request{{"type", path.isEmpty() || QFileInfo(path).isDir() ? "activate" : "open"},
            {"workspaceKey", BackupStore::workspaceKey(m_root)}, {"cwd", cwd}, {"args", QJsonArray::fromStringList(args)}};
        if (!m_lock->tryLock(0)) {
            if (m_lock->error() == QLockFile::LockFailedError) {
                const auto result = forward(m_name, request, m_lock.get(), int(deadline.remainingTime()));
                if (result == StartResult::Primary && routed) {
                    // 文件/无参目标已退出或切换，重新找最后活动者；不能擅自复活旧项目。
                    m_lock.reset();
                    if (!deadline.hasExpired()) continue;
                    m_error = QStringLiteral("窗口路由超时，未交付打开请求：%1").arg(path);
                    return StartResult::Failed;
                }
                return result == StartResult::Primary ? (listen() ? result : StartResult::Failed) : result;
            }
            m_error = QStringLiteral("不能取得实例锁：%1（错误%2）").arg(m_lock->fileName()).arg(int(m_lock->error()));
            return StartResult::Failed;
        }
        if (routed) {
            m_lock.reset();
            if (!deadline.hasExpired()) continue;
            m_error = QStringLiteral("窗口路由超时，未交付打开请求：%1").arg(path);
            return StartResult::Failed;
        }
        return listen() ? StartResult::Primary : StartResult::Failed;
    }
}

QString SingleInstance::errorString() const
{
    return m_error;
}

void SingleInstance::watchWindow(QWidget* window)
{
    // lastWindowClosed在主窗口的closeEvent确认之后发出，此时仍可决定恢复窗口。
    qApp->setQuitOnLastWindowClosed(false);
    connect(qApp, &QGuiApplication::lastWindowClosed, window, [this, window] {
        if (m_paused) {
            window->show();
            emit message(QStringLiteral("正在切换项目，请完成后再关闭窗口"));
            return;
        }
        if (m_confirmingExit)
            return;
        m_confirmingExit = true;
        const auto reset = qScopeGuard([this] { m_confirmingExit = false; });
        if (!m_pending.isEmpty()) {
            QMessageBox dialog(QMessageBox::Warning, QStringLiteral("Kestrel"), {}, QMessageBox::NoButton, window);
            auto* resume = dialog.addButton(QStringLiteral("继续打开"), QMessageBox::RejectRole);
            auto* quit = dialog.addButton(QStringLiteral("仍然退出"), QMessageBox::DestructiveRole);
            dialog.setDefaultButton(resume);
            dialog.setEscapeButton(resume);
            const auto update = [&] {
                QStringList paths;
                for (const auto& request : m_pending) {
                    const auto path = externalOpenPath(request.cwd, request.args);
                    paths.append(path.isEmpty() ? QStringLiteral("（仅唤起窗口）") : path);
                }
                dialog.setText(QStringLiteral("还有 %1 条外部打开请求尚未处理。是否仍然退出？").arg(paths.size()));
                dialog.setInformativeText(QStringLiteral("完整路径可展开详情查看。继续打开不会丢弃这些请求。"));
                dialog.setDetailedText(paths.join('\n'));
            };
            connect(this, &SingleInstance::pendingChanged, &dialog, update);
            update();
            dialog.exec();
            if (dialog.clickedButton() != quit) {
                window->show();
                emit activationRequested();
                m_dispatch.start(0);
                return;
            }
        }
        // 选择和停止接收在同一UI线程步骤完成，不能在确认后再ACK一条未列出的请求。
        m_stopping = true;
        m_dispatch.stop();
        m_server->close();
        m_pending.clear();
        const auto completed = [this, window](const QString& error) {
            if (!error.isEmpty()) {
                m_stopping = false;
                if (!m_server->listen(m_name)) emit message(m_server->errorString());
                window->show();
                emit message(error);
                return;
            }
            unregister();
            QCoreApplication::quit();
        };
        if (m_closeHandler) m_closeHandler(completed);
        else completed({});
    });
}

void SingleInstance::setCloseHandler(std::function<void(std::function<void(const QString&)>)> handler)
{
    m_closeHandler = std::move(handler);
}

SingleInstance::Reservation SingleInstance::reserveProject(const QString& root)
{
    Q_ASSERT(!m_reservedLock);
    m_reservedRoot = QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(root).absoluteFilePath()));
    const auto name = projectService(m_reservedRoot);
    m_reservedLock = std::make_unique<QLockFile>(QDir(m_lockDirectory).filePath(name + ".lock"));
    m_reservedLock->setStaleLockTime(0);
    if (m_reservedLock->tryLock(0)) return Reservation::Acquired;
    if (m_reservedLock->error() == QLockFile::LockFailedError) {
        const auto result = forward(name, {{"type", "activate"}, {"workspaceKey", BackupStore::workspaceKey(root)}}, m_reservedLock.get());
        if (result == StartResult::Primary) return Reservation::Acquired;
        cancelProject();
        if (result == StartResult::Forwarded) return Reservation::ActivatedOther;
    } else {
        m_error = QStringLiteral("不能预留项目锁：%1（错误%2）").arg(root).arg(int(m_reservedLock->error()));
        cancelProject();
    }
    return Reservation::Failed;
}

bool SingleInstance::pauseForSwitch(QWidget* parent)
{
    if (!m_pending.isEmpty()) {
        QStringList paths;
        for (const auto& request : m_pending) paths.append(externalOpenPath(request.cwd, request.args));
        QMessageBox dialog(QMessageBox::Warning, "Kestrel", QStringLiteral("还有外部打开请求尚未处理"), QMessageBox::NoButton, parent);
        auto* resume = dialog.addButton(QStringLiteral("继续打开"), QMessageBox::RejectRole);
        auto* discard = dialog.addButton(QStringLiteral("仍然切换"), QMessageBox::DestructiveRole);
        dialog.setDefaultButton(resume);
        dialog.setDetailedText(paths.join('\n'));
        // 对话框期间仍接收；用户确认后同一线程冻结，不漏掉后来ACK的请求。
        connect(this, &SingleInstance::pendingChanged, &dialog, [&] {
            QStringList latest;
            for (const auto& request : m_pending) latest.append(externalOpenPath(request.cwd, request.args));
            dialog.setDetailedText(latest.join('\n'));
        });
        dialog.exec();
        if (dialog.clickedButton() != discard) {
            m_dispatch.start(0);
            return false;
        }
        m_pending.clear();
    }
    m_paused = true;
    return true;
}

bool SingleInstance::prepareProject()
{
    Q_ASSERT(m_reservedLock && m_reservedLock->isLocked());
    const auto name = projectService(m_reservedRoot);
    m_reservedServer = std::make_unique<QLocalServer>();
    if (!m_reservedServer->listen(name)) {
        m_error = QStringLiteral("项目监听失败：%1：%2").arg(name, m_reservedServer->errorString());
        return false;
    }
    // 目标还在预留期：不发送问候/ACK，直到旧会话和状态提交完成。
    return writeRegistration(name, m_reservedRoot);
}

bool SingleInstance::commitProject()
{
    Q_ASSERT(m_reservedLock && m_reservedLock->isLocked() && m_reservedServer && m_reservedServer->isListening());
    m_server->close();
    QFile::remove(QDir(m_lockDirectory).filePath(m_name + ".json"));
    m_name = projectService(m_reservedRoot);
    m_root = m_reservedRoot;
    m_lock = std::move(m_reservedLock);
    m_server = std::move(m_reservedServer);
    connect(m_server.get(), &QLocalServer::newConnection, this, &SingleInstance::acceptConnections);
    m_reservedRoot.clear();
    m_paused = false;
    // 预留期间连接可能已进入server队列，不能只等下一次newConnection。
    acceptConnections();
    qInfo().noquote() << "项目窗口切换" << QCoreApplication::applicationPid() << m_root << m_name;
    return true;
}

void SingleInstance::cancelProject()
{
    if (m_reservedLock && m_reservedLock->isLocked())
        QFile::remove(QDir(m_lockDirectory).filePath(projectService(m_reservedRoot) + ".json"));
    m_reservedServer.reset();
    m_reservedLock.reset();
    m_reservedRoot.clear();
    m_paused = false;
    m_dispatch.start(0);
}

SingleInstance::ProcessLauncher SingleInstance::setProcessLauncher(ProcessLauncher launcher)
{
    Q_ASSERT(launcher);
    return std::exchange(m_launcher, std::move(launcher));
}

void SingleInstance::openInNewWindow(const QString& path)
{
    QStringList args{"--instance-name", m_namespace.section('-', -1)};
    // 实例名允许含连字符，前缀只在serverName生成处组装，不从末段反解。
    const auto prefix = serverName(QString{});
    args[1] = m_namespace.mid(prefix.size());
    if (path.isEmpty()) args.append("--new-window");
    else args.append(QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath())));
    if (!m_launcher(QCoreApplication::applicationFilePath(), args, QDir::currentPath()))
        emit message(QStringLiteral("无法启动新窗口：%1").arg(path));
}

SingleInstance::StartResult SingleInstance::forward(const QString& name, const QJsonObject& request, QLockFile* takeover, int timeoutMs)
{
    QLocalSocket socket;
    QEventLoop loop;
    QTimer timeout, retry;
    timeout.setSingleShot(true);
    retry.setSingleShot(true);
    retry.setInterval(25);
    QByteArray pending;
    bool connected = false, sent = false, accepted = false, primary = false;
    m_error = QStringLiteral("未确认已有实例是否收到请求：%1").arg(name);
    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    connect(&socket, &QLocalSocket::connected, &loop, [&] { connected = true; });
    connect(&retry, &QTimer::timeout, &loop, [&] {
        socket.abort();
        // 旧进程可能已关管道但尚未释放锁；每次重连先尝试接管。
        if (takeover && takeover->tryLock(0)) {
            primary = true;
            loop.quit();
            return;
        }
        if (takeover && takeover->error() != QLockFile::LockFailedError) {
            m_error = QStringLiteral("不能取得实例锁：%1（错误 %2）").arg(takeover->fileName()).arg(int(takeover->error()));
            loop.quit();
            return;
        }
        socket.connectToServer(name);
    });
    connect(&socket, &QLocalSocket::errorOccurred, &loop, [&](QLocalSocket::LocalSocketError error) {
        // 首实例已拿到锁但尚未 listen 的短窗口，只在连接阶段等待。
        if (!connected && (error == QLocalSocket::ServerNotFoundError || error == QLocalSocket::ConnectionRefusedError))
            retry.start();
        else {
            m_error += QStringLiteral("：%1").arg(socket.errorString());
            loop.quit();
        }
    });
    connect(&socket, &QLocalSocket::readyRead, &loop, [&] {
        pending.append(socket.readAll());
        QByteArray body;
        if (!takeFrame(pending, body))
            return;
        QJsonParseError error;
        const auto message = QJsonDocument::fromJson(body, &error);
        if (error.error != QJsonParseError::NoError || !message.isObject()) {
            m_error += QStringLiteral("：实例回复不是 JSON 对象");
            loop.quit();
            return;
        }
        const auto object = message.object();
        if (!sent) {
            const auto pid = object.value("pid").toInteger();
            if (pid <= 0 || quint64(pid) > MAXDWORD) {
                m_error += QStringLiteral("：实例问候缺少有效 PID");
                loop.quit();
                return;
            }
            if (!AllowSetForegroundWindow(DWORD(pid)))
                qWarning() << "AllowSetForegroundWindow 未获授权，仍转发打开请求，Win32" << GetLastError();
            sent = true;
            socket.write(frame(request));
        } else {
            accepted = object.value("accepted").isBool() && object.value("accepted").toBool();
            if (!accepted)
                m_error += QStringLiteral("：%1").arg(object.value("error").toString());
            loop.quit();
        }
    });
    connect(&socket, &QLocalSocket::disconnected, &loop, &QEventLoop::quit);
    timeout.start(timeoutMs);
    socket.connectToServer(name);
    loop.exec();
    retry.stop();
    socket.abort();
    return primary ? StartResult::Primary : accepted ? StartResult::Forwarded : StartResult::Failed;
}

void SingleInstance::acceptConnections()
{
    while (auto* socket = m_server->nextPendingConnection()) {
        auto* timeout = new QTimer(socket);
        timeout->setSingleShot(true);
        connect(timeout, &QTimer::timeout, socket, &QLocalSocket::abort);
        timeout->start(kForwardTimeoutMs);
        // 每个连接只收一条正文；先挂信号再读取已经缓冲的 Windows 管道数据。
        auto pending = std::make_shared<QByteArray>();
        auto received = std::make_shared<bool>(false);
        const auto read = [this, socket, pending, received] {
            if (*received)
                return;
            pending->append(socket->readAll());
            QByteArray body;
            if (!takeFrame(*pending, body))
                return;
            *received = true;
            QJsonParseError error;
            const auto json = QJsonDocument::fromJson(body, &error);
            QString reason;
            Request request;
            if (error.error != QJsonParseError::NoError || !json.isObject())
                reason = QStringLiteral("打开请求不是 JSON 对象");
            else {
                const auto object = json.object();
                const auto type = object.value("type").toString();
                if (m_stopping || m_paused)
                    reason = QStringLiteral("窗口正在切换项目或退出，请稍后重试");
                else if (object.value("workspaceKey").toString() != BackupStore::workspaceKey(m_root))
                    reason = QStringLiteral("目标窗口的项目已改变，未接收打开请求");
                else if (type != "open" && type != "activate")
                    reason = QStringLiteral("未知的窗口请求类型");
                else if (type == "activate") {
                    request.cwd = QDir::currentPath();
                } else if (!object.value("cwd").isString() || !QDir::isAbsolutePath(object.value("cwd").toString()) ||
                    !object.value("args").isArray())
                    reason = QStringLiteral("打开请求需要绝对 cwd 和字符串参数数组");
                else {
                    request.cwd = object.value("cwd").toString();
                    for (const auto& arg : object.value("args").toArray()) {
                        if (!arg.isString()) {
                            reason = QStringLiteral("打开请求的参数不是字符串");
                            break;
                        }
                        request.args.append(arg.toString());
                    }
                }
            }
            if (!reason.isEmpty()) {
                socket->write(frame({{"accepted", false}, {"error", reason}}));
                socket->disconnectFromServer();
                return;
            }
            m_pending.enqueue(std::move(request));
            emit pendingChanged();
            socket->write(frame({{"accepted", true}}));
            socket->disconnectFromServer();
            if (m_ready && !m_confirmingExit) {
                emit activationRequested();
                m_dispatch.start(0);
            }
        };
        connect(socket, &QLocalSocket::readyRead, this, read);
        connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        socket->write(frame({{"pid", qint64(QCoreApplication::applicationPid())}}));
        read();
    }
}

void SingleInstance::setReady()
{
    Q_ASSERT(m_started && m_lock && m_lock->isLocked() && !m_ready);
    m_ready = true;
    if (!m_pending.isEmpty()) {
        emit activationRequested();
        m_dispatch.start(0);
    }
}

void SingleInstance::dispatch()
{
    if (m_stopping || m_paused || m_confirmingExit || !m_ready || m_dispatching || m_pending.isEmpty())
        return;
    if (QApplication::activeModalWidget()) {
        // 保存确认可能运行嵌套事件循环，打开动作等它关闭，前置已立即交付。
        m_dispatch.start(25);
        return;
    }
    m_dispatching = true;
    const auto request = m_pending.dequeue();
    emit openRequested(request.cwd, request.args);
    m_dispatching = false;
    if (!m_pending.isEmpty())
        m_dispatch.start(0);
}

} // namespace kestrel
