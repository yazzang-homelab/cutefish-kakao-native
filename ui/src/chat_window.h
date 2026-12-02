#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "models.h"
#include "ui/file_chooser.h"
#include "ui/file_drop_area.h"
#include "ui/label.h"
#include "ui/layout.h"
#include "ui/scroll_view.h"
#include "ui/text_area.h"
#include "ui/toast.h"
#include "ui/window.h"

namespace cutefish_kakao {

class ChatRoomWindow
{
public:
    explicit ChatRoomWindow(int64_t chatId, const RoomSummary* initialSummary = nullptr);
    ~ChatRoomWindow();

    int64_t chatId() const { return m_chatId; }
    void show();
    void activate();

    void applyRoomOpened(const RoomSummary& room,
                         const std::vector<MemberInfo>& members,
                         std::vector<ChatMessage> messages,
                         bool hasMore);
    void prependMessages(std::vector<ChatMessage> older, bool hasMore);
    void appendMessage(const ChatMessage& msg);
    void markMessageDeleted(int64_t logId);
    void applyReadReceipt(std::vector<ChatMessage> updatedMessages);
    void setMediaReady(int64_t logId, const std::string& localPath);
    void showToast(const std::string& message);

    std::function<void(int64_t chatId, const std::string& text)> onSendText;
    std::function<void(int64_t chatId, const std::string& path)> onSendFile;
    std::function<void(int64_t chatId, int64_t logId)> onMarkRead;
    std::function<void(int64_t chatId, int64_t beforeLogId)> onLoadOlder;
    std::function<void(int64_t chatId)> onCloseRequested;

private:
    void rebuildMessageViews(bool scrollToBottom, bool preserveTopOffset = false);
    void sendCurrentText();
    void openFilePicker();
    void handlePaste();
    void markLatestReadIfActive();

    int64_t m_chatId = 0;
    RoomSummary m_room;
    std::vector<MemberInfo> m_members;
    std::vector<ChatMessage> m_messages;
    bool m_hasMore = false;
    bool m_pinned = false;
    int64_t m_lastMarkedRead = 0;

    std::unique_ptr<cutefish::ui::Window> m_window;
    std::unique_ptr<cutefish::ui::Toast> m_toast;
    std::unique_ptr<cutefish::ui::FileChooser> m_fileChooser;

    cutefish::ui::Label* m_titleLabel = nullptr;
    cutefish::ui::Label* m_subtitleLabel = nullptr;
    cutefish::ui::FileDropArea* m_dropArea = nullptr;
    cutefish::ui::View* m_dropOverlay = nullptr;
    cutefish::ui::ScrollView* m_scrollView = nullptr;
    cutefish::ui::Column* m_messagesCol = nullptr;
    cutefish::ui::TextArea* m_inputArea = nullptr;
};

} // namespace cutefish_kakao
