#include "app_controller.h"

#include "base/event_loop.h"
#include "ui/geometry.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui = cutefish::ui;

namespace cutefish_kakao {

namespace {

class StatusItemBadgeView : public ui::View
{
public:
    explicit StatusItemBadgeView(ui::StatusItem& item)
        : m_item(item)
    {
        m_label = addChild<ui::Label>("Talk");
        m_label->setFontSize(12);
        m_label->setWeight(700);
        m_label->setTextAlignment(ui::Label::TextAlignment::Center);
        m_label->setVerticallyCentered(true);
    }

    void setUnread(int64_t unread)
    {
        m_unread = unread;
        if (unread > 0) {
            std::string badge = unread > 99 ? "99+" : std::to_string(unread);
            m_label->setText("Talk " + badge);
        } else {
            m_label->setText("Talk");
        }
        requestLayout();
        requestPaint();
    }

    std::function<void()> onLeftClick;
    std::function<void(ui::PointF)> onRightClick;

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override
    {
        m_label->setColor(m_item.foregroundColor());
        m_label->setGeometry(localRect());
    }

    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Right) {
            if (onRightClick) onRightClick(event.position);
        } else if (event.button == ui::MouseButton::Left) {
            if (onLeftClick) onLeftClick();
        }
    }

    void paint(ui::Painter& painter) override
    {
        if (m_unread > 0) {
            auto r = localRect().adjusted(2, 4, -2, -4);
            painter.fillRoundedRect(r, 8, ui::accent::red.withAlpha(0.18));
        }
    }

private:
    ui::StatusItem& m_item;
    ui::Label* m_label = nullptr;
    int64_t m_unread = 0;
};

} // namespace

AppController::AppController(ui::Application& app,
                             const std::string& configDir,
                             bool demoMode,
                             bool openDemoRooms)
    : m_app(app)
    , m_bridge(app, configDir, demoMode)
    , m_demoMode(demoMode)
    , m_openDemoRooms(openDemoRooms)
{
    m_bridge.onEvent = [this](const Json& ev) {
        handleCoreEvent(ev);
    };

    m_loginWindow = std::make_unique<LoginWindow>(m_app);
    m_loginWindow->onLogin = [this](const std::string& email,
                                    const std::string& password,
                                    const std::string& deviceName) {
        Json cmd = Json::object();
        cmd.set("cmd", "login");
        cmd.set("email", email);
        cmd.set("password", password);
        cmd.set("device_name", deviceName);
        m_bridge.send(cmd);
    };
    m_loginWindow->onCancelPasscode = [this]() {
        Json cmd = Json::object();
        cmd.set("cmd", "cancel_passcode");
        m_bridge.send(cmd);
        m_loginWindow->showCredentialsForm();
    };
    m_loginWindow->onQuitRequested = [this]() {
        m_app.loop().quit(0);
    };

    m_mainWindow = std::make_unique<MainWindow>();
    m_mainWindow->onOpenRoom = [this](int64_t chatId) {
        openChatRoom(chatId);
    };
    m_mainWindow->onOpenDm = [this](int64_t userId) {
        Json cmd = Json::object();
        cmd.set("cmd", "open_dm");
        cmd.set("user_id", userId);
        m_bridge.send(cmd);
    };
    m_mainWindow->onRefresh = [this]() {
        Json rf = Json::object();
        rf.set("cmd", "refresh_friends");
        m_bridge.send(rf);
        Json rr = Json::object();
        rr.set("cmd", "refresh_rooms");
        m_bridge.send(rr);
    };
    m_mainWindow->onLogout = [this]() {
        closeAllChatWindows();
        Json cmd = Json::object();
        cmd.set("cmd", "logout");
        m_bridge.send(cmd);
    };
    m_mainWindow->onQuit = [this]() {
        m_app.loop().quit(0);
    };
    m_mainWindow->onCloseRequested = [this]() {
        if (m_statusItem && ui::StatusItem::isSupported()) {
            m_mainWindow->hide();
        } else {
            m_app.loop().quit(0);
        }
    };

    setupStatusItem();
}

AppController::~AppController() = default;

