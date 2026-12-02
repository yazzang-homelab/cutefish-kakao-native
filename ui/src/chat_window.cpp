#include "chat_window.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <sys/types.h>
#include <unistd.h>

#include "ui/button.h"
#include "ui/clipboard.h"
#include "ui/geometry.h"
#include "ui/header_button.h"
#include "ui/image_view.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window_header.h"

namespace ui = cutefish::ui;

namespace cutefish_kakao {

namespace {

void openLocalPathSafely(const std::string& path)
{
    if (path.empty()) return;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::execlp("xdg-open", "xdg-open", path.c_str(), nullptr);
        ::_exit(127);
    }
}

bool containsNonSpace(const std::string& s)
{
    for (unsigned char c : s) {
        if (c > ' ' && c != '\n' && c != '\r' && c != '\t') return true;
    }
    return false;
}

class ChatInputArea : public ui::TextArea
{
public:
    std::function<void()> onSendKey;
    std::function<bool()> onPasteSpecial;

protected:
    bool keyPress(const ui::KeyEvent& event) override
    {
        const bool ctrl = (event.modifiers & ui::ControlModifier) != 0;
        const bool shift = (event.modifiers & ui::ShiftModifier) != 0;

        if (!shift && (event.key == ui::key::Return || event.key == ui::key::KeypadEnter)) {
            if (onSendKey) onSendKey();
            return true;
        }
        if (ctrl && event.key == ui::key::letter('v')) {
            if (onPasteSpecial && onPasteSpecial()) {
                return true;
            }
        }
        return ui::TextArea::keyPress(event);
    }
};

class AutoScrollView : public ui::ScrollView
{
public:
    void scheduleScrollToBottom()
    {
        m_pendingScrollBottom = true;
        requestLayout();
    }

    bool isNearBottom() const
    {
        double viewH = localRect().height;
        double contentH = contentSize().height;
        if (contentH <= viewH) return true;
        return (scrollPosition().y + viewH) >= (contentH - 96.0);
    }

protected:
    void layout() override
    {
        ui::ScrollView::layout();
        if (m_pendingScrollBottom) {
            m_pendingScrollBottom = false;
            double maxY = std::max(0.0, contentSize().height - localRect().height);
            setScrollPosition({0, maxY});
        }
    }

private:
    bool m_pendingScrollBottom = false;
};

class DropOverlayView : public ui::View
{
public:
    DropOverlayView()
    {
        m_label = addChild<ui::Label>("파일 또는 이미지를 놓으면 전송됩니다");
        m_label->setFontSize(15);
        m_label->setWeight(700);
        m_label->setTextAlignment(ui::Label::TextAlignment::Center);
        m_label->setVerticallyCentered(true);
        m_label->setColor(ui::Color::rgb(0x1E1E1E));
        setVisible(false);
    }

protected:
    void layout() override { m_label->setGeometry(localRect()); }

    void paint(ui::Painter& painter) override
    {
        auto r = localRect().adjusted(12, 12, -12, -12);
        painter.fillRoundedRect(r, 16, ui::Color::rgb(0xFEE500).withAlpha(0.88), ui::Corners::Continuous);
        painter.strokeRoundedRect(r, 16, ui::Color::rgb(0x3C1E1E).withAlpha(0.55), 2, ui::Corners::Continuous);
    }

private:
    ui::Label* m_label = nullptr;
};

std::string truncateUtf8(const std::string& s, size_t maxChars)
{
    std::string out;
    size_t count = 0;
    size_t i = 0;
    while (i < s.size() && count < maxChars) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) break;
        if (s[i] == '\n' || s[i] == '\r') {
            out.push_back(' ');
        } else {
            out.append(s, i, len);
        }
        i += len;
        ++count;
    }
    if (i < s.size()) out += "...";
    return out;
}

std::string extractReplyQuote(const ChatMessage& msg)
{
    if (msg.attachment.empty()) return {};
    Json att;
    if (!Json::parse(msg.attachment, att) || !att.isObject()) return {};
    std::string srcMsg = att.at("src_message").asString();
    if (!srcMsg.empty()) {
        return "↩ " + truncateUtf8(srcMsg, 36);
    }
    int srcType = att.at("src_type").asInt(1);
    if (srcType == 2 || srcType == 27) return "↩ [사진]";
    if (srcType == 3) return "↩ [동영상]";
    if (srcType == 18) return "↩ [파일]";
    return "↩ 답장";
}

