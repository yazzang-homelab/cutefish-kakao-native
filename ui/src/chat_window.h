#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "models.h"
#include "ui/dialog_window.h"
#include "ui/drag.h"
#include "ui/file_chooser.h"
#include "ui/label.h"
#include "ui/layout.h"
#include "ui/menu.h"
#include "ui/scroll_view.h"
#include "ui/search_field.h"
#include "ui/text_area.h"
#include "ui/toast.h"
#include "ui/window.h"

namespace cutefish_kakao {

class ImageViewerWindow;
class MediaCache;

class ChatRoomWindow
{
public:
    explicit ChatRoomWindow(int64_t chatId,
                            MediaCache& mediaCache,
                            const RoomSummary* initialSummary = nullptr);
    ~ChatRoomWindow();

    int64_t chatId() const { return m_chatId; }
    cutefish::ui::Window* window() const { return m_window.get(); }
    void show();
    void activate();
    bool isActive() const;

    void applyRoomOpened(const RoomSummary& room,
                         const std::vector<MemberInfo>& members,
                         const std::vector<WatermarkInfo>& watermarks,
                         std::vector<ChatMessage> messages,
                         bool hasMore);
    void applyRoomUpdated(const RoomSummary& room,
                          const std::vector<MemberInfo>& members);
    void prependMessages(std::vector<ChatMessage> older, bool hasMore);
    void appendMessage(const ChatMessage& msg);
    void markMessageDeleted(int64_t logId);
    void applyReadReceipt(std::vector<ChatMessage> updatedMessages,
                          std::vector<WatermarkInfo> watermarks);
    void setMediaReady(int64_t logId, const std::string& localPath);
    void applySearchResults(const std::string& query, std::vector<ChatMessage> results);
    void showToast(const std::string& message);

    std::function<void(int64_t chatId, const std::string& text)> onSendText;
    std::function<void(int64_t chatId,
                       const std::string& text,
                       int64_t srcLogId,
                       int64_t srcUserId,
                       int srcType,
                       const std::string& srcMessage)>
        onSendReply;
    std::function<void(int64_t chatId, const std::string& path)> onSendFile;
    std::function<void(int64_t chatId, int64_t logId)> onDeleteMessage;
    std::function<void(int64_t chatId, int64_t logId)> onMarkRead;
    std::function<void(int64_t chatId, int64_t beforeLogId)> onLoadOlder;
    std::function<void(int64_t chatId)> onRequestInvite;
    std::function<void(int64_t chatId, const std::string& title)> onSetRoomTitle;
    std::function<void(int64_t chatId)> onLeaveRoom;
    std::function<void(int64_t chatId, const std::string& query)> onSearchMessages;
    std::function<void(int64_t chatId)> onCloseRequested;

private:
    void rebuildMemberMap();
    void updateHeaderLabels();
    void rebuildMessageViews(bool scrollToBottom, bool preserveTopOffset = false);
    void sendCurrentText();
    void openFilePicker();
    void handlePaste();
    void markLatestReadIfActive();

    void setReplyTarget(const ChatMessage& msg);
    void clearReplyTarget();
    void toggleSearchBar(bool open);
    void runLocalAndRemoteSearch();
    void navigateSearchMatch(int delta);
    void jumpToMessageLogId(int64_t logId);
    void openEmojiMenu(cutefish::ui::View* anchor);
    void openMembersDialog();
    void openReadersDialog(const ChatMessage& msg);
    void openRenameDialog();
    void confirmLeaveRoom();
    void confirmDeleteMessage(const ChatMessage& msg);
    void showMessageContextMenu(const ChatMessage& msg,
                                const std::vector<std::string>& cachedPaths,
                                cutefish::ui::PointF windowPos);
    void openImageViewer(const std::vector<MediaEntry>& entries,
                         const std::vector<std::string>& localPaths,
                         int64_t logId,
                         size_t initialIdx);
    void downloadAndOpenMedia(const ChatMessage& msg, const MediaEntry& entry);
    void saveMediaEntryAs(const ChatMessage& msg,
                          const MediaEntry& entry,
                          const std::string& existingLocalPath);
    void copyImageEntry(const ChatMessage& msg,
                        const MediaEntry& entry,
                        const std::string& existingLocalPath);

    int64_t m_chatId = 0;
    MediaCache& m_mediaCache;
    RoomSummary m_room;
    std::vector<MemberInfo> m_members;
    std::unordered_map<int64_t, MemberInfo> m_memberMap;
    std::vector<WatermarkInfo> m_watermarks;
    std::vector<ChatMessage> m_messages;
    bool m_hasMore = false;
    bool m_pinned = false;
    int64_t m_lastMarkedRead = 0;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    std::optional<ChatMessage> m_replyTarget;
    std::vector<int64_t> m_searchMatchIds;
    int m_searchMatchIdx = -1;
    int64_t m_highlightedLogId = 0;

    std::unique_ptr<cutefish::ui::Window> m_window;
    std::unique_ptr<cutefish::ui::Toast> m_toast;
    std::unique_ptr<cutefish::ui::FileChooser> m_fileChooser;
    std::unique_ptr<cutefish::ui::Menu> m_headerMenu;
    std::unique_ptr<cutefish::ui::Menu> m_msgMenu;
    std::unique_ptr<cutefish::ui::Menu> m_emojiMenu;
    std::unique_ptr<cutefish::ui::DialogWindow> m_infoDialog;
    std::unique_ptr<cutefish::ui::ConfirmDialog> m_confirmDialog;
    std::unique_ptr<ImageViewerWindow> m_imageViewer;

    cutefish::ui::Label* m_titleLabel = nullptr;
    cutefish::ui::Label* m_subtitleLabel = nullptr;
    cutefish::ui::View* m_searchBar = nullptr;
    cutefish::ui::SearchField* m_searchField = nullptr;
    cutefish::ui::Label* m_searchCountLabel = nullptr;
    cutefish::ui::View* m_dropArea = nullptr;
    cutefish::ui::View* m_dropOverlay = nullptr;
    cutefish::ui::ScrollView* m_scrollView = nullptr;
    cutefish::ui::Column* m_messagesCol = nullptr;
    cutefish::ui::View* m_replyBanner = nullptr;
    cutefish::ui::Label* m_replyBannerLabel = nullptr;
    cutefish::ui::TextArea* m_inputArea = nullptr;
};

} // namespace cutefish_kakao
