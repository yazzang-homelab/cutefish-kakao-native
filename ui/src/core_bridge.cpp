#include "core_bridge.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "base/event_loop.h"
#include "kakao_core.h"
#include "ui/application.h"

namespace cutefish_kakao {

namespace {

std::string defaultDaemonSocketPath()
{
    if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && *xdg) {
        return std::string(xdg) + "/cutefish-kakao.sock";
    }
    return "/tmp/cutefish-kakao-" + std::to_string(static_cast<unsigned long>(::geteuid())) + ".sock";
}

} // namespace

CoreBridge::CoreBridge(cutefish::ui::Application& app,
                       const std::string& configDir,
                       bool demoMode,
                       const std::string& daemonSocket,
                       bool standalone)
    : m_app(app)
{
    if (!daemonSocket.empty()) {
        m_isDaemonMode = true;
        m_daemonSocketPath = daemonSocket;
        if (!connectDaemon(daemonSocket)) {
            std::cerr << "[CoreBridge] failed to connect to daemon socket: " << daemonSocket
                      << "; scheduling reconnect\n";
            startReconnectTimer();
        }
        return;
    }

    if (!standalone && !demoMode) {
        const std::string autoSock = defaultDaemonSocketPath();
        if (connectDaemon(autoSock)) {
            m_isDaemonMode = true;
            m_daemonSocketPath = autoSock;
            std::cerr << "[CoreBridge] attached to daemon socket: " << autoSock << "\n";
            return;
        }
    }

    initEmbedded(configDir, demoMode);
}

CoreBridge::~CoreBridge()
{
    *m_alive = false;
    stopReconnectTimer();
    if (m_watchId > 0) {
        m_app.loop().unwatch(m_watchId);
        m_watchId = 0;
    }
    if (m_sockFd >= 0) {
        ::close(m_sockFd);
        m_sockFd = -1;
    }
    if (m_core) {
        kakao_core_destroy(m_core);
        m_core = nullptr;
    }
}

bool CoreBridge::initEmbedded(const std::string& configDir, bool demoMode)
{
    m_core = kakao_core_create(configDir.empty() ? nullptr : configDir.c_str(), demoMode ? 1 : 0);
    if (!m_core) {
        std::cerr << "[CoreBridge] kakao_core_create failed\n";
        return false;
    }

    m_efd = kakao_core_event_fd(m_core);
    if (m_efd >= 0) {
        m_watchId = m_app.loop().watch(m_efd, EPOLLIN, [this](uint32_t) {
            drainEvents();
        });
    }
    return true;
}

bool CoreBridge::connectDaemon(const std::string& socketPath)
{
    sockaddr_un addr{};
    if (socketPath.empty() || socketPath.size() >= sizeof(addr.sun_path)) {
        return false;
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socketPath.c_str(), socketPath.size() + 1);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        ::close(fd);
        return false;
    }

    m_sockFd = fd;
    m_watchId = m_app.loop().watch(
        m_sockFd,
        EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR,
        [this](uint32_t events) { onSocketReady(events); });

    if (m_watchId == 0) {
        ::close(m_sockFd);
        m_sockFd = -1;
        return false;
    }

    Json hello = Json::object();
    hello.set("cmd", "hello");
    hello.set("client_id", "cutefish-kakao-ui-" + std::to_string(static_cast<long>(::getpid())));
    hello.set("role", "ui");
    send(hello);
    return true;
}

bool CoreBridge::send(const Json& cmd)
{
    return sendRaw(cmd.dump());
}

bool CoreBridge::sendRaw(std::string jsonLine)
{
    if (m_core) {
        kakao_core_send_command(m_core, jsonLine.c_str());
        return true;
    }
    if (m_sockFd >= 0) {
        m_writeBuf.append(jsonLine);
        m_writeBuf.push_back('\n');
        flushWriteBuffer();
        return true;
    }
    std::cerr << "[CoreBridge] send dropped: socket disconnected\n";
    return false;
}

void CoreBridge::drainEvents()
{
    if (!m_core) return;
    if (m_efd >= 0) {
        uint64_t val = 0;
        while (::read(m_efd, &val, sizeof(val)) == sizeof(val)) {}
    }

    while (char* raw = kakao_core_poll_event(m_core)) {
        std::string str(raw);
        kakao_core_free_string(raw);
        Json parsed;
        if (Json::parse(str, parsed) && onEvent) {
            onEvent(parsed);
        }
    }
}

void CoreBridge::onSocketReady(uint32_t events)
{
    if (m_sockFd < 0) return;

    if (events & EPOLLOUT) {
        flushWriteBuffer();
        if (m_sockFd < 0) return;
    }

    if (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
        char buf[8192];
        bool eof = false;
        while (true) {
            const ssize_t n = ::recv(m_sockFd, buf, sizeof(buf), 0);
            if (n > 0) {
                m_readBuf.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                eof = true;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                drainSocketLines();
                handleSocketDisconnect("cutefish-kakaod 소켓 읽기 오류");
                return;
            }
        }

        drainSocketLines();
        if (eof || (events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))) {
            handleSocketDisconnect("cutefish-kakaod 데몬 연결이 종료되었습니다.");
        }
    }
}