std::string formatFileBubbleText(const ChatMessage& msg)
{
    if (msg.attachment.empty()) return msg.text.empty() ? "[파일]" : msg.text;
    Json att;
    if (!Json::parse(msg.attachment, att) || !att.isObject()) {
        return msg.text.empty() ? "[파일]" : msg.text;
    }
    std::string name = att.at("name").asString();
    if (name.empty()) name = msg.text;
    if (name.empty()) return "[파일]";
    int64_t bytes = att.at("s").asInt64(0);
    if (bytes <= 0) return "[파일] " + name;
    char buf[64];
    if (bytes < 1024) {
        std::snprintf(buf, sizeof(buf), " (%lldB)", static_cast<long long>(bytes));
    } else if (bytes < 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), " (%.1fKB)", bytes / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), " (%.1fMB)", bytes / (1024.0 * 1024.0));
    }
    return "[파일] " + name + buf;
}

std::string formatBubbleDisplayText(const ChatMessage& msg)
{
    if ((msg.msgType & 16384) != 0) {
        return "삭제된 메시지입니다.";
    }
    int baseType = msg.msgType & 16383;
    if (baseType == 0) {
        return msg.text.empty() ? "시스템 알림" : msg.text;
    }
    if (baseType == 18) {
        return formatFileBubbleText(msg);
    }
    if (!msg.text.empty()) {
        return msg.text;
    }
    if (!msg.localMediaPath.empty()) {
        return {};
    }
    switch (baseType) {
    case 2: return "[사진]";
    case 3: return "[동영상]";
    case 4: return "[연락처]";
    case 5: return "[음성메시지]";
    case 6:
    case 12:
    case 20:
    case 22:
    case 25: {
        Json att;
        if (!msg.attachment.empty() && Json::parse(msg.attachment, att) && att.isObject()) {
            std::string alt = att.at("alt").asString();
            if (!alt.empty()) return alt;
        }
        return "(이모티콘)";
    }
    case 13:
    case 96: return "[일정]";
    case 14:
    case 97: return "[투표]";
    case 16: return "[지도]";
    case 17: return "[프로필]";
    case 24:
    case 98: return "[게시판]";
    case 26: return "[답장]";
    case 27: return "[사진 여러 장]";
    case 71:
    case 72: return "[알림톡/공유]";
    default: return "[메시지]";
    }
}

