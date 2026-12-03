#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "json.h"

struct KakaoCore;

namespace cutefish::ui {
class Application;
}

namespace cutefish_kakao {

class CoreBridge
{
public:
    CoreBridge(cutefish::ui::Application& app,
               const std::string& configDir,
               bool demoMode,
               const std::string& daemonSocket = {},
               bool standalone = false);
    ~CoreBridge();

    CoreBridge(const CoreBridge&) = delete;
    CoreBridge& operator=(const CoreBridge&) = delete;

    bool isValid() const { return m_core != nullptr || m_sockFd >= 0 || m_isDaemonMode; }
    bool isDaemonMode() const { return m_isDaemonMode; }
    bool send(const Json& cmd);
    bool sendRaw(std::string jsonLine);

    std::function<void(const Json&)> onEvent;
    std::function<void()> onReconnected;

private:
    bool initEmbedded(const std::string& configDir, bool demoMode);
    bool connectDaemon(const std::string& socketPath);
    void startReconnectTimer();
    void stopReconnectTimer();
    void drainEvents();
    void onSocketReady(uint32_t events);
    void drainSocketLines();
    void flushWriteBuffer();
    void updateSocketWatch();
    void handleSocketDisconnect(const std::string& reason);

    cutefish::ui::Application& m_app;
    KakaoCore* m_core = nullptr;
    int m_efd = -1;
    int m_sockFd = -1;
    int m_watchId = 0;
    int m_reconnectTimerId = 0;
    bool m_isDaemonMode = false;
    std::string m_daemonSocketPath;
    std::string m_readBuf;
    std::string m_writeBuf;
    size_t m_writeOffset = 0;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish_kakao