void CoreBridge::drainSocketLines()
{
    size_t pos = 0;
    while (true) {
        const size_t nl = m_readBuf.find('\n', pos);
        if (nl == std::string::npos) {
            if (pos > 0) {
                m_readBuf.erase(0, pos);
            }
            break;
        }
        const std::string line = m_readBuf.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.empty()) continue;

        Json parsed;
        if (!Json::parse(line, parsed)) continue;
        const std::string kind = parsed.at("event").asString();
        if (kind == "hello_ack") continue;
        if (kind == "response") {
            if (!parsed.at("ok").asBool(true)) {
                const std::string err = parsed.at("error").asString();
                const std::string detail = parsed.at("detail").asString();
                std::cerr << "[CoreBridge] daemon error response: error=" << err
                          << " detail=" << detail << "\n";
                if (onEvent) {
                    Json toast = Json::object();
                    toast.set("event", "toast");
                    toast.set("level", "error");
                    toast.set("message", detail.empty() ? ("데몬 오류: " + err) : ("데몬 오류: " + detail));
                    onEvent(toast);
                }
            }
            continue;
        }
        if (onEvent) {
            onEvent(parsed);
        }
    }
}

void CoreBridge::flushWriteBuffer()
{
    while (m_sockFd >= 0 && m_writeOffset < m_writeBuf.size()) {
        const size_t remaining = m_writeBuf.size() - m_writeOffset;
        const ssize_t n = ::send(m_sockFd, m_writeBuf.data() + m_writeOffset, remaining, MSG_NOSIGNAL);
        if (n > 0) {
            m_writeOffset += static_cast<size_t>(n);
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            handleSocketDisconnect("cutefish-kakaod 소켓 전송 오류");
            return;
        }
    }
    if (m_writeOffset >= m_writeBuf.size()) {
        m_writeBuf.clear();
        m_writeOffset = 0;
    } else if (m_writeOffset >= (1024 * 1024) && m_writeOffset * 2 >= m_writeBuf.size()) {
        m_writeBuf.erase(0, m_writeOffset);
        m_writeOffset = 0;
    }
    updateSocketWatch();
}

void CoreBridge::updateSocketWatch()
{
    if (m_sockFd < 0 || m_watchId <= 0) return;
    uint32_t ev = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
    if (m_writeOffset < m_writeBuf.size()) {
        ev |= EPOLLOUT;
    }
    m_app.loop().setWatchEvents(m_watchId, ev);
}

void CoreBridge::startReconnectTimer()
{
    if (m_reconnectTimerId > 0 || m_daemonSocketPath.empty()) return;
    std::weak_ptr<bool> weakAlive = m_alive;
    m_reconnectTimerId = m_app.loop().startTimer(std::chrono::seconds(3), true, [this, weakAlive]() {
        if (weakAlive.expired()) return;
        if (m_sockFd >= 0) {
            stopReconnectTimer();
            return;
        }
        if (connectDaemon(m_daemonSocketPath)) {
            stopReconnectTimer();
            if (onReconnected) {
                onReconnected();
            }
        }
    });
}

void CoreBridge::stopReconnectTimer()
{
    if (m_reconnectTimerId > 0) {
        m_app.loop().stopTimer(m_reconnectTimerId);
        m_reconnectTimerId = 0;
    }
}

void CoreBridge::handleSocketDisconnect(const std::string& reason)
{
    if (m_watchId > 0) {
        m_app.loop().unwatch(m_watchId);
        m_watchId = 0;
    }
    if (m_sockFd >= 0) {
        ::close(m_sockFd);
        m_sockFd = -1;
    }
    m_readBuf.clear();
    m_writeBuf.clear();
    m_writeOffset = 0;

    if (m_isDaemonMode && !m_daemonSocketPath.empty()) {
        if (onEvent) {
            Json conn = Json::object();
            conn.set("event", "connection_state");
            conn.set("state", "reconnecting");
            conn.set("detail", reason + " (3초 후 재연결 시도...)");
            onEvent(conn);
        }
        startReconnectTimer();
        return;
    }

    if (onEvent) {
        Json conn = Json::object();
        conn.set("event", "connection_state");
        conn.set("state", "disconnected");
        conn.set("detail", reason);
        onEvent(conn);

        Json toast = Json::object();
        toast.set("event", "toast");
        toast.set("level", "error");
        toast.set("message", reason);
        onEvent(toast);
    }
}

} // namespace cutefish_kakao