class MessageRowView : public ui::View
{
public:
    MessageRowView(const ChatMessage& msg, bool showDateDivider, bool showAuthor)
        : m_msg(msg)
        , m_isFeed((msg.msgType & 16383) == 0)
        , m_isDeleted((msg.msgType & 16384) != 0)
        , m_showDate(showDateDivider)
        , m_showAuthor(showAuthor && !msg.isMine && !m_isFeed)
    {
        if (m_showDate) {
            m_dateLabel = addChild<ui::Label>(formatKoreanDate(msg.sendAt));
            m_dateLabel->setFontSize(11);
            m_dateLabel->setWeight(600);
            m_dateLabel->setTextAlignment(ui::Label::TextAlignment::Center);
            m_dateLabel->setVerticallyCentered(true);
            m_dateLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                return ui::Theme::current().disabledText;
            }));
        }

        if (m_isFeed) {
            m_feedLabel = addChild<ui::Label>(formatBubbleDisplayText(msg));
            m_feedLabel->setFontSize(11.5);
            m_feedLabel->setWrap(true);
            m_feedLabel->setTextAlignment(ui::Label::TextAlignment::Center);
            m_feedLabel->setVerticallyCentered(true);
            m_feedLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                return ui::Theme::current().disabledText;
            }));
            return;
        }

        if (m_showAuthor) {
            m_authorLabel = addChild<ui::Label>(msg.authorName);
            m_authorLabel->setFontSize(11.5);
            m_authorLabel->setWeight(600);
            m_authorLabel->setElide(ui::Label::Elide::Right);
            m_authorLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                return ui::Theme::current().disabledText;
            }));
        }

        if (!m_isDeleted && !msg.localMediaPath.empty()) {
            m_imageView = addChild<ui::ImageView>(msg.localMediaPath);
            m_imageView->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
            m_imageView->setCornerRadius(10, ui::Corners::Continuous);
            m_imageView->onStatusChanged = [this](ui::ImageView::Status st) {
                if (st == ui::ImageView::Status::Ready) {
                    requestLayout();
                }
            };
        }

        if (!m_isDeleted && (msg.msgType & 16383) == 26) {
            std::string quote = extractReplyQuote(msg);
            if (!quote.empty()) {
                m_replyLabel = addChild<ui::Label>(quote);
                m_replyLabel->setFontSize(11);
                m_replyLabel->setElide(ui::Label::Elide::Right);
                m_replyLabel->setColor(msg.isMine
                    ? ui::ColorRecipe(ui::Color::rgb(0x555555))
                    : ui::ColorRecipe([](const ui::ColorProvider&) {
                          return ui::Theme::current().disabledText;
                      }));
            }
        }

        std::string displayText = formatBubbleDisplayText(msg);
        if (!displayText.empty()) {
            m_textLabel = addChild<ui::Label>(displayText);
            m_textLabel->setWrap(true);
            m_textLabel->setWrapAnywhere(true);
            m_textLabel->setFontSize(13.5);
            if (m_isDeleted) {
                m_textLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                    return ui::Theme::current().disabledText;
                }));
            } else if (msg.isMine) {
                m_textLabel->setColor(ui::Color::rgb(0x1E1E1E));
            } else {
                m_textLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                    return ui::Theme::current().text;
                }));
            }
        }

        m_timeLabel = addChild<ui::Label>(formatKoreanTime(msg.sendAt));
        m_timeLabel->setFontSize(10.5);
        m_timeLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));

        if (msg.unreadCount > 0) {
            m_unreadLabel = addChild<ui::Label>(std::to_string(msg.unreadCount));
            m_unreadLabel->setFontSize(10.5);
            m_unreadLabel->setWeight(700);
            m_unreadLabel->setColor(ui::Color::rgb(0xE09F00));
        }
    }

    void markDeleted()
    {
        if (m_isFeed || m_isDeleted) return;
        m_isDeleted = true;
        m_msg.msgType |= 16384;
        m_msg.text = "삭제된 메시지입니다.";
        m_msg.localMediaPath.clear();
        if (m_imageView) m_imageView->setVisible(false);
        if (m_replyLabel) m_replyLabel->setVisible(false);
        if (!m_textLabel) {
            m_textLabel = addChild<ui::Label>("삭제된 메시지입니다.");
            m_textLabel->setWrap(true);
            m_textLabel->setWrapAnywhere(true);
            m_textLabel->setFontSize(13.5);
        } else {
            m_textLabel->setText("삭제된 메시지입니다.");
        }
        m_textLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
        requestLayout();
        requestPaint();
    }

    void setLocalMediaPath(const std::string& path)
    {
        if (m_isDeleted || m_isFeed) return;
        m_msg.localMediaPath = path;
        if (!m_imageView && !path.empty()) {
            m_imageView = addChild<ui::ImageView>(path);
            m_imageView->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
            m_imageView->setCornerRadius(10, ui::Corners::Continuous);
            m_imageView->onStatusChanged = [this](ui::ImageView::Status st) {
                if (st == ui::ImageView::Status::Ready) {
                    requestLayout();
                }
            };
        } else if (m_imageView && !path.empty()) {
            m_imageView->setSource(path);
        }
        requestLayout();
    }

    void setUnreadCount(int count)
    {
        if (m_isFeed) return;
        m_msg.unreadCount = count;
        if (count > 0) {
            if (!m_unreadLabel) {
                m_unreadLabel = addChild<ui::Label>(std::to_string(count));
                m_unreadLabel->setFontSize(10.5);
                m_unreadLabel->setWeight(700);
                m_unreadLabel->setColor(ui::Color::rgb(0xE09F00));
            } else {
                m_unreadLabel->setText(std::to_string(count));
                m_unreadLabel->setVisible(true);
            }
        } else if (m_unreadLabel) {
            m_unreadLabel->setVisible(false);
        }
        requestLayout();
        requestPaint();
    }

    int64_t logId() const { return m_msg.logId; }

    bool acceptsPointer() const override { return !m_isFeed; }

    double heightForWidth(double width) const override
    {
        auto m = measureMetrics(width);
        return m.totalHeight;
    }