void AppController::setupStatusItem()
{
    if (!ui::StatusItem::isSupported()) return;

    m_statusItem = std::make_unique<ui::StatusItem>();
    m_statusItem->setIdentifier("cutefish-kakao");
    m_statusItem->setWidth(72);

    m_trayMenu = std::make_unique<ui::Menu>();
    m_trayMenu->addItem("메인 창 열기", [this]() { m_mainWindow->activate(); });
    m_trayMenu->addSeparator();
    m_trayMenu->addItem("종료", [this]() { m_app.loop().quit(0); });

    auto badge = std::make_unique<StatusItemBadgeView>(*m_statusItem);
    badge->onLeftClick = [this]() {
        if (m_mainWindow->isHidden()) {
            m_mainWindow->activate();
        } else {
            m_mainWindow->activate();
        }
    };
    badge->onRightClick = [this](ui::PointF) {
        m_trayMenu->popupAt(&m_statusItem->window(), {0, m_statusItem->height()});
    };
    m_statusBadgeLabel = badge->addChild<ui::Label>("");
    m_statusBadgeLabel->setVisible(false);
    m_statusItem->setContentView(std::move(badge));
    m_statusItem->show();
}

void AppController::start()
{
    Json cmd = Json::object();
    cmd.set("cmd", "init");
    m_bridge.send(cmd);
}

void AppController::openChatRoom(int64_t chatId)
{
    auto it = m_chatWindows.find(chatId);
    if (it != m_chatWindows.end()) {
        it->second->activate();
        return;
    }

    const RoomSummary* summary = nullptr;
    auto cacheIt = m_roomCache.find(chatId);
    if (cacheIt != m_roomCache.end()) {
        summary = &cacheIt->second;
    }

    auto win = std::make_unique<ChatRoomWindow>(chatId, summary);
    win->onSendText = [this](int64_t cid, const std::string& text) {
        Json cmd = Json::object();
        cmd.set("cmd", "send_text");
        cmd.set("chat_id", cid);
        cmd.set("text", text);
        m_bridge.send(cmd);
    };
    win->onSendFile = [this](int64_t cid, const std::string& path) {
        Json cmd = Json::object();
        cmd.set("cmd", "send_file");
        cmd.set("chat_id", cid);
        cmd.set("path", path);
        m_bridge.send(cmd);
    };
    win->onMarkRead = [this](int64_t cid, int64_t logId) {
        Json cmd = Json::object();
        cmd.set("cmd", "mark_read");
        cmd.set("chat_id", cid);
        cmd.set("log_id", logId);
        m_bridge.send(cmd);
    };
    win->onLoadOlder = [this](int64_t cid, int64_t beforeLogId) {
        Json cmd = Json::object();
        cmd.set("cmd", "load_older_messages");
        cmd.set("chat_id", cid);
        cmd.set("before_log_id", beforeLogId);
        m_bridge.send(cmd);
    };
    win->onCloseRequested = [this](int64_t cid) {
        // Defer erase so the Window doesn't destroy itself inside its own callback
        m_app.loop().post([this, cid]() {
            m_chatWindows.erase(cid);
        });
    };

    win->show();
    m_chatWindows.emplace(chatId, std::move(win));

    Json cmd = Json::object();
    cmd.set("cmd", "open_room");
    cmd.set("chat_id", chatId);
    m_bridge.send(cmd);
}

void AppController::updateStatusBadge(int64_t totalUnread)
{
    if (!m_statusItem) return;
    if (auto* badge = dynamic_cast<StatusItemBadgeView*>(m_statusItem->window().contentView())) {
        badge->setUnread(totalUnread);
    }
}

void AppController::closeAllChatWindows()
{
    m_chatWindows.clear();
}

