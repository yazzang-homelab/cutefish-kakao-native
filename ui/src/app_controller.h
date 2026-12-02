#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "chat_window.h"
#include "core_bridge.h"
#include "login_window.h"
#include "main_window.h"
#include "ui/application.h"
#include "ui/menu.h"
#include "ui/status_item.h"

namespace cutefish_kakao {

class AppController
{
public:
    AppController(cutefish::ui::Application& app,
                  const std::string& configDir,
                  bool demoMode,
                  bool openDemoRooms);
    ~AppController();

    bool isValid() const { return m_bridge.isValid(); }
    void start();
    void openChatRoom(int64_t chatId);

private:
    void handleCoreEvent(const Json& ev);
    void setupStatusItem();
    void updateStatusBadge(int64_t totalUnread);
    void closeAllChatWindows();

    cutefish::ui::Application& m_app;
    CoreBridge m_bridge;
    bool m_demoMode = false;
    bool m_openDemoRooms = false;
    bool m_demoRoomsOpenedOnce = false;

    std::unique_ptr<LoginWindow> m_loginWindow;
    std::unique_ptr<MainWindow> m_mainWindow;
    std::unordered_map<int64_t, std::unique_ptr<ChatRoomWindow>> m_chatWindows;
    std::unordered_map<int64_t, RoomSummary> m_roomCache;

    std::unique_ptr<cutefish::ui::StatusItem> m_statusItem;
    cutefish::ui::Label* m_statusBadgeLabel = nullptr;
    std::unique_ptr<cutefish::ui::Menu> m_trayMenu;
};

} // namespace cutefish_kakao