protected:
    void pointerPress(const ui::PointerEvent& event) override
    {
        if (m_isFeed) return;
        if (event.button == ui::MouseButton::Left && !m_isDeleted && !m_msg.localMediaPath.empty()) {
            openLocalPathSafely(m_msg.localMediaPath);
        } else if (event.button == ui::MouseButton::Right && !m_isDeleted && !m_msg.text.empty()) {
            ui::Clipboard::setText(m_msg.text);
        }
    }

    void layout() override
    {
        auto r = localRect();
        auto m = measureMetrics(r.width);

        double y = 4.0;
        if (m_showDate && m_dateLabel) {
            double dw = std::min(r.width - 24.0, m_dateLabel->sizeHint().width + 24.0);
            m_dateLabel->setGeometry({(r.width - dw) * 0.5, y + 4, dw, 22});
            y += 34.0;
        }

        if (m_isFeed && m_feedLabel) {
            double fw = std::min(r.width - 32.0, std::max(80.0, m_feedLabel->sizeHint().width + 24.0));
            double fh = std::max(24.0, m_feedLabel->heightForWidth(fw - 16.0) + 8.0);
            m_feedLabel->setGeometry({(r.width - fw) * 0.5, y + 2, fw, fh});
            return;
        }

        if (m_showAuthor && m_authorLabel) {
            m_authorLabel->setGeometry({16.0, y, r.width - 32.0, 17.0});
            y += 19.0;
        }

        m_bubbleRect = {
            m_msg.isMine ? (r.width - 14.0 - m.bubbleW) : 14.0,
            y,
            m.bubbleW,
            m.bubbleH
        };

        double innerY = m_bubbleRect.y + m.padY;
        if (m_replyLabel && m_replyLabel->isVisible()) {
            m_replyLabel->setGeometry({
                m_bubbleRect.x + m.padX,
                innerY,
                m.bubbleW - m.padX * 2.0,
                16.0
            });
            innerY += 20.0;
        }
        if (m_imageView && m_imageView->isVisible()) {
            m_imageView->setGeometry({
                m_bubbleRect.x + m.padX,
                innerY,
                m.imgW,
                m.imgH
            });
            innerY += m.imgH + (m_textLabel ? 6.0 : 0.0);
        }
        if (m_textLabel && m_textLabel->isVisible()) {
            m_textLabel->setGeometry({
                m_bubbleRect.x + m.padX,
                innerY,
                m.textW,
                m.textH
            });
        }

        // Metadata (time + unread) beside bubble, bottom-aligned
        if (m_timeLabel) {
            double timeW = m_timeLabel->sizeHint().width;
            double unreadW = (m_unreadLabel && m_unreadLabel->isVisible())
                ? m_unreadLabel->sizeHint().width : 0.0;
            if (m_msg.isMine) {
                double metaX = m_bubbleRect.x - 6.0 - timeW;
                m_timeLabel->setGeometry({metaX, m_bubbleRect.bottom() - 15.0, timeW, 14.0});
                if (unreadW > 0) {
                    m_unreadLabel->setGeometry({
                        m_bubbleRect.x - 6.0 - unreadW,
                        m_bubbleRect.bottom() - 30.0,
                        unreadW,
                        14.0
                    });
                }
            } else {
                double metaX = m_bubbleRect.right() + 6.0;
                m_timeLabel->setGeometry({metaX, m_bubbleRect.bottom() - 15.0, timeW, 14.0});
                if (unreadW > 0) {
                    m_unreadLabel->setGeometry({
                        metaX,
                        m_bubbleRect.bottom() - 30.0,
                        unreadW,
                        14.0
                    });
                }
            }
        }
    }

    void paint(ui::Painter& painter) override
    {
        const auto& theme = ui::Theme::current();
        if (m_showDate && m_dateLabel) {
            ui::Color pill = theme.darkMode
                ? ui::Color::rgb(0xFFFFFF).withAlpha(0.08)
                : ui::Color::rgb(0x000000).withAlpha(0.06);
            painter.fillRoundedRect(m_dateLabel->geometry(), 11, pill);
        }

        if (m_isFeed && m_feedLabel) {
            ui::Color pill = theme.darkMode
                ? ui::Color::rgb(0xFFFFFF).withAlpha(0.06)
                : ui::Color::rgb(0x000000).withAlpha(0.05);
            painter.fillRoundedRect(m_feedLabel->geometry(), 12, pill);
            return;
        }

        ui::Color bubbleFill = m_msg.isMine
            ? ui::Color::rgb(0xFEE500)
            : (theme.darkMode ? ui::Color::rgb(0x2D3036) : ui::Color::rgb(0xF2F3F5));
        painter.fillRoundedRect(m_bubbleRect, 14, bubbleFill, ui::Corners::Continuous);
        if (!m_msg.isMine) {
            ui::Color border = theme.darkMode
                ? ui::Color::rgb(0x3D414A)
                : ui::Color::rgb(0xE2E4E9);
            painter.strokeRoundedRect(m_bubbleRect, 14, border, 1, ui::Corners::Continuous);
        }
    }

