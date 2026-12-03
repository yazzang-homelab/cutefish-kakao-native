#include "app_controller.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <unordered_set>

#include "base/dbus.h"
#include "base/event_loop.h"
#include "base64.h"
#include "ui/check_box.h"
#include "ui/geometry.h"
#include "ui/layout.h"
#include "ui/painter.h"
#include "ui/scroll_view.h"
#include "ui/search_field.h"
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
                             bool openDemoRooms,
                             const std::string& daemonSocket,
                             bool standalone)
    : m_app(app)
    , m_bridge(app, configDir, demoMode, daemonSocket, standalone)
    , m_mediaCache(app)
    , m_demoMode(demoMode)
    , m_openDemoRooms(openDemoRooms)
{
    m_bridge.onEvent = [this](const Json& ev) {
        handleCoreEvent(ev);
    };
    m_bridge.onReconnected = [this]() {
        Json initCmd = Json::object();
        initCmd.set("cmd", "init");
        m_bridge.send(initCmd);
        for (const auto& [cid, _] : m_chatWindows) {
            Json openCmd = Json::object();
            openCmd.set("cmd", "open_room");
            openCmd.set("chat_id", cid);
            m_bridge.send(openCmd);
        }
    };
    m_mediaCache.onRequestDaemonMedia = [this](int64_t chatId,
                                               int64_t logId,
                                               const std::string& url,
                                               const std::string& ext) {
        Json cmd = Json::object();
        cmd.set("cmd", "fetch_media");
        cmd.set("chat_id", chatId);
        cmd.set("log_id", logId);
        cmd.set("url", url);
        cmd.set("ext", ext);
        m_bridge.send(cmd);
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

    m_mainWindow = std::make_unique<MainWindow>(m_mediaCache);
    m_mainWindow->onOpenRoom = [this](int64_t chatId) {
        openChatRoom(chatId);
    };
    m_mainWindow->onOpenDm = [this](int64_t userId) {
        Json cmd = Json::object();
        cmd.set("cmd", "open_dm");
        cmd.set("user_id", userId);
        m_bridge.send(cmd);
    };
    m_mainWindow->onCreateChat = [this](const std::vector<int64_t>& memberIds, const std::string& title) {
        Json cmd = Json::object();
        cmd.set("cmd", "create_chat");
        Json arr = Json::array();
        for (int64_t uid : memberIds) arr.push_back(uid);
        cmd.set("member_ids", std::move(arr));
        if (!title.empty()) cmd.set("title", title);
        m_bridge.send(cmd);
    };
    m_mainWindow->onMarkRoomRead = [this](int64_t chatId) {
        auto it = m_roomCache.find(chatId);
        if (it == m_roomCache.end() || it->second.lastLogId <= 0) return;
        Json cmd = Json::object();
        cmd.set("cmd", "mark_read");
        cmd.set("chat_id", chatId);
        cmd.set("log_id", it->second.lastLogId);
        m_bridge.send(cmd);
    };
    m_mainWindow->onLeaveRoom = [this](int64_t chatId) {
        Json cmd = Json::object();
        cmd.set("cmd", "leave_room");
        cmd.set("chat_id", chatId);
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

AppController::~AppController()
{
    *m_alive = false;
    m_uploadJobs.clear();
    m_inviteDialog.reset();
    m_chatWindows.clear();
    m_mainWindow.reset();
    m_loginWindow.reset();
}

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
        if (!m_mainWindow->isHidden() && m_mainWindow->window() && m_mainWindow->window()->isActive()) {
            m_mainWindow->hide();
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

void AppController::openChatRoom(int64_t chatId, bool sendOpenCmd)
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

    auto win = std::make_unique<ChatRoomWindow>(chatId, m_mediaCache, summary);
    win->onSendText = [this](int64_t cid, const std::string& text) {
        Json cmd = Json::object();
        cmd.set("cmd", "send_text");
        cmd.set("chat_id", cid);
        cmd.set("text", text);
        m_bridge.send(cmd);
    };
    win->onSendReply = [this](int64_t cid, const std::string& text,
                              int64_t srcLogId, int64_t srcUserId,
                              auto srcType, const std::string& srcMessage) {
        Json cmd = Json::object();
        cmd.set("cmd", "send_reply");
        cmd.set("chat_id", cid);
        cmd.set("text", text);
        cmd.set("src_log_id", srcLogId);
        cmd.set("src_user_id", srcUserId);
        cmd.set("src_type", static_cast<int64_t>(srcType));
        cmd.set("src_message", srcMessage);
        m_bridge.send(cmd);
    };
    win->onSendFile = [this](int64_t cid, const std::string& path) {
        if (!m_bridge.isDaemonMode()) {
            Json cmd = Json::object();
            cmd.set("cmd", "send_file");
            cmd.set("chat_id", cid);
            cmd.set("path", path);
            if (!m_bridge.send(cmd)) {
                auto winIt = m_chatWindows.find(cid);
                if (winIt != m_chatWindows.end()) {
                    winIt->second->showToast("코어 연결에 실패해 파일을 전송할 수 없습니다.");
                }
            }
            return;
        }

        if (auto winIt = m_chatWindows.find(cid); winIt != m_chatWindows.end()) {
            winIt->second->showToast("파일 준비 중...");
        }

        m_uploadJobs.erase(
            std::remove_if(m_uploadJobs.begin(), m_uploadJobs.end(), [](const cutefish::base::Job& j) {
                return !j.isPending();
            }),
            m_uploadJobs.end());

        struct PrepResult
        {
            std::string jsonLine;
            std::string error;
            size_t rawSize = 0;
            std::string ext;
        };

        std::weak_ptr<bool> weakAlive = m_alive;
        auto job = cutefish::base::ThreadPool::global().run(
            [path, cid]() -> PrepResult {
                PrepResult out;
                std::error_code ec;
                if (std::filesystem::is_directory(path, ec)) {
                    out.error = "폴더는 전송할 수 없습니다.";
                    return out;
                }
                const std::filesystem::path fsPath(path);
                std::string fileName = fsPath.filename().string();
                if (fileName.empty()) fileName = "file.bin";
                out.ext = fsPath.extension().string();

                std::ifstream ifs(path, std::ios::binary | std::ios::ate);
                if (!ifs.is_open()) {
                    out.error = "파일을 열 수 없습니다.";
                    return out;
                }
                const auto sz = ifs.tellg();
                if (sz == 0) {
                    out.error = "빈 파일은 전송할 수 없습니다.";
                    return out;
                }
                if (sz < 0 || sz > 50LL * 1024 * 1024) {
                    out.error = "50MB 이하 파일만 전송할 수 있습니다.";
                    return out;
                }
                out.rawSize = static_cast<size_t>(sz);
                ifs.seekg(0, std::ios::beg);
                std::vector<uint8_t> bytes(out.rawSize);
                if (!ifs.read(reinterpret_cast<char*>(bytes.data()), sz)) {
                    out.error = "파일을 읽을 수 없습니다.";
                    return out;
                }

                const std::string b64 = base64Encode(bytes.data(), bytes.size());
                const std::string encodedFileName = Json(fileName).dump();
                const std::string chatIdStr = std::to_string(cid);
                out.jsonLine.reserve(b64.size() + encodedFileName.size() + chatIdStr.size() + 64);
                out.jsonLine += "{\"cmd\":\"send_file\",\"chat_id\":";
                out.jsonLine += chatIdStr;
                out.jsonLine += ",\"file_name\":";
                out.jsonLine += encodedFileName;
                out.jsonLine += ",\"data_base64\":\"";
                out.jsonLine += b64;
                out.jsonLine += "\"}";
                return out;
            },
            [this, weakAlive, cid](PrepResult res) {
                if (weakAlive.expired()) return;
                auto showRoomToast = [this, cid](const std::string& msg) {
                    if (auto winIt = m_chatWindows.find(cid); winIt != m_chatWindows.end()) {
                        winIt->second->showToast(msg);
                    } else if (m_mainWindow) {
                        m_mainWindow->showToast(msg);
                    }
                };
                if (!res.error.empty()) {
                    std::cerr << "[SendFile] prep error chat_id=" << cid
                              << " ext=" << res.ext << "\n";
                    showRoomToast(res.error);
                    return;
                }
                std::cerr << "[SendFile] sending chat_id=" << cid
                          << " bytes=" << res.rawSize
                          << " json_bytes=" << res.jsonLine.size()
                          << " ext=" << res.ext << "\n";
                if (!m_bridge.sendRaw(std::move(res.jsonLine))) {
                    std::cerr << "[SendFile] bridge sendRaw failed chat_id=" << cid << "\n";
                    showRoomToast("데몬 연결이 끊어져 파일을 전송할 수 없습니다.");
                }
            });
        m_uploadJobs.push_back(std::move(job));
    };
    win->onDeleteMessage = [this](int64_t cid, int64_t logId) {
        Json cmd = Json::object();
        cmd.set("cmd", "delete_message");
        cmd.set("chat_id", cid);
        cmd.set("log_id", logId);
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
    win->onRequestInvite = [this](int64_t cid) {
        openInviteDialog(cid);
    };
    win->onSetRoomTitle = [this](int64_t cid, const std::string& title) {
        Json cmd = Json::object();
        cmd.set("cmd", "set_room_title");
        cmd.set("chat_id", cid);
        cmd.set("title", title);
        m_bridge.send(cmd);
    };
    win->onLeaveRoom = [this](int64_t cid) {
        Json cmd = Json::object();
        cmd.set("cmd", "leave_room");
        cmd.set("chat_id", cid);
        m_bridge.send(cmd);
    };
    win->onSearchMessages = [this](int64_t cid, const std::string& query) {
        Json cmd = Json::object();
        cmd.set("cmd", "search_messages");
        cmd.set("chat_id", cid);
        cmd.set("query", query);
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

    if (sendOpenCmd) {
        Json cmd = Json::object();
        cmd.set("cmd", "open_room");
        cmd.set("chat_id", chatId);
        m_bridge.send(cmd);
    }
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
        m_friendsCache = friends;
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
        m_roomMembers[rs.chatId] = members;
        std::vector<WatermarkInfo> watermarks;
        for (const auto& w : ev.at("watermarks").asArray()) {
            watermarks.push_back(watermarkFromJson(w));
        }
        std::vector<ChatMessage> messages;
        for (const auto& m : ev.at("messages").asArray()) {
            messages.push_back(messageFromJson(m));
        }
        bool hasMore = ev.at("has_more").asBool();

        auto it = m_chatWindows.find(rs.chatId);
        if (it == m_chatWindows.end()) {
            openChatRoom(rs.chatId, false);
            it = m_chatWindows.find(rs.chatId);
        }
        if (it != m_chatWindows.end()) {
            it->second->applyRoomOpened(rs, members, watermarks, std::move(messages), hasMore);
        }
        return;
    }

    if (kind == "room_updated") {
        RoomSummary rs = roomFromJson(ev.at("room"));
        std::vector<MemberInfo> members;
        for (const auto& m : ev.at("members").asArray()) {
            members.push_back(memberFromJson(m));
        }
        m_roomCache[rs.chatId] = rs;
        m_roomMembers[rs.chatId] = members;

        int64_t totalUnread = 0;
        if (ev.has("total_unread") && !ev.at("total_unread").isNull()) {
            totalUnread = ev.at("total_unread").asInt64();
        } else {
            for (const auto& [_, r] : m_roomCache) totalUnread += r.unreadCount;
        }
        m_mainWindow->upsertRoomPreview(rs, totalUnread);
        updateStatusBadge(totalUnread);

        auto it = m_chatWindows.find(rs.chatId);
        if (it != m_chatWindows.end()) {
            it->second->applyRoomUpdated(rs, members);
        }
        return;
    }

    if (kind == "room_left") {
        int64_t chatId = ev.at("chat_id").asInt64();
        m_roomCache.erase(chatId);
        m_roomMembers.erase(chatId);
        m_mainWindow->removeRoom(chatId);
        int64_t totalUnread = 0;
        if (ev.has("total_unread") && !ev.at("total_unread").isNull()) {
            totalUnread = ev.at("total_unread").asInt64();
        } else {
            for (const auto& [_, r] : m_roomCache) totalUnread += r.unreadCount;
        }
        updateStatusBadge(totalUnread);
        m_app.loop().post([this, chatId]() {
            m_chatWindows.erase(chatId);
        });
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
        const bool winFocused = (it != m_chatWindows.end() && it->second->isActive());
        if (!msg.isMine && (msg.msgType & 16383) != 0 && !winFocused) {
            std::string title = !preview.title.empty()
                ? preview.title
                : (!msg.authorName.empty() ? msg.authorName : "새 메시지");
            std::string body = roomNotificationBody(msg);
            if (preview.memberCount > 2 && !msg.authorName.empty()) {
                body = msg.authorName + ": " + body;
            }
            sendDesktopNotification(chatId, title, body);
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
        std::vector<WatermarkInfo> watermarks;
        for (const auto& w : ev.at("watermarks").asArray()) {
            watermarks.push_back(watermarkFromJson(w));
        }
        if (ev.has("room_preview") && !ev.at("room_preview").isNull()) {
            RoomSummary preview = roomFromJson(ev.at("room_preview"));
            int64_t totalUnread = ev.at("total_unread").asInt64();
            m_roomCache[preview.chatId] = preview;
            m_mainWindow->upsertRoomPreview(preview, totalUnread);
            updateStatusBadge(totalUnread);
        }
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->applyReadReceipt(std::move(updated), watermarks);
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

    if (kind == "media_data") {
        m_mediaCache.handleDaemonMediaData(
            ev.at("url").asString(),
            ev.at("ext").asString(),
            ev.at("data_base64").asString());
        return;
    }

    if (kind == "search_results") {
        int64_t chatId = ev.at("chat_id").asInt64();
        std::string query = ev.at("query").asString();
        std::vector<ChatMessage> results;
        for (const auto& m : ev.at("messages").asArray()) {
            results.push_back(messageFromJson(m));
        }
        auto it = m_chatWindows.find(chatId);
        if (it != m_chatWindows.end()) {
            it->second->applySearchResults(query, std::move(results));
        }
        return;
    }

    if (kind == "toast") {
        const std::string msg = ev.at("message").asString();
        if (!msg.empty()) {
            int64_t chatId = ev.at("chat_id").asInt64(0);
            if (chatId != 0) {
                auto it = m_chatWindows.find(chatId);
                if (it != m_chatWindows.end()) {
                    it->second->showToast(msg);
                    return;
                }
            }
            for (auto& [_, win] : m_chatWindows) {
                if (win->isActive()) {
                    win->showToast(msg);
                    return;
                }
            }
            if (!m_chatWindows.empty()) {
                m_chatWindows.begin()->second->showToast(msg);
                return;
            }
            m_mainWindow->showToast(msg);
        }
    }
}

void AppController::openInviteDialog(int64_t chatId)
{
    std::unordered_set<int64_t> existing;
    if (auto mit = m_roomMembers.find(chatId); mit != m_roomMembers.end()) {
        for (const auto& m : mit->second) {
            existing.insert(m.userId);
        }
    }

    std::vector<FriendInfo> candidates;
    for (const auto& f : m_friendsCache) {
        if (existing.count(f.userId) == 0) {
            candidates.push_back(f);
        }
    }
    if (candidates.empty()) {
        auto winIt = m_chatWindows.find(chatId);
        if (winIt != m_chatWindows.end()) {
            winIt->second->showToast("초대할 수 있는 친구가 없습니다.");
        } else {
            m_mainWindow->showToast("초대할 수 있는 친구가 없습니다.");
        }
        return;
    }

    ui::Window* parent = m_mainWindow->window();
    if (auto winIt = m_chatWindows.find(chatId); winIt != m_chatWindows.end()) {
        parent = winIt->second->window();
    }

    m_inviteDialog = std::make_unique<ui::DialogWindow>(parent, "대화 상대 초대", 340);
    m_inviteDialog->setHeight(430);

    std::weak_ptr<bool> weakAlive = m_alive;
    m_inviteDialog->onClosed = [this, weakAlive]() {
        m_app.loop().post([this, weakAlive]() {
            auto guard = weakAlive.lock();
            if (!guard || !*guard) return;
            m_inviteDialog.reset();
        });
    };

    auto content = std::make_unique<ui::Column>();
    content->setMargins({0, 4, 0, 0});
    content->setSpacing(10);

    auto* searchField = content->addChild<ui::SearchField>();
    searchField->setPlaceholder("친구 검색...");
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 34;
        searchField->setLayoutHints(lh);
    }

    auto* scroll = content->addChild<ui::ScrollView>();
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.fillHeight = true;
        lh.stretch = 1;
        scroll->setLayoutHints(lh);
    }

    auto listCol = std::make_unique<ui::Column>();
    listCol->setSpacing(4);
    listCol->setMargins({2, 4, 2, 4});
    auto* listColPtr = listCol.get();
    scroll->setContentView(std::move(listCol));

    auto selectedIds = std::make_shared<std::unordered_set<int64_t>>();
    auto toLowerAscii = [](std::string s) {
        for (char& c : s) {
            if (static_cast<unsigned char>(c) < 0x80) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
        return s;
    };

    auto rebuild = [listColPtr, searchField, candidates, selectedIds, toLowerAscii]() {
        while (!listColPtr->children().empty()) {
            listColPtr->takeChild(listColPtr->children().back().get());
        }
        const std::string qLower = toLowerAscii(searchField->text());
        for (const auto& f : candidates) {
            if (!qLower.empty() &&
                toLowerAscii(f.nickname).find(qLower) == std::string::npos &&
                toLowerAscii(f.statusMessage).find(qLower) == std::string::npos) {
                continue;
            }
            auto* cb = listColPtr->addChild<ui::CheckBox>(f.nickname);
            cb->setChecked(selectedIds->count(f.userId) > 0);
            int64_t uid = f.userId;
            cb->onToggled = [selectedIds, uid](bool checked) {
                if (checked) selectedIds->insert(uid);
                else selectedIds->erase(uid);
            };
            ui::LayoutHints cbh;
            cbh.fillWidth = true;
            cbh.preferredHeight = 32;
            cb->setLayoutHints(cbh);
        }
        listColPtr->requestLayout();
    };
    rebuild();
    searchField->onTextChanged = [rebuild]() {
        rebuild();
    };

    auto* btnRow = content->addChild<ui::Row>();
    btnRow->setSpacing(8);
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 36;
        btnRow->setLayoutHints(lh);
    }
    auto* spacer = btnRow->addChild<ui::View>();
    {
        ui::LayoutHints sh;
        sh.stretch = 1;
        sh.fillWidth = true;
        spacer->setLayoutHints(sh);
    }
    auto* cancelBtn = btnRow->addChild<ui::DialogButton>("취소", false);
    cancelBtn->onClicked = [this]() {
        if (m_inviteDialog) m_inviteDialog->close();
    };
    {
        ui::LayoutHints bh;
        bh.preferredWidth = 80;
        bh.preferredHeight = 34;
        cancelBtn->setLayoutHints(bh);
    }
    auto* inviteBtn = btnRow->addChild<ui::DialogButton>("초대", true);
    inviteBtn->onClicked = [this, chatId, selectedIds]() {
        if (selectedIds->empty()) {
            if (auto it = m_chatWindows.find(chatId); it != m_chatWindows.end()) {
                it->second->showToast("초대할 친구를 선택하세요.");
            }
            return;
        }
        Json cmd = Json::object();
        cmd.set("cmd", "invite_members");
        cmd.set("chat_id", chatId);
        Json arr = Json::array();
        for (int64_t uid : *selectedIds) arr.push_back(uid);
        cmd.set("member_ids", std::move(arr));
        m_bridge.send(cmd);
        if (m_inviteDialog) m_inviteDialog->close();
    };
    {
        ui::LayoutHints bh;
        bh.preferredWidth = 80;
        bh.preferredHeight = 34;
        inviteBtn->setLayoutHints(bh);
    }

    m_inviteDialog->setContentView(std::move(content));
    m_inviteDialog->show();
}

std::string AppController::roomNotificationBody(const ChatMessage& msg) const
{
    const int baseType = msg.msgType & 16383;
    if (baseType == 2) return msg.text.empty() ? "사진" : msg.text;
    if (baseType == 27) return "사진 여러 장";
    if (baseType == 3) return "동영상";
    if (baseType == 5) return "음성메시지";
    if (baseType == 18) return "파일";
    if (baseType == 6 || baseType == 12 || baseType == 20 || baseType == 22 || baseType == 25) {
        return "이모티콘";
    }
    if (baseType == 71 || baseType == 72) {
        auto kl = extractKakaoLinkCard(msg);
        if (kl && !kl->title.empty()) return kl->title;
        return "링크";
    }
    if (msg.text.empty()) return "새 메시지";
    if (msg.text.size() > 120) return msg.text.substr(0, 120) + "...";
    return msg.text;
}

void AppController::sendDesktopNotification(int64_t, const std::string& title, const std::string& body)
{
    auto* bus = cutefish::base::dbus::Connection::session(&m_app.loop());
    if (!bus) return;
    cutefish::base::dbus::Proxy proxy(
        bus,
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications");
    std::vector<std::string> actions;
    std::map<std::string, cutefish::base::dbus::Variant> hints;
    hints.emplace("desktop-entry", cutefish::base::dbus::Type<std::string>::toVariant("cutefish-kakao"));
    proxy.send(
        "Notify",
        std::string("Cutefish KakaoTalk"),
        uint32_t(0),
        std::string("dialog-information"),
        title,
        body,
        actions,
        hints,
        int32_t(5000));
}

} // namespace cutefish_kakao
