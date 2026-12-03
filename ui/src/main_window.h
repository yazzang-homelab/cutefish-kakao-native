#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "media_cache.h"
#include "models.h"
#include "ui/dialog_window.h"
#include "ui/label.h"
#include "ui/list_view.h"
#include "ui/menu.h"
#include "ui/search_field.h"
#include "ui/segmented_control.h"
#include "ui/toast.h"
#include "ui/window.h"

namespace cutefish_kakao {

class MainWindow
{
public:
    explicit MainWindow(MediaCache& mediaCache);
    ~MainWindow();

    void show();
    void hide();
    void activate();
    bool isHidden() const;
    cutefish::ui::Window* window() const { return m_window.get(); }

    void setAccountInfo(const std::string& nickname, const std::string& email);
    void setConnectionState(const std::string& state, const std::string& detail);
    void setFriends(std::vector<FriendInfo> friends);
    void setRooms(std::vector<RoomSummary> rooms, int64_t totalUnread);
    void upsertRoomPreview(const RoomSummary& room, int64_t totalUnread);
    void removeRoom(int64_t chatId);
    void showToast(const std::string& message);

    std::function<void(int64_t chatId)> onOpenRoom;
    std::function<void(int64_t userId)> onOpenDm;
    std::function<void(const std::vector<int64_t>& memberIds, const std::string& title)> onCreateChat;
    std::function<void(int64_t chatId)> onMarkRoomRead;
    std::function<void(int64_t chatId)> onLeaveRoom;
    std::function<void()> onRefresh;
    std::function<void()> onLogout;
    std::function<void()> onQuit;
    std::function<void()> onCloseRequested;

private:
    void rebuildFilteredList();
    void updateFooter();
    void openNewChatDialog();
    void showRoomContextMenu(const RoomSummary& room, cutefish::ui::View* anchor, cutefish::ui::PointF pos);
    void showFriendContextMenu(const FriendInfo& fr, cutefish::ui::View* anchor, cutefish::ui::PointF pos);

    MediaCache& m_mediaCache;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::unique_ptr<cutefish::ui::Window> m_window;
    std::unique_ptr<cutefish::ui::Menu> m_headerMenu;
    std::unique_ptr<cutefish::ui::Menu> m_rowMenu;
    std::unique_ptr<cutefish::ui::Toast> m_toast;
    std::unique_ptr<cutefish::ui::DialogWindow> m_newChatDialog;
    std::unique_ptr<cutefish::ui::ConfirmDialog> m_confirmDialog;
    cutefish::ui::View* m_connDot = nullptr;
    cutefish::ui::Label* m_titleLabel = nullptr;
    cutefish::ui::SegmentedControl* m_tabs = nullptr;
    cutefish::ui::SearchField* m_searchField = nullptr;
    cutefish::ui::ListView* m_listView = nullptr;
    cutefish::ui::Label* m_footerLabel = nullptr;

    int m_activeTab = 1; // 0 = 친구, 1 = 채팅 (default 채팅)
    std::string m_nickname;
    std::string m_email;
    std::string m_connState = "disconnected";
    std::string m_connDetail;
    int64_t m_totalUnread = 0;

    std::vector<FriendInfo> m_friends;
    std::vector<RoomSummary> m_rooms;
    std::vector<size_t> m_filteredFriendIdx;
    std::vector<size_t> m_filteredRoomIdx;
};

} // namespace cutefish_kakao