private:
    struct Metrics
    {
        double padX = 11.0;
        double padY = 8.0;
        double replyW = 0.0;
        double replyH = 0.0;
        double imgW = 0.0;
        double imgH = 0.0;
        double textW = 0.0;
        double textH = 0.0;
        double bubbleW = 40.0;
        double bubbleH = 34.0;
        double totalHeight = 44.0;
    };

    Metrics measureMetrics(double totalWidth) const
    {
        Metrics m;
        if (m_isFeed && m_feedLabel) {
            double fw = std::min(totalWidth - 32.0, std::max(80.0, m_feedLabel->sizeHint().width + 24.0));
            double fh = std::max(24.0, m_feedLabel->heightForWidth(fw - 16.0) + 8.0);
            m.totalHeight = (m_showDate ? 34.0 : 0.0) + fh + 10.0;
            return m;
        }

        double maxBubbleW = std::max(120.0, std::min(280.0, totalWidth * 0.68));
        double maxInnerW = maxBubbleW - m.padX * 2.0;

        if (m_replyLabel && m_replyLabel->isVisible()) {
            m.replyW = std::min(m_replyLabel->sizeHint().width + 2.0, maxInnerW);
            m.replyH = 20.0;
        }

        if (m_imageView && m_imageView->isVisible()) {
            auto nat = m_imageView->sizeHint();
            if (nat.width > 0 && nat.height > 0) {
                double scale = std::min({1.0, maxInnerW / nat.width, 210.0 / nat.height});
                m.imgW = std::max(48.0, nat.width * scale);
                m.imgH = std::max(48.0, nat.height * scale);
            } else {
                m.imgW = std::min(180.0, maxInnerW);
                m.imgH = 135.0;
            }
        }

        if (m_textLabel && m_textLabel->isVisible()) {
            double natW = m_textLabel->sizeHint().width + 2.0;
            m.textW = std::min(natW, maxInnerW);
            m.textW = std::max(m.textW, 14.0);
            m.textH = m_textLabel->heightForWidth(m.textW);
        }

        double contentW = std::max({m.replyW, m.imgW, m.textW});
        double contentH = m.replyH + m.imgH + m.textH
            + (m_imageView && m_imageView->isVisible() && m_textLabel ? 6.0 : 0.0);

        m.bubbleW = std::max(34.0, contentW + m.padX * 2.0);
        m.bubbleH = std::max(32.0, contentH + m.padY * 2.0);

        double h = 4.0 + m.bubbleH + 4.0;
        if (m_showDate) h += 34.0;
        if (m_showAuthor) h += 19.0;
        m.totalHeight = h;
        return m;
    }

    ChatMessage m_msg;
    bool m_isFeed = false;
    bool m_isDeleted = false;
    bool m_showDate = false;
    bool m_showAuthor = false;
    ui::Label* m_dateLabel = nullptr;
    ui::Label* m_feedLabel = nullptr;
    ui::Label* m_authorLabel = nullptr;
    ui::Label* m_replyLabel = nullptr;
    ui::ImageView* m_imageView = nullptr;
    ui::Label* m_textLabel = nullptr;
    ui::Label* m_timeLabel = nullptr;
    ui::Label* m_unreadLabel = nullptr;
    ui::RectF m_bubbleRect;
};

} // namespace

