#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "app_controller.h"

#include "base/thread_pool.h"
#include "chat_window.h"
#include "core_bridge.h"
#include "login_window.h"
#include "main_window.h"
#include "media_cache.h"
#include "ui/application.h"
#include "ui/dialog_window.h"
#include "ui/menu.h"
#include "ui/status_item.h"

namespace cutefish_kakao {

class AppController
{
public:
    AppController(cutefish::ui::Application& app,
                  const std::string& configDir,
                  bool demoMode,
                  bool openDemoRooms,
                  const std::string& daemonSocket = {},
                  bool standalone = false);
    ~AppController();

    bool isValid() const { return m_bridge.isValid(); }
    void start();
    void openChatRoom(int64_t chatId, bool sendOpenCmd = true);

private:
    void handleCoreEvent(const Json& ev);
    void setupStatusItem();
    void updateStatusBadge(int64_t totalUnread);
    void closeAllChatWindows();
    void openInviteDialog(int64_t chatId);
    void sendDesktopNotification(int64_t chatId, const std::string& title, const std::string& body);
    std::string roomNotificationBody(const ChatMessage& msg) const;

    cutefish::ui::Application& m_app;
    CoreBridge m_bridge;
    MediaCache m_mediaCache;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    bool m_demoMode = false;
    bool m_openDemoRooms = false;
    bool m_demoRoomsOpenedOnce = false;

    std::unique_ptr<LoginWindow> m_loginWindow;
    std::unique_ptr<MainWindow> m_mainWindow;
    std::unordered_map<int64_t, std::unique_ptr<ChatRoomWindow>> m_chatWindows;
    std::unordered_map<int64_t, RoomSummary> m_roomCache;
    std::unordered_map<int64_t, std::vector<MemberInfo>> m_roomMembers;
    std::vector<FriendInfo> m_friendsCache;
    std::unique_ptr<cutefish::ui::DialogWindow> m_inviteDialog;

    std::unique_ptr<cutefish::ui::StatusItem> m_statusItem;
    cutefish::ui::Label* m_statusBadgeLabel = nullptr;
    std::unique_ptr<cutefish::ui::Menu> m_trayMenu;
    std::vector<cutefish::base::Job> m_uploadJobs;
};

} // namespace cutefish_kakao
