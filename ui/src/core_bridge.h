#pragma once

#include <functional>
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
    CoreBridge(cutefish::ui::Application& app, const std::string& configDir, bool demoMode);
    ~CoreBridge();

    CoreBridge(const CoreBridge&) = delete;
    CoreBridge& operator=(const CoreBridge&) = delete;

    bool isValid() const { return m_core != nullptr; }
    void send(const Json& cmd);

    std::function<void(const Json&)> onEvent;

private:
    void drainEvents();

    cutefish::ui::Application& m_app;
    KakaoCore* m_core = nullptr;
    int m_efd = -1;
    int m_watchId = 0;
};

} // namespace cutefish_kakao