ChatRoomWindow::ChatRoomWindow(int64_t chatId, const RoomSummary* initialSummary)
    : m_chatId(chatId)
{
    if (initialSummary) {
        m_room = *initialSummary;
        if (m_room.title.empty()) m_room.title = "대화방";
    } else {
        m_room.chatId = chatId;
        m_room.title = "대화방";
    }

    m_window = std::make_unique<ui::Window>();
    m_window->setTitle(m_room.title);
    m_window->resize({420, 620});
    m_window->setMinimumSize({340, 420});
    m_window->setRestoreId("chat-" + std::to_string(chatId));
    m_window->onCloseRequested = [this]() {
        if (onCloseRequested) onCloseRequested(m_chatId);
    };
    m_window->onActiveChanged = [this]() {
        if (m_window->isActive()) {
            markLatestReadIfActive();
        }
    };

    m_toast = std::make_unique<ui::Toast>(m_window.get());

    auto root = std::make_unique<ui::Column>();
    root->setSpacing(0);

    // Header bar
    auto* header = root->addChild<ui::WindowHeader>(44);
    {
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.preferredHeight = 44;
        header->setLayoutHints(hh);
    }
    auto* headerRow = header->setContent<ui::Row>();
    headerRow->setSpacing(6);
    headerRow->setMargins({4, 0, 8, 0});

    auto* titleCol = headerRow->addChild<ui::Column>();
    titleCol->setSpacing(1);
    {
        ui::LayoutHints th;
        th.alignment = ui::Alignment::Center;
        th.fillWidth = true;
        th.stretch = 1;
        titleCol->setLayoutHints(th);
    }

    m_titleLabel = titleCol->addChild<ui::Label>(m_room.title);
    m_titleLabel->setFontSize(13.5);
    m_titleLabel->setWeight(700);
    m_titleLabel->setElide(ui::Label::Elide::Right);
    {
        ui::LayoutHints l;
        l.fillWidth = true;
        m_titleLabel->setLayoutHints(l);
    }

    m_subtitleLabel = titleCol->addChild<ui::Label>(
        m_room.memberCount > 2 ? ("참여자 " + std::to_string(m_room.memberCount) + "명") : "1:1 대화");
    m_subtitleLabel->setFontSize(10.5);
    m_subtitleLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    {
        ui::LayoutHints l;
        l.fillWidth = true;
        m_subtitleLabel->setLayoutHints(l);
    }

    auto* pinBtn = headerRow->addChild<ui::Button>("고정");
    pinBtn->onClicked = [this, pinBtn]() {
        m_pinned = !m_pinned;
        m_window->setAlwaysOnTop(m_pinned);
        pinBtn->setText(m_pinned ? "고정됨" : "고정");
    };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 58;
        bh.preferredHeight = 28;
        pinBtn->setLayoutHints(bh);
    }

    auto* attachHdrBtn = headerRow->addChild<ui::HeaderButton>("add", 30);
    attachHdrBtn->onClicked = [this]() { openFilePicker(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 30;
        bh.preferredHeight = 30;
        attachHdrBtn->setLayoutHints(bh);
    }

    // Center DropArea wrapping ScrollView + drop banner
    m_dropArea = root->addChild<ui::FileDropArea>();
    {
        ui::LayoutHints dh;
        dh.fillWidth = true;
        dh.fillHeight = true;
        dh.stretch = 1;
        m_dropArea->setLayoutHints(dh);
    }

    auto* scroll = m_dropArea->addChild<AutoScrollView>();
    m_scrollView = scroll;
    m_messagesCol = scroll->setContent<ui::Column>();
    m_messagesCol->setSpacing(2);
    m_messagesCol->setMargins({0, 8, 0, 8});

    auto* overlay = m_dropArea->addChild<DropOverlayView>();
    m_dropOverlay = overlay;

    m_dropArea->onContainsDragChanged = [this]() {
        m_dropOverlay->setVisible(m_dropArea->containsDrag());
    };
    m_dropArea->onDropped = [this](const std::vector<std::string>& urls) {
        m_dropOverlay->setVisible(false);
        for (const auto& u : urls) {
            std::string path = fileUrlToLocalPath(u);
            if (!path.empty() && onSendFile) {
                onSendFile(m_chatId, path);
            }
        }
    };

    // Bottom composer bar
    auto* composer = root->addChild<ui::Row>();
    composer->setMargins({10, 8, 10, 10});
    composer->setSpacing(8);
    {
        ui::LayoutHints ch;
        ch.fillWidth = true;
        ch.preferredHeight = 82;
        composer->setLayoutHints(ch);
    }

    auto* input = composer->addChild<ChatInputArea>();
    input->setPlaceholder("메시지 입력 (Enter 전송 · Shift+Enter 줄바꿈)");
    input->setWrapMode(ui::TextArea::WrapMode::Wrap);
    input->setPadding({8, 8, 8, 8});
    input->setFontSize(13.5);
    input->onSendKey = [this]() { sendCurrentText(); };
    input->onPasteSpecial = [this]() -> bool {
        auto mimes = ui::Clipboard::mimeTypes();
        bool hasImage = false;
        bool hasUrls = false;
        bool hasText = ui::Clipboard::hasText();
        for (const auto& m : mimes) {
            if (m == "image/png") hasImage = true;
            if (m == "text/uri-list") hasUrls = true;
        }
        if (hasImage && !hasText) {
            handlePaste();
            return true;
        }
        if (hasUrls && !hasText) {
            handlePaste();
            return true;
        }
        return false;
    };
    {
        ui::LayoutHints ih;
        ih.fillWidth = true;
        ih.fillHeight = true;
        ih.stretch = 1;
        input->setLayoutHints(ih);
    }
    m_inputArea = input;

    auto* btnCol = composer->addChild<ui::Column>();
    btnCol->setSpacing(6);
    {
        ui::LayoutHints bch;
        bch.preferredWidth = 68;
        bch.fillHeight = true;
        btnCol->setLayoutHints(bch);
    }

    auto* sendBtn = btnCol->addChild<ui::Button>("전송");
    sendBtn->onClicked = [this]() { sendCurrentText(); };
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        sh.fillHeight = true;
        sh.stretch = 1;
        sendBtn->setLayoutHints(sh);
    }

    auto* attachBtn = btnCol->addChild<ui::Button>("첨부");
    attachBtn->onClicked = [this]() { openFilePicker(); };
    {
        ui::LayoutHints ah;
        ah.fillWidth = true;
        ah.preferredHeight = 28;
        attachBtn->setLayoutHints(ah);
    }

    m_window->setContentView(std::move(root));
}

