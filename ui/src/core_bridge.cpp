#include "core_bridge.h"

#include <cerrno>
#include <iostream>
#include <sys/epoll.h>
#include <unistd.h>

#include "base/event_loop.h"
#include "kakao_core.h"
#include "ui/application.h"

namespace cutefish_kakao {

CoreBridge::CoreBridge(cutefish::ui::Application& app, const std::string& configDir, bool demoMode)
    : m_app(app)
{
    m_core = kakao_core_create(configDir.empty() ? nullptr : configDir.c_str(), demoMode ? 1 : 0);
    if (!m_core) {
        std::cerr << "[CoreBridge] kakao_core_create failed\n";
        return;
    }

    m_efd = kakao_core_event_fd(m_core);
    if (m_efd >= 0) {
        m_watchId = m_app.loop().watch(m_efd, EPOLLIN, [this](uint32_t) {
            drainEvents();
        });
    }
}

CoreBridge::~CoreBridge()
{
    if (m_watchId > 0) {
        m_app.loop().unwatch(m_watchId);
        m_watchId = 0;
    }
    if (m_core) {
        kakao_core_destroy(m_core);
        m_core = nullptr;
    }
}

void CoreBridge::send(const Json& cmd)
{
    if (!m_core) return;
    const std::string payload = cmd.dump();
    kakao_core_send_command(m_core, payload.c_str());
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

} // namespace cutefish_kakao