void AppController::handleCoreEvent(const Json& ev)
{
    const std::string kind = ev.at("event").asString();

    if (kind == "auth_state") {
        const std::string state = ev.at("state").asString();
        const std::string error = ev.at("error").asString();
        if (state == "logged_in") {
            m_loginWindow->hide();
            m_mainWindow->setAccountInfo(ev.at("nickname").asString(), ev.at("email").asString());
            m_mainWindow->show();
        } else if (state == "logging_in") {
            m_loginWindow->show();
            m_loginWindow->setBusy(true, "로그인 중...");
        } else if (state == "needs_passcode") {
            m_loginWindow->show();
            m_loginWindow->setBusy(true, "새 기기 인증번호 요청 중...");
        } else if (state == "waiting_passcode") {
            m_loginWindow->show();
        } else {
            m_mainWindow->hide();
            closeAllChatWindows();
            m_loginWindow->show();
            m_loginWindow->showCredentialsForm();
            if (!error.empty()) {
                m_loginWindow->setError(error);
            }
        }
        return;
    }

    if (kind == "passcode_issued") {
        m_loginWindow->showPasscode(
            ev.at("passcode").asString(),
            ev.at("remaining_seconds").asInt(180));
        return;
    }

    if (kind == "connection_state") {
        m_mainWindow->setConnectionState(
            ev.at("state").asString(),
            ev.at("detail").asString());
        return;
    }

    if (kind == "friends_updated") {
        std::vector<FriendInfo> friends;
        for (const auto& f : ev.at("friends").asArray()) {
            friends.push_back(friendFromJson(f));
        }
        m_mainWindow->setFriends(std::move(friends));
        return;
    }

    if (kind == "rooms_updated") {
        std::vector<RoomSummary> rooms;
        for (const auto& r : ev.at("rooms").asArray()) {
            RoomSummary rs = roomFromJson(r);
            m_roomCache[rs.chatId] = rs;
            rooms.push_back(std::move(rs));
        }
        int64_t totalUnread = ev.at("total_unread").asInt64();
        m_mainWindow->setRooms(rooms, totalUnread);
        updateStatusBadge(totalUnread);

        if (m_demoMode && m_openDemoRooms && !m_demoRoomsOpenedOnce && rooms.size() >= 2) {
            m_demoRoomsOpenedOnce = true;
            openChatRoom(rooms[0].chatId);
            openChatRoom(rooms[1].chatId);
        }
        return;
    }

    if (kind == "room_opened") {
        RoomSummary rs = roomFromJson(ev.at("room"));
        m_roomCache[rs.chatId] = rs;
        std::vector<MemberInfo> members;
        for (const auto& m : ev.at("members").asArray()) {
            members.push_back(memberFromJson(m));
        }
        std::vector<ChatMessage> messages;
        for (const auto& m : ev.at("messages").asArray()) {
            messages.push_back(messageFromJson(m));
        }
        bool hasMore = ev.at("has_more").asBool();

        auto it = m_chatWindows.find(rs.chatId);
        if (it == m_chatWindows.end()) {
            openChatRoom(rs.chatId);
            it = m_chatWindows.find(rs.chatId);
        }
        if (it != m_chatWindows.end()) {
            it->second->applyRoomOpened(rs, members, std::move(messages), hasMore);
        }
        return;
    }

    if (kind == "messages_prepended") {
        int64_t chatId = ev.at("chat_id").asInt64();
        bool hasMore = ev.at("has_more").asBool();
        std::vector<ChatMessage> older;
        for (const auto& m : ev.at("messages").asArray()) {
            older.push_back(messageFromJson(m));
        }
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->prependMessages(std::move(older), hasMore);
        }
        return;
    }

    if (kind == "new_message") {
        int64_t chatId = ev.at("chat_id").asInt64();
        ChatMessage msg = messageFromJson(ev.at("message"));
        RoomSummary preview = roomFromJson(ev.at("room_preview"));
        int64_t totalUnread = ev.at("total_unread").asInt64();

        m_roomCache[preview.chatId] = preview;
        m_mainWindow->upsertRoomPreview(preview, totalUnread);
        updateStatusBadge(totalUnread);

        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->appendMessage(msg);
        }
        return;
    }

    if (kind == "message_deleted") {
        int64_t chatId = ev.at("chat_id").asInt64();
        int64_t logId = ev.at("log_id").asInt64();
        if (ev.has("room_preview") && !ev.at("room_preview").isNull()) {
            RoomSummary preview = roomFromJson(ev.at("room_preview"));
            int64_t totalUnread = ev.at("total_unread").asInt64();
            m_roomCache[preview.chatId] = preview;
            m_mainWindow->upsertRoomPreview(preview, totalUnread);
            updateStatusBadge(totalUnread);
        }
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->markMessageDeleted(logId);
        }
        return;
    }

    if (kind == "read_receipt") {
        int64_t chatId = ev.at("chat_id").asInt64();
        std::vector<ChatMessage> updated;
        for (const auto& m : ev.at("messages").asArray()) {
            updated.push_back(messageFromJson(m));
        }
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->applyReadReceipt(std::move(updated));
        }
        return;
    }

    if (kind == "media_ready") {
        int64_t chatId = ev.at("chat_id").asInt64();
        int64_t logId = ev.at("log_id").asInt64();
        std::string localPath = ev.at("local_path").asString();
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->setMediaReady(logId, localPath);
        }
        return;
    }

    if (kind == "toast") {
        const std::string msg = ev.at("message").asString();
        if (!msg.empty()) {
            for (auto& [_, win] : m_chatWindows) {
                win->showToast(msg);
                break;
            }
        }
    }
}

} // namespace cutefish_kakao