ChatRoomWindow::~ChatRoomWindow() = default;

void ChatRoomWindow::show()
{
    m_window->show();
    m_inputArea->setFocus(ui::FocusReason::Other);
}

void ChatRoomWindow::activate()
{
    m_window->show();
    m_window->activate();
    m_inputArea->setFocus(ui::FocusReason::Other);
    markLatestReadIfActive();
}

void ChatRoomWindow::applyRoomOpened(const RoomSummary& room,
                                     const std::vector<MemberInfo>& members,
                                     std::vector<ChatMessage> messages,
                                     bool hasMore)
{
    m_room = room;
    m_members = members;
    m_messages = std::move(messages);
    m_hasMore = hasMore;

    m_window->setTitle(m_room.title.empty() ? "대화방" : m_room.title);
    m_titleLabel->setText(m_room.title.empty() ? "대화방" : m_room.title);
    if (m_room.kind == "MemoChat") {
        m_subtitleLabel->setText("나와의 채팅");
    } else if (m_room.memberCount > 2) {
        m_subtitleLabel->setText("참여자 " + std::to_string(m_room.memberCount) + "명");
    } else {
        m_subtitleLabel->setText("1:1 대화");
    }

    rebuildMessageViews(true);
    markLatestReadIfActive();
}

void ChatRoomWindow::prependMessages(std::vector<ChatMessage> older, bool hasMore)
{
    m_hasMore = hasMore;
    if (!older.empty()) {
        older.insert(older.end(), m_messages.begin(), m_messages.end());
        m_messages = std::move(older);
        rebuildMessageViews(false, true);
    }
}

void ChatRoomWindow::appendMessage(const ChatMessage& msg)
{
    for (auto& existing : m_messages) {
        if (existing.logId == msg.logId) {
            existing = msg;
            rebuildMessageViews(false);
            return;
        }
    }

    auto* sc = static_cast<AutoScrollView*>(m_scrollView);
    bool shouldScroll = msg.isMine || sc->isNearBottom();

    int prevDay = m_messages.empty() ? 0 : dayKey(m_messages.back().sendAt);
    int curDay = dayKey(msg.sendAt);
    bool showDate = (curDay != prevDay && curDay != 0);
    bool prevWasFeed = m_messages.empty() || ((m_messages.back().msgType & 16383) == 0);
    bool showAuthor = prevWasFeed || showDate || m_messages.back().authorId != msg.authorId;

    m_messages.push_back(msg);

    auto* row = m_messagesCol->addChild<MessageRowView>(msg, showDate, showAuthor);
    ui::LayoutHints rh;
    rh.fillWidth = true;
    row->setLayoutHints(rh);

    if (shouldScroll) {
        sc->scheduleScrollToBottom();
    }
    markLatestReadIfActive();
}

void ChatRoomWindow::markMessageDeleted(int64_t logId)
{
    for (auto& m : m_messages) {
        if (m.logId == logId) {
            m.msgType |= 16384;
            m.text = "삭제된 메시지입니다.";
            m.localMediaPath.clear();
        }
    }
    for (const auto& child : m_messagesCol->children()) {
        auto* row = dynamic_cast<MessageRowView*>(child.get());
        if (row && row->logId() == logId) {
            row->markDeleted();
            break;
        }
    }
}

void ChatRoomWindow::applyReadReceipt(std::vector<ChatMessage> updatedMessages)
{
    for (const auto& child : m_messagesCol->children()) {
        auto* row = dynamic_cast<MessageRowView*>(child.get());
        if (!row) continue;
        for (const auto& u : updatedMessages) {
            if (u.logId == row->logId()) {
                row->setUnreadCount(u.unreadCount);
                break;
            }
        }
    }
}

void ChatRoomWindow::setMediaReady(int64_t logId, const std::string& localPath)
{
    for (auto& m : m_messages) {
        if (m.logId == logId) m.localMediaPath = localPath;
    }
    for (const auto& child : m_messagesCol->children()) {
        auto* row = dynamic_cast<MessageRowView*>(child.get());
        if (row && row->logId() == logId) {
            row->setLocalMediaPath(localPath);
            break;
        }
    }
}

void ChatRoomWindow::showToast(const std::string& message)
{
    m_toast->show(message, ui::Toast::Short);
}

void ChatRoomWindow::rebuildMessageViews(bool scrollToBottom, bool preserveTopOffset)
{
    double prevHeight = m_scrollView->contentSize().height;
    double prevY = m_scrollView->scrollPosition().y;

    while (!m_messagesCol->children().empty()) {
        auto* c = m_messagesCol->children().back().get();
        m_messagesCol->takeChild(c);
    }

    if (m_hasMore && !m_messages.empty()) {
        int64_t oldestId = m_messages.front().logId;
        auto* loadBtn = m_messagesCol->addChild<ui::Button>("이전 대화 더 보기");
        loadBtn->onClicked = [this, oldestId]() {
            if (onLoadOlder) onLoadOlder(m_chatId, oldestId);
        };
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 140;
        bh.preferredHeight = 30;
        bh.margins = {0, 4, 0, 8};
        loadBtn->setLayoutHints(bh);
    }

    int lastDay = 0;
    int64_t lastAuthor = -1;
    bool lastWasFeed = true;
    for (const auto& msg : m_messages) {
        int d = dayKey(msg.sendAt);
        bool isFeed = ((msg.msgType & 16383) == 0);
        bool showDate = (d != 0 && d != lastDay);
        bool showAuthor = !isFeed && (lastWasFeed || showDate || msg.authorId != lastAuthor);
        lastDay = d;
        lastWasFeed = isFeed;
        if (!isFeed) lastAuthor = msg.authorId;

        auto* row = m_messagesCol->addChild<MessageRowView>(msg, showDate, showAuthor);
        ui::LayoutHints rh;
        rh.fillWidth = true;
        row->setLayoutHints(rh);
    }

    if (scrollToBottom) {
        static_cast<AutoScrollView*>(m_scrollView)->scheduleScrollToBottom();
    } else if (preserveTopOffset) {
        double newH = m_scrollView->contentSize().height;
        m_scrollView->setScrollPosition({0, std::max(0.0, prevY + (newH - prevHeight))});
    }
}

void ChatRoomWindow::sendCurrentText()
{
    std::string body = m_inputArea->text();
    if (!m_inputArea->preedit().empty()) {
        body += m_inputArea->preedit();
    }
    if (!containsNonSpace(body)) return;

    m_inputArea->setText("");
    if (onSendText) {
        onSendText(m_chatId, body);
    }
}

void ChatRoomWindow::openFilePicker()
{
    m_fileChooser = std::make_unique<ui::FileChooser>(m_window.get());
    m_fileChooser->setMode(ui::FileChooser::Mode::OpenFiles);
    m_fileChooser->setTitle("전송할 이미지 또는 파일 선택");
    m_fileChooser->onAccepted = [this](const std::vector<std::string>& paths, const std::string&) {
        for (const auto& p : paths) {
            if (!p.empty() && onSendFile) {
                onSendFile(m_chatId, p);
            }
        }
    };
    m_fileChooser->open();
}

void ChatRoomWindow::handlePaste()
{
    auto mimes = ui::Clipboard::mimeTypes();
    for (const auto& m : mimes) {
        if (m == "image/png") {
            ui::Clipboard::requestData("image/png", [this](std::optional<std::string> data) {
                if (!data || data->empty()) return;
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                std::string tmpPath = "/tmp/cutefish-kakao-paste-" + std::to_string(ms) + ".png";
                std::ofstream out(tmpPath, std::ios::binary);
                out.write(data->data(), static_cast<std::streamsize>(data->size()));
                out.close();
                if (out && onSendFile) {
                    onSendFile(m_chatId, tmpPath);
                }
            });
            return;
        }
        if (m == "text/uri-list") {
            ui::Clipboard::requestData("text/uri-list", [this](std::optional<std::string> data) {
                if (!data) return;
                std::istringstream iss(*data);
                std::string line;
                while (std::getline(iss, line)) {
                    if (line.empty() || line[0] == '#') continue;
                    std::string p = fileUrlToLocalPath(line);
                    if (!p.empty() && onSendFile) {
                        onSendFile(m_chatId, p);
                    }
                }
            });
            return;
        }
    }
}

void ChatRoomWindow::markLatestReadIfActive()
{
    if (!m_window->isActive() || m_messages.empty() || !onMarkRead) return;
    int64_t latest = m_messages.back().logId;
    if (latest > m_lastMarkedRead) {
        m_lastMarkedRead = latest;
        onMarkRead(m_chatId, latest);
    }
}

} // namespace cutefish_kakao
