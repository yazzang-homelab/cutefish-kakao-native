#include "chat_window.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_set>

#include "base/event_loop.h"
#include "image_viewer.h"
#include "media_cache.h"
#include "ui/animated_image.h"
#include "ui/button.h"
#include "ui/clipboard.h"
#include "ui/geometry.h"
#include "ui/header_button.h"
#include "ui/image_view.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/text_field.h"
#include "ui/theme.h"
#include "ui/window_header.h"

namespace ui = cutefish::ui;
namespace fs = std::filesystem;

namespace cutefish_kakao {

namespace {

bool isSafeHttpUrl(const std::string& url)
{
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

void openTargetSafely(const std::string& pathOrUrl)
{
    if (pathOrUrl.empty()) return;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::execlp("xdg-open", "xdg-open", pathOrUrl.c_str(), nullptr);
        ::_exit(127);
    }
}

bool isLocalNonEmptyFile(const std::string& path)
{
    if (path.empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(path, ec) && fs::file_size(path, ec) > 0;
}

bool containsNonSpace(const std::string& s)
{
    for (unsigned char c : s) {
        if (c > ' ' && c != '\n' && c != '\r' && c != '\t') return true;
    }
    return false;
}

std::string firstUtf8Char(const std::string& s)
{
    if (s.empty()) return "?";
    unsigned char c = static_cast<unsigned char>(s[0]);
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (len > s.size()) len = s.size();
    return s.substr(0, len);
}

ui::Color avatarColorForId(int64_t id)
{
    static const uint32_t kPalette[] = {
        0x5B8DEF, 0x35BF56, 0x8266FF, 0xCA64AC, 0xFEA042, 0x26A69A, 0x5C6BC0, 0xEC407A,
    };
    size_t idx = static_cast<size_t>((id < 0 ? -id : id) % 8);
    return ui::Color::rgb(kPalette[idx]);
}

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

std::string toUpperAscii(std::string s)
{
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

std::string toLowerAscii(std::string s)
{
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

bool containsCaseInsensitive(const std::string& haystack, const std::string& needle)
{
    if (needle.empty()) return true;
    return toLowerAscii(haystack).find(toLowerAscii(needle)) != std::string::npos;
}

struct ReplyInfo
{
    int64_t srcLogId = 0;
    int64_t srcUserId = 0;
    std::string labelText;
};

std::optional<ReplyInfo> extractReplyInfo(
    const ChatMessage& msg,
    const std::unordered_map<int64_t, MemberInfo>& memberMap)
{
    if (msg.attachment.empty()) return std::nullopt;
    Json att;
    if (!Json::parse(msg.attachment, att) || !att.isObject()) return std::nullopt;

    ReplyInfo info;
    info.srcLogId = att.at("src_logId").asInt64(0);
    info.srcUserId = att.at("src_userId").asInt64(0);
    std::string who;
    if (info.srcUserId > 0) {
        auto it = memberMap.find(info.srcUserId);
        if (it != memberMap.end() && !it->second.nickname.empty()) {
            who = it->second.nickname + ": ";
        }
    }
    std::string srcMsg = att.at("src_message").asString();
    if (!srcMsg.empty()) {
        info.labelText = "↩ " + who + truncateUtf8(srcMsg, 34);
        return info;
    }
    int srcType = att.at("src_type").asInt(1);
    if (srcType == 2 || srcType == 27) info.labelText = "↩ " + who + "[사진]";
    else if (srcType == 3) info.labelText = "↩ " + who + "[동영상]";
    else if (srcType == 18) info.labelText = "↩ " + who + "[파일]";
    else info.labelText = "↩ " + who + "답장";
    return info;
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
    int64_t bytes = att.at("size").asInt64(att.at("s").asInt64(0));
    std::string sz = formatFileSizeHuman(bytes);
    return sz.empty() ? ("[파일] " + name) : ("[파일] " + name + " (" + sz + ")");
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

std::vector<ui::Label::Span> buildTextSpansWithLinks(const std::string& text,
                                                     const ui::ColorRecipe& normalColor,
                                                     const ui::ColorRecipe& linkColor)
{
    std::vector<ui::Label::Span> spans;
    size_t cursor = 0;
    while (cursor < text.size()) {
        size_t p1 = text.find("https://", cursor);
        size_t p2 = text.find("http://", cursor);
        size_t pos = std::min(p1, p2);
        if (pos == std::string::npos) {
            ui::Label::Span s;
            s.text = text.substr(cursor);
            s.color = normalColor;
            spans.push_back(std::move(s));
            break;
        }
        if (pos > cursor) {
            ui::Label::Span s;
            s.text = text.substr(cursor, pos - cursor);
            s.color = normalColor;
            spans.push_back(std::move(s));
        }
        size_t end = pos;
        while (end < text.size()) {
            unsigned char c = static_cast<unsigned char>(text[end]);
            if (c <= ' ' || c == '"' || c == '\'' || c == '<' || c == '>') break;
            ++end;
        }
        while (end > pos) {
            char back = text[end - 1];
            if (back == '.' || back == ',' || back == ')' || back == ']' || back == ';') {
                --end;
            } else {
                break;
            }
        }
        std::string url = text.substr(pos, end - pos);
        ui::Label::Span linkSpan;
        linkSpan.text = url;
        linkSpan.color = linkColor;
        linkSpan.underline = true;
        linkSpan.link = url;
        spans.push_back(std::move(linkSpan));
        cursor = end;
    }
    return spans;
}

class ChatInputArea : public ui::TextArea
{
public:
    std::function<void()> onSendKey;
    std::function<bool()> onPasteSpecial;
    std::function<void()> onSearchKey;
    std::function<void()> onEscapeKey;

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
        if (ctrl && event.key == ui::key::letter('f')) {
            if (onSearchKey) {
                onSearchKey();
                return true;
            }
        }
        if (event.key == ui::key::Escape) {
            if (onEscapeKey) {
                onEscapeKey();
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
        m_pendingPreserveOffset = false;
        requestLayout();
    }

    void schedulePreserveBottomOffset(double prevContentH, double prevScrollY)
    {
        if (m_pendingScrollBottom) return;
        m_pendingPreserveOffset = true;
        m_prevContentH = prevContentH;
        m_prevScrollY = prevScrollY;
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
            m_pendingPreserveOffset = false;
            double maxY = std::max(0.0, contentSize().height - localRect().height);
            setScrollPosition({0, maxY});
        } else if (m_pendingPreserveOffset) {
            m_pendingPreserveOffset = false;
            double delta = contentSize().height - m_prevContentH;
            double maxY = std::max(0.0, contentSize().height - localRect().height);
            double nextY = std::clamp(m_prevScrollY + delta, 0.0, maxY);
            setScrollPosition({0, nextY});
        }
    }

private:
    bool m_pendingScrollBottom = false;
    bool m_pendingPreserveOffset = false;
    double m_prevContentH = 0.0;
    double m_prevScrollY = 0.0;
};

class PlusHeaderButton : public ui::HeaderButton
{
public:
    PlusHeaderButton()
        : ui::HeaderButton("", 30)
    {
        m_label = addChild<ui::Label>("+");
        m_label->setFontSize(18);
        m_label->setWeight(500);
        m_label->setTextAlignment(ui::Label::TextAlignment::Center);
        m_label->setVerticallyCentered(true);
        m_label->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().text;
        }));
    }

protected:
    void layout() override
    {
        ui::HeaderButton::layout();
        if (m_label) {
            m_label->setGeometry(localRect());
        }
    }

private:
    ui::Label* m_label = nullptr;
};

class ChatDropArea : public ui::View
{
public:
    std::function<void(bool active)> onDragActiveChanged;
    std::function<void(const std::string& mime, const std::string& data)> onPayloadDropped;
    std::function<void(const std::string& msg)> onDropError;

    ~ChatDropArea() override
    {
        *m_alive = false;
    }

protected:
    void layout() override
    {
        for (const auto& child : children()) {
            child->setGeometry(localRect());
        }
    }

    bool canDrop(const ui::DropOffer& offer) const override
    {
        const std::string picked = pickMime(offer);
        if (&offer != m_lastLoggedOffer) {
            m_lastLoggedOffer = &offer;
            std::string mimesStr;
            const auto& mimes = offer.mimeTypes();
            for (size_t i = 0; i < mimes.size(); ++i) {
                if (i > 0) mimesStr += ',';
                mimesStr += mimes[i];
            }
            std::cerr << "[DnD] offer mimes=[" << mimesStr
                      << "] actions=" << offer.sourceActions()
                      << " picked=" << (picked.empty() ? "<none>" : picked) << "\n";
        }
        return !picked.empty();
    }

    void dragEnter(const ui::DragEvent& event) override
    {
        auto session = std::make_shared<DropSession>();
        m_session = session;
        if (onDragActiveChanged) onDragActiveChanged(true);

        if (!event.offer) return;
        const std::string mime = pickMime(*event.offer);
        if (mime.empty()) return;
        session->mime = mime;
        session->prefetchStarted = true;

        std::weak_ptr<bool> weakAlive = m_alive;
        event.offer->read(mime, [this, weakAlive, session, mime](std::string data) {
            auto guard = weakAlive.lock();
            if (!guard || !*guard) return;
            session->prefetchDone = true;
            std::cerr << "[DnD] prefetch done mime=" << mime
                      << " bytes=" << data.size()
                      << " dropped=" << session->dropped << "\n";
            if (!data.empty()) {
                session->data = std::move(data);
                if (session->dropped && !session->delivered && onPayloadDropped) {
                    session->delivered = true;
                    onPayloadDropped(mime, session->data);
                }
            } else if (session->dropped && !session->delivered && onDropError) {
                session->delivered = true;
                onDropError("드롭된 파일 정보를 읽지 못했습니다.");
            }
        });
    }

    uint32_t dragUpdate(const ui::DragEvent& event) override
    {
        if (!event.offer) return ui::CopyAction;
        return resolveAction(*event.offer);
    }

    void dragLeave() override
    {
        m_session.reset();
        if (onDragActiveChanged) onDragActiveChanged(false);
    }

    uint32_t drop(const ui::DragEvent& event) override
    {
        if (onDragActiveChanged) onDragActiveChanged(false);
        uint32_t taken = event.offer ? resolveAction(*event.offer) : ui::CopyAction;

        auto session = std::move(m_session);
        if (!session) {
            session = std::make_shared<DropSession>();
        }
        session->dropped = true;

        std::cerr << "[DnD] drop taken=" << taken
                  << " prefetchStarted=" << session->prefetchStarted
                  << " prefetchDone=" << session->prefetchDone
                  << " cachedBytes=" << session->data.size() << "\n";

        if (!session->data.empty()) {
            if (!session->delivered && onPayloadDropped) {
                session->delivered = true;
                onPayloadDropped(session->mime, session->data);
            }
            return taken;
        }

        if (session->prefetchStarted && !session->prefetchDone) {
            return taken;
        }

        if (event.offer) {
            const std::string mime = !session->mime.empty() ? session->mime : pickMime(*event.offer);
            if (!mime.empty()) {
                session->mime = mime;
                std::weak_ptr<bool> weakAlive = m_alive;
                event.offer->read(mime, [this, weakAlive, session, mime](std::string data) {
                    auto guard = weakAlive.lock();
                    if (!guard || !*guard) return;
                    std::cerr << "[DnD] fallback read done mime=" << mime
                              << " bytes=" << data.size() << "\n";
                    if (!data.empty() && !session->delivered && onPayloadDropped) {
                        session->delivered = true;
                        onPayloadDropped(mime, data);
                    } else if (data.empty() && !session->delivered && onDropError) {
                        session->delivered = true;
                        onDropError("드롭된 파일 정보를 읽지 못했습니다.");
                    }
                });
                return taken;
            }
        }
        if (!session->delivered && onDropError) {
            session->delivered = true;
            onDropError("드롭된 파일 정보를 읽지 못했습니다.");
        }
        return taken;
    }

private:
    struct DropSession
    {
        bool delivered = false;
        bool dropped = false;
        bool prefetchStarted = false;
        bool prefetchDone = false;
        std::string mime;
        std::string data;
    };

    static std::string pickMime(const ui::DropOffer& offer)
    {
        static const char* kCandidates[] = {
            "text/uri-list",
            "x-special/gnome-copied-files",
            "text/x-moz-url",
            "image/png",
            "image/jpeg",
            "image/webp",
            "image/gif",
        };
        for (const char* m : kCandidates) {
            if (offer.hasMimeType(m)) {
                return m;
            }
        }
        return {};
    }

    static uint32_t resolveAction(const ui::DropOffer& offer)
    {
        const uint32_t allowed = offer.sourceActions();
        if (allowed == 0) return ui::CopyAction;
        if (allowed & ui::CopyAction) return ui::CopyAction;
        if (allowed & ui::MoveAction) return ui::MoveAction;
        if (allowed & ui::AskAction) return ui::AskAction;
        return ui::CopyAction;
    }

    mutable const ui::DropOffer* m_lastLoggedOffer = nullptr;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::shared_ptr<DropSession> m_session;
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

class ClickableLabel : public ui::Label
{
public:
    explicit ClickableLabel(std::string text = {})
        : ui::Label(std::move(text))
    {}

    std::function<void()> onClicked;

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Left && onClicked) {
            onClicked();
        }
    }
};

class AvatarThumbView : public ui::View
{
public:
    AvatarThumbView(MediaCache& cache,
                    int64_t seedId,
                    const std::string& name,
                    const std::string& avatarUrl,
                    double radius = 11.0)
        : m_bg(avatarColorForId(seedId))
        , m_radius(radius)
    {
        m_initial = addChild<ui::Label>(firstUtf8Char(name.empty() ? "?" : name));
        m_initial->setFontSize(12);
        m_initial->setWeight(700);
        m_initial->setTextAlignment(ui::Label::TextAlignment::Center);
        m_initial->setVerticallyCentered(true);
        m_initial->setColor(ui::Color::rgb(0xFFFFFF));

        if (!avatarUrl.empty()) {
            m_image = addChild<ui::ImageView>();
            m_image->setFillMode(ui::ImageView::FillMode::PreserveAspectCrop);
            m_image->setCornerRadius(m_radius, ui::Corners::Continuous);
            m_image->setVisible(false);
            m_image->onStatusChanged = [this](ui::ImageView::Status st) {
                if (st == ui::ImageView::Status::Ready) {
                    m_initial->setVisible(false);
                    m_image->setVisible(true);
                    requestPaint();
                }
            };
            if (auto cached = cache.cachedPathIfExists(avatarUrl)) {
                m_image->setSource(*cached);
            } else {
                std::weak_ptr<bool> weakAlive = m_alive;
                cache.fetchUrl(avatarUrl, "jpg", 0, 0, false, [this, weakAlive](const std::string& path) {
                    if (weakAlive.expired() || path.empty()) return;
                    if (m_image) m_image->setSource(path);
                });
            }
        }
    }

    ~AvatarThumbView() override { *m_alive = false; }

protected:
    void layout() override
    {
        m_initial->setGeometry(localRect());
        if (m_image) m_image->setGeometry(localRect());
    }

    void paint(ui::Painter& painter) override
    {
        if (!m_image || !m_image->isVisible()) {
            painter.fillRoundedRect(localRect(), m_radius, m_bg, ui::Corners::Continuous);
        }
    }

private:
    ui::Color m_bg;
    double m_radius = 11.0;
    ui::Label* m_initial = nullptr;
    ui::ImageView* m_image = nullptr;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

class PhotoTileView : public ui::View
{
public:
    PhotoTileView(MediaCache& cache,
                  std::string initialLocalPath,
                  std::string url,
                  std::string ext,
                  int64_t chatId,
                  int64_t logId,
                  bool cropSquare,
                  double radius,
                  std::function<void()> onClick,
                  std::function<void(ui::PointF)> onRightClick,
                  std::function<void(const std::string&)> onResolved,
                  std::function<void()> onReadyLayout)
        : m_onClick(std::move(onClick))
        , m_onRightClick(std::move(onRightClick))
        , m_onResolved(std::move(onResolved))
        , m_onReadyLayout(std::move(onReadyLayout))
        , m_radius(radius)
    {
        m_placeholder = addChild<ui::Label>("불러오는 중");
        m_placeholder->setFontSize(11);
        m_placeholder->setTextAlignment(ui::Label::TextAlignment::Center);
        m_placeholder->setVerticallyCentered(true);
        m_placeholder->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));

        m_image = addChild<ui::ImageView>();
        m_image->setFillMode(cropSquare
            ? ui::ImageView::FillMode::PreserveAspectCrop
            : ui::ImageView::FillMode::PreserveAspectFit);
        m_image->setAutoTransform(true);
        m_image->setCornerRadius(m_radius, ui::Corners::Continuous);
        m_image->setVisible(false);
        m_image->onStatusChanged = [this](ui::ImageView::Status st) {
            if (st == ui::ImageView::Status::Ready) {
                m_ready = true;
                m_placeholder->setVisible(false);
                m_image->setVisible(true);
                if (m_onReadyLayout) m_onReadyLayout();
                requestLayout();
                requestPaint();
            } else if (st == ui::ImageView::Status::Error) {
                m_placeholder->setText("사진 오류");
                m_placeholder->setVisible(true);
                m_image->setVisible(false);
                requestPaint();
            }
        };

        if (isLocalNonEmptyFile(initialLocalPath)) {
            m_localPath = initialLocalPath;
            m_image->setSource(initialLocalPath);
        } else if (auto cached = cache.cachedPathIfExists(url)) {
            m_localPath = *cached;
            m_image->setSource(*cached);
            if (m_onResolved) m_onResolved(*cached);
        } else if (!url.empty()) {
            std::weak_ptr<bool> weakAlive = m_alive;
            cache.fetchUrl(url, ext, chatId, logId, true, [this, weakAlive](const std::string& path) {
                if (weakAlive.expired()) return;
                if (path.empty()) {
                    m_placeholder->setText("사진 없음");
                    requestPaint();
                    return;
                }
                m_localPath = path;
                if (m_onResolved) m_onResolved(path);
                m_image->setSource(path);
            });
        } else {
            m_placeholder->setText("사진 없음");
        }
    }

    ~PhotoTileView() override { *m_alive = false; }

    void setLocalPath(const std::string& path)
    {
        if (isLocalNonEmptyFile(path) && m_localPath != path) {
            m_localPath = path;
            m_image->setSource(path);
        }
    }

    bool acceptsPointer() const override { return true; }
    ui::SizeF naturalImageSize() const { return m_ready ? m_image->sizeHint() : ui::SizeF{}; }

protected:
    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Left) {
            if (m_onClick) m_onClick();
        } else if (event.button == ui::MouseButton::Right) {
            if (m_onRightClick) m_onRightClick(mapToWindow(event.position));
        }
    }

    void layout() override
    {
        auto r = localRect();
        m_placeholder->setGeometry(r);
        m_image->setGeometry(r);
    }

    void paint(ui::Painter& painter) override
    {
        if (!m_ready) {
            const auto& theme = ui::Theme::current();
            ui::Color bg = theme.darkMode
                ? ui::Color::rgb(0xFFFFFF).withAlpha(0.06)
                : ui::Color::rgb(0x000000).withAlpha(0.06);
            painter.fillRoundedRect(localRect(), m_radius, bg, ui::Corners::Continuous);
        }
    }

private:
    ui::Label* m_placeholder = nullptr;
    ui::ImageView* m_image = nullptr;
    std::string m_localPath;
    bool m_ready = false;
    std::function<void()> m_onClick;
    std::function<void(ui::PointF)> m_onRightClick;
    std::function<void(const std::string&)> m_onResolved;
    std::function<void()> m_onReadyLayout;
    double m_radius = 10.0;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

class EmoticonView : public ui::View
{
public:
    EmoticonView(ui::Window* ownerWindow,
                 MediaCache& cache,
                 const MediaEntry& entry,
                 int64_t chatId,
                 int64_t logId,
                 std::function<void()> onClick,
                 std::function<void(ui::PointF)> onRightClick,
                 std::function<void(const std::string&)> onResolved)
        : m_ownerWindow(ownerWindow)
        , m_onClick(std::move(onClick))
        , m_onRightClick(std::move(onRightClick))
        , m_onResolved(std::move(onResolved))
    {
        std::string alt = entry.fileName.empty() ? "(이모티콘)" : entry.fileName;
        m_altLabel = addChild<ui::Label>(alt);
        m_altLabel->setFontSize(12);
        m_altLabel->setWrap(true);
        m_altLabel->setTextAlignment(ui::Label::TextAlignment::Center);
        m_altLabel->setVerticallyCentered(true);
        m_altLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));

        if (auto cached = cache.cachedPathIfExists(entry.url)) {
            startLoad(*cached);
            if (m_onResolved) m_onResolved(*cached);
        } else if (!entry.url.empty()) {
            std::weak_ptr<bool> weakAlive = m_alive;
            cache.fetchUrl(entry.url, entry.ext, chatId, logId, true,
                [this, weakAlive](const std::string& path) {
                    if (weakAlive.expired() || path.empty()) return;
                    if (m_onResolved) m_onResolved(path);
                    startLoad(path);
                });
        }
    }

    ~EmoticonView() override
    {
        *m_alive = false;
        m_anim.reset();
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Left) {
            if (m_onClick) m_onClick();
        } else if (event.button == ui::MouseButton::Right) {
            if (m_onRightClick) m_onRightClick(mapToWindow(event.position));
        }
    }

    void layout() override
    {
        m_altLabel->setGeometry(localRect());
    }

    void paint(ui::Painter& painter) override
    {
        if (m_anim && m_anim->isLoaded()) {
            auto r = localRect();
            auto sz = m_anim->size();
            if (sz.width() > 0 && sz.height() > 0) {
                double s = std::min(r.width / sz.width(), r.height / sz.height());
                double dw = sz.width() * s;
                double dh = sz.height() * s;
                ui::RectF dst{
                    r.x + (r.width - dw) * 0.5,
                    r.y + (r.height - dh) * 0.5,
                    dw,
                    dh,
                };
                m_anim->draw(painter, dst, true);
                return;
            }
        }
        const auto& theme = ui::Theme::current();
        ui::Color bg = theme.darkMode
            ? ui::Color::rgb(0xFFFFFF).withAlpha(0.05)
            : ui::Color::rgb(0x000000).withAlpha(0.04);
        painter.fillRoundedRect(localRect(), 14, bg, ui::Corners::Continuous);
    }

private:
    void startLoad(const std::string& path)
    {
        if (!m_ownerWindow || !isLocalNonEmptyFile(path)) return;
        m_anim = std::make_unique<ui::AnimatedImage>(m_ownerWindow);
        std::weak_ptr<bool> weakAlive = m_alive;
        m_anim->onLoaded = [this, weakAlive](bool ok) {
            if (weakAlive.expired()) return;
            if (ok) {
                m_altLabel->setVisible(false);
                requestPaint();
            } else {
                m_anim.reset();
            }
        };
        m_anim->onFrameChanged = [this, weakAlive]() {
            if (weakAlive.expired()) return;
            requestPaint();
        };
        m_anim->load(path);
    }

    ui::Window* m_ownerWindow = nullptr;
    ui::Label* m_altLabel = nullptr;
    std::unique_ptr<ui::AnimatedImage> m_anim;
    std::function<void()> m_onClick;
    std::function<void(ui::PointF)> m_onRightClick;
    std::function<void(const std::string&)> m_onResolved;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

class MediaCardView : public ui::View
{
public:
    MediaCardView(int baseType,
                  const MediaEntry& entry,
                  bool isMine,
                  std::function<void()> onClick,
                  std::function<void(ui::PointF)> onRightClick)
        : m_isMine(isMine)
        , m_onClick(std::move(onClick))
        , m_onRightClick(std::move(onRightClick))
    {
        std::string badge;
        std::string title;
        std::string sub;
        if (baseType == 3) {
            badge = "▶";
            title = entry.fileName.empty() ? "동영상" : entry.fileName;
            std::string dur = formatDurationMMSS(entry.duration);
            std::string sz = formatFileSizeHuman(entry.size);
            if (!dur.empty() && !sz.empty()) sub = dur + " · " + sz;
            else if (!dur.empty()) sub = dur;
            else if (!sz.empty()) sub = sz;
            else sub = "클릭하여 열기";
        } else if (baseType == 5) {
            badge = "♪";
            title = "음성메시지";
            std::string dur = formatDurationMMSS(entry.duration);
            std::string sz = formatFileSizeHuman(entry.size);
            sub = !dur.empty() ? dur : (!sz.empty() ? sz : "클릭하여 재생");
        } else {
            badge = entry.ext.empty() ? "FILE" : toUpperAscii(entry.ext.substr(0, 4));
            title = entry.fileName.empty() ? "첨부 파일" : entry.fileName;
            std::string sz = formatFileSizeHuman(entry.size);
            sub = sz.empty() ? "클릭하여 저장 후 열기" : (sz + " · 클릭하여 열기");
        }

        m_badgeLabel = addChild<ui::Label>(badge);
        m_badgeLabel->setFontSize(badge.size() <= 2 ? 15 : 10);
        m_badgeLabel->setWeight(700);
        m_badgeLabel->setTextAlignment(ui::Label::TextAlignment::Center);
        m_badgeLabel->setVerticallyCentered(true);
        m_badgeLabel->setColor(ui::Color::rgb(0xFFFFFF));

        m_titleLabel = addChild<ui::Label>(title);
        m_titleLabel->setFontSize(13);
        m_titleLabel->setWeight(600);
        m_titleLabel->setElide(ui::Label::Elide::Right);
        m_titleLabel->setColor(m_isMine
            ? ui::ColorRecipe(ui::Color::rgb(0x1E1E1E))
            : ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().text; }));

        m_subLabel = addChild<ui::Label>(sub);
        m_subLabel->setFontSize(11);
        m_subLabel->setElide(ui::Label::Elide::Right);
        m_subLabel->setColor(m_isMine
            ? ui::ColorRecipe(ui::Color::rgb(0x555555))
            : ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().disabledText; }));
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Left) {
            if (m_onClick) m_onClick();
        } else if (event.button == ui::MouseButton::Right) {
            if (m_onRightClick) m_onRightClick(mapToWindow(event.position));
        }
    }

    void layout() override
    {
        auto r = localRect();
        double badgeSize = 36.0;
        m_badgeLabel->setGeometry({0, (r.height - badgeSize) * 0.5, badgeSize, badgeSize});
        double tx = badgeSize + 10.0;
        double tw = std::max(40.0, r.width - tx);
        m_titleLabel->setGeometry({tx, 4.0, tw, 18.0});
        m_subLabel->setGeometry({tx, 24.0, tw, 15.0});
    }

    void paint(ui::Painter& painter) override
    {
        auto r = localRect();
        double badgeSize = 36.0;
        ui::RectF br{0, (r.height - badgeSize) * 0.5, badgeSize, badgeSize};
        painter.fillRoundedRect(br, 10, ui::Color::rgb(0x3C1E1E).withAlpha(0.85), ui::Corners::Continuous);
    }

private:
    bool m_isMine = false;
    ui::Label* m_badgeLabel = nullptr;
    ui::Label* m_titleLabel = nullptr;
    ui::Label* m_subLabel = nullptr;
    std::function<void()> m_onClick;
    std::function<void(ui::PointF)> m_onRightClick;
};

class MessageRowView : public ui::View
{
public:
    struct Callbacks
    {
        std::function<void(const std::vector<MediaEntry>&, const std::vector<std::string>&, int64_t, size_t)>
            onOpenViewer;
        std::function<void(const ChatMessage&, const MediaEntry&)> onOpenMediaCard;
        std::function<void(const ChatMessage&)> onShowReaders;
        std::function<void(int64_t)> onJumpToLogId;
        std::function<void(const std::string&)> onOpenUrl;
        std::function<void(const ChatMessage&, const std::vector<std::string>&, ui::PointF)> onContextMenu;
    };

    MessageRowView(const ChatMessage& msg,
                   bool showDateDivider,
                   bool showAuthor,
                   MediaCache& cache,
                   ui::Window* ownerWindow,
                   const std::unordered_map<int64_t, MemberInfo>& memberMap,
                   Callbacks callbacks)
        : m_msg(msg)
        , m_baseType(msg.msgType & 16383)
        , m_isFeed(m_baseType == 0)
        , m_isDeleted((msg.msgType & 16384) != 0)
        , m_showDate(showDateDivider)
        , m_showAuthor(showAuthor && !msg.isMine && !m_isFeed)
        , m_cache(cache)
        , m_cbs(std::move(callbacks))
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
            std::string avatarUrl;
            auto mit = memberMap.find(msg.authorId);
            if (mit != memberMap.end()) {
                avatarUrl = mit->second.profileImageUrl;
            }
            m_avatar = addChild<AvatarThumbView>(m_cache, msg.authorId, msg.authorName, avatarUrl, 11.0);

            m_authorLabel = addChild<ui::Label>(msg.authorName);
            m_authorLabel->setFontSize(11.5);
            m_authorLabel->setWeight(600);
            m_authorLabel->setElide(ui::Label::Elide::Right);
            m_authorLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                return ui::Theme::current().disabledText;
            }));
        }

        if (!m_isDeleted && m_baseType == 26) {
            if (auto rep = extractReplyInfo(msg, memberMap)) {
                m_replySrcLogId = rep->srcLogId;
                m_replyLabel = addChild<ui::Label>(rep->labelText);
                m_replyLabel->setFontSize(11);
                m_replyLabel->setElide(ui::Label::Elide::Right);
                m_replyLabel->setColor(msg.isMine
                    ? ui::ColorRecipe(ui::Color::rgb(0x4A4A4A))
                    : ui::ColorRecipe([](const ui::ColorProvider&) {
                          return ui::Theme::current().disabledText;
                      }));
            }
        }

        if (!m_isDeleted) {
            m_mediaEntries = extractMediaEntries(msg);
            m_localPaths.resize(m_mediaEntries.size());
            if (!msg.localMediaPath.empty() && !m_localPaths.empty() && isLocalNonEmptyFile(msg.localMediaPath)) {
                m_localPaths[0] = msg.localMediaPath;
            }
        }

        if (!m_isDeleted && m_baseType == 2 && (!m_mediaEntries.empty() || isLocalNonEmptyFile(msg.localMediaPath))) {
            MediaEntry entry = m_mediaEntries.empty()
                ? MediaEntry{"", "", "jpg", 0, 0, "", 0, 0}
                : m_mediaEntries[0];
            if (m_mediaEntries.empty()) {
                m_mediaEntries.push_back(entry);
                m_localPaths.resize(1, msg.localMediaPath);
            }
            std::string initLocal = m_localPaths[0];
            m_singlePhoto = addChild<PhotoTileView>(
                m_cache,
                initLocal,
                entry.url,
                entry.ext,
                msg.chatId,
                msg.logId,
                false,
                10.0,
                [this]() {
                    if (m_cbs.onOpenViewer) {
                        m_cbs.onOpenViewer(m_mediaEntries, m_localPaths, m_msg.logId, 0);
                    }
                },
                [this](ui::PointF winPos) {
                    if (m_cbs.onContextMenu) m_cbs.onContextMenu(m_msg, m_localPaths, winPos);
                },
                [this](const std::string& resolved) {
                    if (!m_localPaths.empty()) m_localPaths[0] = resolved;
                },
                [this]() { requestLayout(); });
        } else if (!m_isDeleted && m_baseType == 27 && !m_mediaEntries.empty()) {
            const size_t n = m_mediaEntries.size();
            for (size_t i = 0; i < n; ++i) {
                const auto& e = m_mediaEntries[i];
                std::string fetchUrl = e.thumbnailUrl.empty() ? e.url : e.thumbnailUrl;
                std::string initLocal = (i == 0 && !m_localPaths[0].empty()) ? m_localPaths[0] : "";
                auto* tile = addChild<PhotoTileView>(
                    m_cache,
                    initLocal,
                    fetchUrl,
                    e.thumbnailUrl.empty() ? e.ext : "jpg",
                    msg.chatId,
                    msg.logId,
                    true,
                    8.0,
                    [this, i]() {
                        if (m_cbs.onOpenViewer) {
                            m_cbs.onOpenViewer(m_mediaEntries, m_localPaths, m_msg.logId, i);
                        }
                    },
                    [this](ui::PointF winPos) {
                        if (m_cbs.onContextMenu) m_cbs.onContextMenu(m_msg, m_localPaths, winPos);
                    },
                    [this, i, useThumb = !e.thumbnailUrl.empty()](const std::string& resolved) {
                        if (!useThumb && i < m_localPaths.size()) {
                            m_localPaths[i] = resolved;
                        }
                    },
                    nullptr);
                m_photoTiles.push_back(tile);
            }
        } else if (!m_isDeleted && (m_baseType == 6 || m_baseType == 12 || m_baseType == 20 || m_baseType == 22 || m_baseType == 25) && !m_mediaEntries.empty()) {
            m_stickerOnly = true;
            m_emoticonView = addChild<EmoticonView>(
                ownerWindow,
                m_cache,
                m_mediaEntries[0],
                msg.chatId,
                msg.logId,
                [this]() {
                    if (m_cbs.onOpenViewer) {
                        m_cbs.onOpenViewer(m_mediaEntries, m_localPaths, m_msg.logId, 0);
                    }
                },
                [this](ui::PointF winPos) {
                    if (m_cbs.onContextMenu) m_cbs.onContextMenu(m_msg, m_localPaths, winPos);
                },
                [this](const std::string& resolved) {
                    if (!m_localPaths.empty()) m_localPaths[0] = resolved;
                });
        } else if (!m_isDeleted && (m_baseType == 3 || m_baseType == 5 || m_baseType == 18) && !m_mediaEntries.empty()) {
            m_mediaCard = addChild<MediaCardView>(
                m_baseType,
                m_mediaEntries[0],
                msg.isMine,
                [this]() {
                    if (m_cbs.onOpenMediaCard && !m_mediaEntries.empty()) {
                        m_cbs.onOpenMediaCard(m_msg, m_mediaEntries[0]);
                    }
                },
                [this](ui::PointF winPos) {
                    if (m_cbs.onContextMenu) m_cbs.onContextMenu(m_msg, m_localPaths, winPos);
                });
        } else if (!m_isDeleted && (m_baseType == 71 || m_baseType == 72)) {
            if (auto card = extractKakaoLinkCard(msg)) {
                m_hasLinkCard = true;
                if (!card->serviceName.empty()) {
                    m_cardServiceLabel = addChild<ui::Label>(card->serviceName);
                    m_cardServiceLabel->setFontSize(10.5);
                    m_cardServiceLabel->setWeight(700);
                    m_cardServiceLabel->setElide(ui::Label::Elide::Right);
                    m_cardServiceLabel->setColor(ui::Color::rgb(0x6B7280));
                }
                if (!card->thumbUrl.empty()) {
                    m_cardThumb = addChild<PhotoTileView>(
                        m_cache,
                        "",
                        card->thumbUrl,
                        "jpg",
                        msg.chatId,
                        msg.logId,
                        true,
                        8.0,
                        nullptr,
                        [this](ui::PointF winPos) {
                            if (m_cbs.onContextMenu) m_cbs.onContextMenu(m_msg, m_localPaths, winPos);
                        },
                        nullptr,
                        nullptr);
                }
                if (!card->title.empty()) {
                    m_cardTitleLabel = addChild<ui::Label>(card->title);
                    m_cardTitleLabel->setFontSize(13);
                    m_cardTitleLabel->setWeight(700);
                    m_cardTitleLabel->setWrap(true);
                    m_cardTitleLabel->setColor(msg.isMine
                        ? ui::ColorRecipe(ui::Color::rgb(0x1E1E1E))
                        : ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().text; }));
                }
                if (!card->description.empty()) {
                    m_cardDescLabel = addChild<ui::Label>(card->description);
                    m_cardDescLabel->setFontSize(12);
                    m_cardDescLabel->setWrap(true);
                    m_cardDescLabel->setMaximumLineCount(8);
                    m_cardDescLabel->setColor(msg.isMine
                        ? ui::ColorRecipe(ui::Color::rgb(0x374151))
                        : ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().disabledText; }));
                }
                size_t btnMax = std::min<size_t>(2, card->buttons.size());
                for (size_t i = 0; i < btnMax; ++i) {
                    const auto& b = card->buttons[i];
                    auto* btn = addChild<ui::Button>(b.title);
                    std::string targetUrl = b.url;
                    btn->onClicked = [this, targetUrl]() {
                        if (isSafeHttpUrl(targetUrl) && m_cbs.onOpenUrl) {
                            m_cbs.onOpenUrl(targetUrl);
                        }
                    };
                    m_cardButtons.push_back(btn);
                }
            }
        }

        const bool suppressText = !m_isDeleted && (
            m_stickerOnly
            || m_mediaCard != nullptr
            || m_hasLinkCard
            || ((m_singlePhoto || !m_photoTiles.empty()) && isRedundantMediaPlaceholderText(m_baseType, msg.text)));

        if (!suppressText) {
            std::string displayText = formatBubbleDisplayText(msg);
            if (!displayText.empty()) {
                m_textLabel = addChild<ui::Label>();
                m_textLabel->setWrap(true);
                m_textLabel->setWrapAnywhere(true);
                m_textLabel->setFontSize(13.5);
                ui::ColorRecipe textColor = m_isDeleted
                    ? ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().disabledText; })
                    : (msg.isMine
                        ? ui::ColorRecipe(ui::Color::rgb(0x1E1E1E))
                        : ui::ColorRecipe([](const ui::ColorProvider&) { return ui::Theme::current().text; }));
                ui::ColorRecipe linkColor = msg.isMine
                    ? ui::ColorRecipe(ui::Color::rgb(0x0B57D0))
                    : ui::ColorRecipe(ui::accent::blue);
                if (!m_isDeleted && !extractFirstHttpUrl(displayText).empty()) {
                    m_textLabel->setSpans(buildTextSpansWithLinks(displayText, textColor, linkColor));
                } else {
                    m_textLabel->setText(displayText);
                    m_textLabel->setColor(textColor);
                }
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
        m_stickerOnly = false;
        m_hasLinkCard = false;
        m_msg.msgType |= 16384;
        m_msg.text = "삭제된 메시지입니다.";
        m_msg.attachment.clear();
        m_msg.localMediaPath.clear();
        m_mediaEntries.clear();
        m_localPaths.clear();

        if (m_singlePhoto) m_singlePhoto->setVisible(false);
        for (auto* t : m_photoTiles) t->setVisible(false);
        if (m_emoticonView) m_emoticonView->setVisible(false);
        if (m_mediaCard) m_mediaCard->setVisible(false);
        if (m_replyLabel) m_replyLabel->setVisible(false);
        if (m_cardServiceLabel) m_cardServiceLabel->setVisible(false);
        if (m_cardThumb) m_cardThumb->setVisible(false);
        if (m_cardTitleLabel) m_cardTitleLabel->setVisible(false);
        if (m_cardDescLabel) m_cardDescLabel->setVisible(false);
        for (auto* b : m_cardButtons) b->setVisible(false);

        if (!m_textLabel) {
            m_textLabel = addChild<ui::Label>("삭제된 메시지입니다.");
            m_textLabel->setWrap(true);
            m_textLabel->setWrapAnywhere(true);
            m_textLabel->setFontSize(13.5);
        } else {
            m_textLabel->setText("삭제된 메시지입니다.");
            m_textLabel->setVisible(true);
        }
        m_textLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
        requestLayout();
        requestPaint();
    }

    void setLocalMediaPath(const std::string& path)
    {
        if (m_isDeleted || m_isFeed || !isLocalNonEmptyFile(path)) return;
        m_msg.localMediaPath = path;
        if (!m_localPaths.empty()) m_localPaths[0] = path;
        if (m_singlePhoto) {
            m_singlePhoto->setLocalPath(path);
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

    void setHighlighted(bool highlighted)
    {
        if (m_highlighted == highlighted) return;
        m_highlighted = highlighted;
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
        if (event.button == ui::MouseButton::Right) {
            if (m_cbs.onContextMenu) {
                m_cbs.onContextMenu(m_msg, m_localPaths, mapToWindow(event.position));
            }
            return;
        }
        if (event.button == ui::MouseButton::Left) {
            if (m_unreadLabel && m_unreadLabel->isVisible() && m_unreadHitRect.contains(event.position)) {
                if (m_cbs.onShowReaders) m_cbs.onShowReaders(m_msg);
                return;
            }
            if (m_replyLabel && m_replyLabel->isVisible() && m_replyRect.contains(event.position)) {
                if (m_replySrcLogId > 0 && m_cbs.onJumpToLogId) {
                    m_cbs.onJumpToLogId(m_replySrcLogId);
                }
                return;
            }
            if (m_textLabel && m_textLabel->isVisible() && m_textLabel->geometry().contains(event.position)) {
                ui::PointF localPt{
                    event.position.x - m_textLabel->geometry().x,
                    event.position.y - m_textLabel->geometry().y,
                };
                std::string link = m_textLabel->linkAt(localPt);
                if (!link.empty() && isSafeHttpUrl(link) && m_cbs.onOpenUrl) {
                    m_cbs.onOpenUrl(link);
                    return;
                }
            }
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

        const double incomingLeft = 48.0;
        if (m_showAuthor) {
            if (m_avatar) {
                m_avatar->setGeometry({10.0, y, 30.0, 30.0});
            }
            if (m_authorLabel) {
                m_authorLabel->setGeometry({incomingLeft, y, r.width - incomingLeft - 12.0, 17.0});
            }
            y += 19.0;
        }

        m_bubbleRect = {
            m_msg.isMine ? (r.width - 14.0 - m.bubbleW) : incomingLeft,
            y,
            m.bubbleW,
            m.bubbleH
        };

        if (m_stickerOnly && m_emoticonView && m_emoticonView->isVisible()) {
            m_emoticonView->setGeometry({
                m_bubbleRect.x,
                m_bubbleRect.y,
                m.imgW,
                m.imgH
            });
        } else {
            double innerY = m_bubbleRect.y + m.padY;
            const double innerX = m_bubbleRect.x + m.padX;
            const double innerW = m.bubbleW - m.padX * 2.0;

            if (m_replyLabel && m_replyLabel->isVisible()) {
                m_replyRect = {innerX, innerY, innerW, 18.0};
                m_replyLabel->setGeometry({innerX + 7.0, innerY, std::max(10.0, innerW - 7.0), 17.0});
                innerY += 22.0;
            } else {
                m_replyRect = {};
            }

            if (m_singlePhoto && m_singlePhoto->isVisible()) {
                m_singlePhoto->setGeometry({innerX, innerY, m.imgW, m.imgH});
                innerY += m.imgH + (m_textLabel && m_textLabel->isVisible() ? 6.0 : 0.0);
            } else if (!m_photoTiles.empty() && m_photoTiles[0]->isVisible()) {
                double tileY = innerY;
                for (size_t i = 0; i < m_photoTiles.size(); ++i) {
                    size_t col = i % static_cast<size_t>(m.gridCols);
                    size_t row = i / static_cast<size_t>(m.gridCols);
                    m_photoTiles[i]->setGeometry({
                        innerX + static_cast<double>(col) * (m.tileSize + m.gridGap),
                        tileY + static_cast<double>(row) * (m.tileSize + m.gridGap),
                        m.tileSize,
                        m.tileSize,
                    });
                }
                innerY += m.imgH + (m_textLabel && m_textLabel->isVisible() ? 6.0 : 0.0);
            }

            if (m_mediaCard && m_mediaCard->isVisible()) {
                m_mediaCard->setGeometry({innerX, innerY, m.cardW, m.cardH});
                innerY += m.cardH;
            }

            if (m_hasLinkCard) {
                if (m_cardServiceLabel && m_cardServiceLabel->isVisible()) {
                    m_cardServiceLabel->setGeometry({innerX, innerY, innerW, 15.0});
                    innerY += 18.0;
                }
                if (m_cardThumb && m_cardThumb->isVisible()) {
                    m_cardThumb->setGeometry({innerX, innerY, innerW, 118.0});
                    innerY += 124.0;
                }
                if (m_cardTitleLabel && m_cardTitleLabel->isVisible()) {
                    double th = m_cardTitleLabel->heightForWidth(innerW);
                    m_cardTitleLabel->setGeometry({innerX, innerY, innerW, th});
                    innerY += th + 4.0;
                }
                if (m_cardDescLabel && m_cardDescLabel->isVisible()) {
                    double dh = m_cardDescLabel->heightForWidth(innerW);
                    m_cardDescLabel->setGeometry({innerX, innerY, innerW, dh});
                    innerY += dh + 6.0;
                }
                for (auto* btn : m_cardButtons) {
                    if (btn->isVisible()) {
                        btn->setGeometry({innerX, innerY, innerW, 28.0});
                        innerY += 33.0;
                    }
                }
            }

            if (m_textLabel && m_textLabel->isVisible()) {
                m_textLabel->setGeometry({innerX, innerY, m.textW, m.textH});
            }
        }

        // Metadata (time + unread) beside bubble, bottom-aligned
        m_unreadHitRect = {};
        if (m_timeLabel) {
            double timeW = m_timeLabel->sizeHint().width;
            double unreadW = (m_unreadLabel && m_unreadLabel->isVisible())
                ? m_unreadLabel->sizeHint().width : 0.0;
            if (m_msg.isMine) {
                double metaX = m_bubbleRect.x - 6.0 - timeW;
                m_timeLabel->setGeometry({metaX, m_bubbleRect.bottom() - 15.0, timeW, 14.0});
                if (unreadW > 0) {
                    ui::RectF ur{
                        m_bubbleRect.x - 6.0 - unreadW,
                        m_bubbleRect.bottom() - 30.0,
                        unreadW,
                        14.0
                    };
                    m_unreadLabel->setGeometry(ur);
                    m_unreadHitRect = ur.adjusted(-8, -4, 6, 4);
                }
            } else {
                double metaX = m_bubbleRect.right() + 6.0;
                m_timeLabel->setGeometry({metaX, m_bubbleRect.bottom() - 15.0, timeW, 14.0});
                if (unreadW > 0) {
                    ui::RectF ur{
                        metaX,
                        m_bubbleRect.bottom() - 30.0,
                        unreadW,
                        14.0
                    };
                    m_unreadLabel->setGeometry(ur);
                    m_unreadHitRect = ur.adjusted(-4, -4, 8, 4);
                }
            }
        }
    }

    void paint(ui::Painter& painter) override
    {
        const auto& theme = ui::Theme::current();
        if (m_highlighted) {
            painter.fillRoundedRect(
                localRect().adjusted(4, 1, -4, -1),
                12,
                ui::Color::rgb(0xFEE500).withAlpha(theme.darkMode ? 0.14 : 0.24));
        }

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

        if (m_stickerOnly) {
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

        if (m_replyLabel && m_replyLabel->isVisible() && m_replyRect.height > 0) {
            ui::Color bar = m_msg.isMine
                ? ui::Color::rgb(0x3C1E1E).withAlpha(0.45)
                : ui::accent::blue;
            painter.fillRoundedRect({m_replyRect.x, m_replyRect.y + 1.0, 2.5, 15.0}, 1.2, bar);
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
        int gridCols = 1;
        double tileSize = 0.0;
        double gridGap = 4.0;
        double cardW = 0.0;
        double cardH = 0.0;
        double linkW = 0.0;
        double linkH = 0.0;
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

        if (m_stickerOnly && m_emoticonView && m_emoticonView->isVisible()) {
            m.imgW = 118.0;
            m.imgH = 118.0;
            m.bubbleW = m.imgW;
            m.bubbleH = m.imgH;
            double h = 4.0 + m.bubbleH + 4.0;
            if (m_showDate) h += 34.0;
            if (m_showAuthor) h += 19.0;
            m.totalHeight = h;
            return m;
        }

        const double sideOverhead = m_msg.isMine ? 78.0 : 108.0;
        double maxBubbleW = std::max(140.0, std::min(284.0, totalWidth - sideOverhead));
        double maxInnerW = maxBubbleW - m.padX * 2.0;

        if (m_replyLabel && m_replyLabel->isVisible()) {
            m.replyW = std::min(m_replyLabel->sizeHint().width + 10.0, maxInnerW);
            m.replyH = 22.0;
        }

        if (m_singlePhoto && m_singlePhoto->isVisible()) {
            double wHint = 0.0;
            double hHint = 0.0;
            auto nat = m_singlePhoto->naturalImageSize();
            if (nat.width > 0 && nat.height > 0) {
                wHint = nat.width;
                hHint = nat.height;
            } else if (!m_mediaEntries.empty() && m_mediaEntries[0].width > 0 && m_mediaEntries[0].height > 0) {
                wHint = m_mediaEntries[0].width;
                hHint = m_mediaEntries[0].height;
            }
            if (wHint > 0 && hHint > 0) {
                double maxImgW = std::min(238.0, maxInnerW);
                double scale = std::min({1.0, maxImgW / wHint, 240.0 / hHint});
                m.imgW = std::max(64.0, std::round(wHint * scale));
                m.imgH = std::max(64.0, std::round(hHint * scale));
            } else {
                m.imgW = std::min(190.0, maxInnerW);
                m.imgH = 142.0;
            }
        } else if (!m_photoTiles.empty() && m_photoTiles[0]->isVisible()) {
            size_t n = m_photoTiles.size();
            m.gridCols = (n == 2 || n == 4) ? 2 : 3;
            double gridMaxW = std::min(238.0, maxInnerW);
            m.tileSize = std::floor((gridMaxW - static_cast<double>(m.gridCols - 1) * m.gridGap) / m.gridCols);
            m.tileSize = std::max(54.0, m.tileSize);
            int rows = static_cast<int>((n + static_cast<size_t>(m.gridCols) - 1) / static_cast<size_t>(m.gridCols));
            m.imgW = static_cast<double>(m.gridCols) * m.tileSize + static_cast<double>(m.gridCols - 1) * m.gridGap;
            m.imgH = static_cast<double>(rows) * m.tileSize + static_cast<double>(rows - 1) * m.gridGap;
        }

        if (m_mediaCard && m_mediaCard->isVisible()) {
            m.cardW = std::min(236.0, maxInnerW);
            m.cardH = 44.0;
        }

        if (m_hasLinkCard) {
            m.linkW = std::min(242.0, maxInnerW);
            double lh = 0.0;
            if (m_cardServiceLabel && m_cardServiceLabel->isVisible()) lh += 18.0;
            if (m_cardThumb && m_cardThumb->isVisible()) lh += 124.0;
            if (m_cardTitleLabel && m_cardTitleLabel->isVisible()) {
                lh += m_cardTitleLabel->heightForWidth(m.linkW) + 4.0;
            }
            if (m_cardDescLabel && m_cardDescLabel->isVisible()) {
                lh += m_cardDescLabel->heightForWidth(m.linkW) + 6.0;
            }
            for (auto* btn : m_cardButtons) {
                if (btn->isVisible()) lh += 33.0;
            }
            m.linkH = lh;
        }

        if (m_textLabel && m_textLabel->isVisible()) {
            double natW = m_textLabel->sizeHint().width + 2.0;
            m.textW = std::min(natW, maxInnerW);
            m.textW = std::max(m.textW, 14.0);
            m.textH = m_textLabel->heightForWidth(m.textW);
        }

        double contentW = std::max({m.replyW, m.imgW, m.cardW, m.linkW, m.textW});
        bool hasImg = (m.imgH > 0);
        double contentH = m.replyH + m.imgH + m.cardH + m.linkH + m.textH
            + (hasImg && m_textLabel && m_textLabel->isVisible() ? 6.0 : 0.0);

        m.bubbleW = std::max(34.0, contentW + m.padX * 2.0);
        m.bubbleH = std::max(32.0, contentH + m.padY * 2.0);

        double h = 4.0 + m.bubbleH + 4.0;
        if (m_showDate) h += 34.0;
        if (m_showAuthor) h += 19.0;
        m.totalHeight = h;
        return m;
    }

    ChatMessage m_msg;
    int m_baseType = 1;
    bool m_isFeed = false;
    bool m_isDeleted = false;
    bool m_showDate = false;
    bool m_showAuthor = false;
    bool m_stickerOnly = false;
    bool m_hasLinkCard = false;
    bool m_highlighted = false;
    int64_t m_replySrcLogId = 0;

    MediaCache& m_cache;
    Callbacks m_cbs;
    std::vector<MediaEntry> m_mediaEntries;
    std::vector<std::string> m_localPaths;

    ui::Label* m_dateLabel = nullptr;
    ui::Label* m_feedLabel = nullptr;
    AvatarThumbView* m_avatar = nullptr;
    ui::Label* m_authorLabel = nullptr;
    ui::Label* m_replyLabel = nullptr;
    PhotoTileView* m_singlePhoto = nullptr;
    std::vector<PhotoTileView*> m_photoTiles;
    EmoticonView* m_emoticonView = nullptr;
    MediaCardView* m_mediaCard = nullptr;
    ui::Label* m_cardServiceLabel = nullptr;
    PhotoTileView* m_cardThumb = nullptr;
    ui::Label* m_cardTitleLabel = nullptr;
    ui::Label* m_cardDescLabel = nullptr;
    std::vector<ui::Button*> m_cardButtons;
    ui::Label* m_textLabel = nullptr;
    ui::Label* m_timeLabel = nullptr;
    ui::Label* m_unreadLabel = nullptr;

    ui::RectF m_bubbleRect;
    ui::RectF m_replyRect;
    ui::RectF m_unreadHitRect;
};

} // namespace

ChatRoomWindow::ChatRoomWindow(int64_t chatId,
                               MediaCache& mediaCache,
                               const RoomSummary* initialSummary)
    : m_chatId(chatId)
    , m_mediaCache(mediaCache)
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
    m_window->resize({440, 650});
    m_window->setMinimumSize({350, 440});
    m_window->setRestoreId("chat-" + std::to_string(chatId));
    m_window->onCloseRequested = [this]() {
        if (onCloseRequested) onCloseRequested(m_chatId);
    };
    m_window->onActiveChanged = [this]() {
        if (m_window->isActive()) {
            markLatestReadIfActive();
        }
    };
    m_window->addShortcut(ui::ControlModifier, ui::key::letter('f'), [this]() {
        toggleSearchBar(true);
    });
    m_window->addShortcut(0, ui::key::Escape, [this]() {
        if (m_searchBar && m_searchBar->isVisible()) {
            toggleSearchBar(false);
        } else if (m_replyTarget) {
            clearReplyTarget();
        }
    });

    m_toast = std::make_unique<ui::Toast>(m_window.get());

    m_headerMenu = std::make_unique<ui::Menu>();
    m_headerMenu->addItem("대화 내용 검색", [this]() { toggleSearchBar(true); }, "Ctrl+F");
    m_headerMenu->addItem("참여자 목록", [this]() { openMembersDialog(); });
    m_headerMenu->addItem("멤버 초대...", [this]() {
        if (onRequestInvite) onRequestInvite(m_chatId);
    });
    m_headerMenu->addItem("채팅방 이름 변경...", [this]() { openRenameDialog(); });
    m_headerMenu->addSeparator();
    m_headerMenu->addItem("채팅방 나가기", [this]() { confirmLeaveRoom(); });

    auto dropRoot = std::make_unique<ChatDropArea>();
    m_dropArea = dropRoot.get();

    auto* root = dropRoot->addChild<ui::Column>();
    root->setSpacing(0);

    // Header bar
    auto* header = root->addChild<ui::WindowHeader>(46);
    {
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.preferredHeight = 46;
        header->setLayoutHints(hh);
    }
    auto* headerRow = header->setContent<ui::Row>();
    headerRow->setSpacing(4);
    headerRow->setMargins({4, 0, 6, 0});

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

    auto* subClick = titleCol->addChild<ClickableLabel>();
    subClick->setFontSize(10.5);
    subClick->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    subClick->onClicked = [this]() { openMembersDialog(); };
    {
        ui::LayoutHints l;
        l.fillWidth = true;
        subClick->setLayoutHints(l);
    }
    m_subtitleLabel = subClick;
    updateHeaderLabels();

    auto* searchBtn = headerRow->addChild<ui::Button>("검색");
    searchBtn->onClicked = [this]() {
        bool nextOpen = !(m_searchBar && m_searchBar->isVisible());
        toggleSearchBar(nextOpen);
    };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 44;
        bh.preferredHeight = 28;
        searchBtn->setLayoutHints(bh);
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
        bh.preferredWidth = 52;
        bh.preferredHeight = 28;
        pinBtn->setLayoutHints(bh);
    }

    auto* attachHdrBtn = headerRow->addChild<PlusHeaderButton>();
    attachHdrBtn->onClicked = [this]() { openFilePicker(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 30;
        bh.preferredHeight = 30;
        attachHdrBtn->setLayoutHints(bh);
    }

    auto* moreHdrBtn = headerRow->addChild<ui::HeaderButton>("menu", 30);
    moreHdrBtn->onClicked = [this, moreHdrBtn]() {
        m_headerMenu->popupFor(moreHdrBtn, 4);
    };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 30;
        bh.preferredHeight = 30;
        moreHdrBtn->setLayoutHints(bh);
    }

    // Collapsible Search Bar
    auto* searchRow = root->addChild<ui::Row>();
    searchRow->setMargins({10, 4, 10, 6});
    searchRow->setSpacing(6);
    searchRow->setVisible(false);
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        sh.preferredHeight = 38;
        searchRow->setLayoutHints(sh);
    }
    m_searchBar = searchRow;

    m_searchField = searchRow->addChild<ui::SearchField>("메시지 내용 또는 보낸 사람 검색");
    m_searchField->onTextChanged = [this]() { runLocalAndRemoteSearch(); };
    m_searchField->onAccepted = [this]() { navigateSearchMatch(1); };
    {
        ui::LayoutHints sfh;
        sfh.fillWidth = true;
        sfh.stretch = 1;
        sfh.preferredHeight = 30;
        sfh.alignment = ui::Alignment::Center;
        m_searchField->setLayoutHints(sfh);
    }

    m_searchCountLabel = searchRow->addChild<ui::Label>("");
    m_searchCountLabel->setFontSize(11);
    m_searchCountLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    {
        ui::LayoutHints l;
        l.alignment = ui::Alignment::Center;
        l.preferredWidth = 46;
        m_searchCountLabel->setLayoutHints(l);
    }

    auto* prevMatchBtn = searchRow->addChild<ui::Button>("▲");
    prevMatchBtn->onClicked = [this]() { navigateSearchMatch(-1); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 28;
        bh.preferredHeight = 28;
        prevMatchBtn->setLayoutHints(bh);
    }

    auto* nextMatchBtn = searchRow->addChild<ui::Button>("▼");
    nextMatchBtn->onClicked = [this]() { navigateSearchMatch(1); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 28;
        bh.preferredHeight = 28;
        nextMatchBtn->setLayoutHints(bh);
    }

    auto* closeSearchBtn = searchRow->addChild<ui::Button>("✕");
    closeSearchBtn->onClicked = [this]() { toggleSearchBar(false); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 28;
        bh.preferredHeight = 28;
        closeSearchBtn->setLayoutHints(bh);
    }

    // Center ScrollView inside DropRoot
    auto* scroll = root->addChild<AutoScrollView>();
    {
        ui::LayoutHints dh;
        dh.fillWidth = true;
        dh.fillHeight = true;
        dh.stretch = 1;
        scroll->setLayoutHints(dh);
    }
    m_scrollView = scroll;
    m_messagesCol = scroll->setContent<ui::Column>();
    m_messagesCol->setSpacing(2);
    m_messagesCol->setMargins({0, 8, 0, 8});

    auto* overlay = dropRoot->addChild<DropOverlayView>();
    m_dropOverlay = overlay;

    dropRoot->onDragActiveChanged = [this](bool active) {
        m_dropOverlay->setVisible(active);
    };
    dropRoot->onDropError = [this](const std::string& msg) {
        showToast(msg);
    };
    dropRoot->onPayloadDropped = [this](const std::string& mime, const std::string& data) {
        if (mime.rfind("image/", 0) == 0) {
            std::cerr << "[DnD] image payload dropped chat_id=" << m_chatId
                      << " mime=" << mime << " bytes=" << data.size() << "\n";
            std::string ext = extFromMimeOrPath(mime, "", "png");
            std::string tmpPath = m_mediaCache.createTempFile("drop", ext, data);
            if (tmpPath.empty()) {
                showToast("드롭된 이미지를 저장할 수 없습니다.");
                return;
            }
            if (onSendFile) {
                onSendFile(m_chatId, tmpPath);
            }
            return;
        }
        auto paths = parseDroppedFilePaths(mime, data);
        std::cerr << "[DnD] file payload dropped chat_id=" << m_chatId
                  << " mime=" << mime << " bytes=" << data.size()
                  << " paths=" << paths.size() << "\n";
        if (paths.empty()) {
            showToast("첨부할 수 있는 로컬 파일이 없습니다.");
            return;
        }
        for (const auto& path : paths) {
            if (onSendFile) {
                onSendFile(m_chatId, path);
            }
        }
    };

    // Reply target banner (hidden until user selects "답장")
    auto* replyRow = root->addChild<ui::Row>();
    replyRow->setMargins({12, 4, 10, 4});
    replyRow->setSpacing(6);
    replyRow->setVisible(false);
    {
        ui::LayoutHints rh;
        rh.fillWidth = true;
        rh.preferredHeight = 28;
        replyRow->setLayoutHints(rh);
    }
    m_replyBanner = replyRow;

    m_replyBannerLabel = replyRow->addChild<ui::Label>("");
    m_replyBannerLabel->setFontSize(11.5);
    m_replyBannerLabel->setElide(ui::Label::Elide::Right);
    m_replyBannerLabel->setColor(ui::accent::blue);
    {
        ui::LayoutHints l;
        l.fillWidth = true;
        l.stretch = 1;
        l.alignment = ui::Alignment::Center;
        m_replyBannerLabel->setLayoutHints(l);
    }

    auto* cancelReplyBtn = replyRow->addChild<ui::Button>("✕");
    cancelReplyBtn->onClicked = [this]() { clearReplyTarget(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 26;
        bh.preferredHeight = 24;
        cancelReplyBtn->setLayoutHints(bh);
    }

    // Bottom composer bar
    auto* composer = root->addChild<ui::Row>();
    composer->setMargins({10, 6, 10, 10});
    composer->setSpacing(8);
    {
        ui::LayoutHints ch;
        ch.fillWidth = true;
        ch.preferredHeight = 84;
        composer->setLayoutHints(ch);
    }

    auto* input = composer->addChild<ChatInputArea>();
    input->setPlaceholder("메시지 입력 (Enter 전송 · Shift+Enter 줄바꿈)");
    input->setWrapMode(ui::TextArea::WrapMode::Wrap);
    input->setPadding({8, 8, 8, 8});
    input->setFontSize(13.5);
    input->onSendKey = [this]() { sendCurrentText(); };
    input->onSearchKey = [this]() { toggleSearchBar(true); };
    input->onEscapeKey = [this]() {
        if (m_searchBar && m_searchBar->isVisible()) {
            toggleSearchBar(false);
        } else if (m_replyTarget) {
            clearReplyTarget();
        }
    };
    input->onPasteSpecial = [this]() -> bool {
        auto mimes = ui::Clipboard::mimeTypes();
        bool hasImage = false;
        bool hasUrls = false;
        bool hasText = ui::Clipboard::hasText();
        for (const auto& m : mimes) {
            if (m == "image/png" || m == "image/jpeg" || m == "image/webp" || m == "image/gif") {
                hasImage = true;
            }
            if (m == "text/uri-list") hasUrls = true;
        }
        if (hasImage) {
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
        bch.preferredWidth = 74;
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

    auto* toolsRow = btnCol->addChild<ui::Row>();
    toolsRow->setSpacing(4);
    {
        ui::LayoutHints th;
        th.fillWidth = true;
        th.preferredHeight = 28;
        toolsRow->setLayoutHints(th);
    }

    auto* emojiBtn = toolsRow->addChild<ui::Button>("😊");
    emojiBtn->onClicked = [this, emojiBtn]() { openEmojiMenu(emojiBtn); };
    {
        ui::LayoutHints eh;
        eh.preferredWidth = 34;
        eh.fillHeight = true;
        emojiBtn->setLayoutHints(eh);
    }

    auto* attachBtn = toolsRow->addChild<ui::Button>("첨부");
    attachBtn->onClicked = [this]() { openFilePicker(); };
    {
        ui::LayoutHints ah;
        ah.fillWidth = true;
        ah.stretch = 1;
        ah.fillHeight = true;
        attachBtn->setLayoutHints(ah);
    }

    m_window->setContentView(std::move(dropRoot));
}

ChatRoomWindow::~ChatRoomWindow()
{
    *m_alive = false;
    m_confirmDialog.reset();
    m_infoDialog.reset();
    m_imageViewer.reset();
    m_headerMenu.reset();
    m_msgMenu.reset();
    m_emojiMenu.reset();
    m_fileChooser.reset();
    m_toast.reset();
    if (m_messagesCol) {
        while (!m_messagesCol->children().empty()) {
            auto* c = m_messagesCol->children().back().get();
            m_messagesCol->takeChild(c);
        }
    }
    if (m_window) {
        m_window->setContentView(nullptr);
    }
    m_window.reset();
}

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

bool ChatRoomWindow::isActive() const
{
    return m_window && m_window->isActive();
}

void ChatRoomWindow::rebuildMemberMap()
{
    m_memberMap.clear();
    for (const auto& m : m_members) {
        m_memberMap[m.userId] = m;
    }
}

void ChatRoomWindow::updateHeaderLabels()
{
    std::string title = m_room.title.empty() ? "대화방" : m_room.title;
    m_window->setTitle(title);
    m_titleLabel->setText(title);
    if (m_room.kind == "MemoChat") {
        m_subtitleLabel->setText("나와의 채팅");
    } else if (m_room.memberCount > 2) {
        m_subtitleLabel->setText("참여자 " + std::to_string(m_room.memberCount) + "명");
    } else {
        m_subtitleLabel->setText("1:1 대화");
    }
}

void ChatRoomWindow::applyRoomOpened(const RoomSummary& room,
                                     const std::vector<MemberInfo>& members,
                                     const std::vector<WatermarkInfo>& watermarks,
                                     std::vector<ChatMessage> messages,
                                     bool hasMore)
{
    m_room = room;
    if (!members.empty()) {
        m_members = members;
    }
    if (!watermarks.empty()) {
        m_watermarks = watermarks;
    }
    m_messages = std::move(messages);
    m_hasMore = hasMore;

    rebuildMemberMap();
    updateHeaderLabels();
    rebuildMessageViews(true);
    markLatestReadIfActive();
}

void ChatRoomWindow::applyRoomUpdated(const RoomSummary& room,
                                      const std::vector<MemberInfo>& members)
{
    m_room = room;
    if (!members.empty()) {
        m_members = members;
        rebuildMemberMap();
    }
    updateHeaderLabels();
}

void ChatRoomWindow::prependMessages(std::vector<ChatMessage> older, bool hasMore)
{
    m_hasMore = hasMore;
    if (!older.empty()) {
        std::unordered_set<int64_t> existingIds;
        for (const auto& m : m_messages) existingIds.insert(m.logId);
        std::vector<ChatMessage> deduped;
        deduped.reserve(older.size() + m_messages.size());
        for (auto& m : older) {
            if (existingIds.insert(m.logId).second) {
                deduped.push_back(std::move(m));
            }
        }
        if (!deduped.empty()) {
            deduped.insert(
                deduped.end(),
                std::make_move_iterator(m_messages.begin()),
                std::make_move_iterator(m_messages.end()));
            m_messages = std::move(deduped);
            rebuildMessageViews(false, true);
        }
    } else {
        rebuildMessageViews(false, false);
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

    MessageRowView::Callbacks cbs;
    cbs.onOpenViewer = [this](const std::vector<MediaEntry>& entries,
                              const std::vector<std::string>& localPaths,
                              int64_t logId,
                              size_t idx) {
        openImageViewer(entries, localPaths, logId, idx);
    };
    cbs.onOpenMediaCard = [this](const ChatMessage& m, const MediaEntry& e) {
        downloadAndOpenMedia(m, e);
    };
    cbs.onShowReaders = [this](const ChatMessage& m) { openReadersDialog(m); };
    cbs.onJumpToLogId = [this](int64_t targetId) { jumpToMessageLogId(targetId); };
    cbs.onOpenUrl = [](const std::string& url) { openTargetSafely(url); };
    cbs.onContextMenu = [this](const ChatMessage& m, const std::vector<std::string>& paths, ui::PointF pos) {
        showMessageContextMenu(m, paths, pos);
    };

    auto* row = m_messagesCol->addChild<MessageRowView>(
        msg, showDate, showAuthor, m_mediaCache, m_window.get(), m_memberMap, std::move(cbs));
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
            m.attachment.clear();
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

void ChatRoomWindow::applyReadReceipt(std::vector<ChatMessage> updatedMessages,
                                      std::vector<WatermarkInfo> watermarks)
{
    if (!watermarks.empty()) {
        m_watermarks = std::move(watermarks);
    }
    std::unordered_map<int64_t, int> unreadByLogId;
    for (const auto& u : updatedMessages) {
        unreadByLogId[u.logId] = u.unreadCount;
    }
    for (auto& m : m_messages) {
        auto it = unreadByLogId.find(m.logId);
        if (it != unreadByLogId.end()) {
            m.unreadCount = it->second;
        }
    }
    for (const auto& child : m_messagesCol->children()) {
        auto* row = dynamic_cast<MessageRowView*>(child.get());
        if (!row) continue;
        auto it = unreadByLogId.find(row->logId());
        if (it != unreadByLogId.end()) {
            row->setUnreadCount(it->second);
        }
    }
}

void ChatRoomWindow::setMediaReady(int64_t logId, const std::string& localPath)
{
    if (!isLocalNonEmptyFile(localPath)) return;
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

void ChatRoomWindow::applySearchResults(const std::string& query, std::vector<ChatMessage> results)
{
    if (!m_searchBar || !m_searchBar->isVisible()) return;
    if (m_searchField->text() != query) return;

    std::unordered_set<int64_t> seen;
    for (int64_t id : m_searchMatchIds) seen.insert(id);
    for (const auto& r : results) {
        if (seen.insert(r.logId).second) {
            m_searchMatchIds.push_back(r.logId);
        }
    }
    std::sort(m_searchMatchIds.begin(), m_searchMatchIds.end());
    if (m_searchMatchIds.empty()) {
        m_searchMatchIdx = -1;
        m_searchCountLabel->setText("0 / 0");
    } else if (m_searchMatchIdx < 0) {
        m_searchMatchIdx = static_cast<int>(m_searchMatchIds.size()) - 1;
        m_searchCountLabel->setText(
            std::to_string(m_searchMatchIdx + 1) + " / " + std::to_string(m_searchMatchIds.size()));
        jumpToMessageLogId(m_searchMatchIds[static_cast<size_t>(m_searchMatchIdx)]);
    } else {
        m_searchCountLabel->setText(
            std::to_string(m_searchMatchIdx + 1) + " / " + std::to_string(m_searchMatchIds.size()));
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

        MessageRowView::Callbacks cbs;
        cbs.onOpenViewer = [this](const std::vector<MediaEntry>& entries,
                                  const std::vector<std::string>& localPaths,
                                  int64_t logId,
                                  size_t idx) {
            openImageViewer(entries, localPaths, logId, idx);
        };
        cbs.onOpenMediaCard = [this](const ChatMessage& m, const MediaEntry& e) {
            downloadAndOpenMedia(m, e);
        };
        cbs.onShowReaders = [this](const ChatMessage& m) { openReadersDialog(m); };
        cbs.onJumpToLogId = [this](int64_t targetId) { jumpToMessageLogId(targetId); };
        cbs.onOpenUrl = [](const std::string& url) { openTargetSafely(url); };
        cbs.onContextMenu = [this](const ChatMessage& m, const std::vector<std::string>& paths, ui::PointF pos) {
            showMessageContextMenu(m, paths, pos);
        };

        auto* row = m_messagesCol->addChild<MessageRowView>(
            msg, showDate, showAuthor, m_mediaCache, m_window.get(), m_memberMap, std::move(cbs));
        if (m_highlightedLogId != 0 && msg.logId == m_highlightedLogId) {
            row->setHighlighted(true);
        }
        ui::LayoutHints rh;
        rh.fillWidth = true;
        row->setLayoutHints(rh);
    }

    auto* sc = static_cast<AutoScrollView*>(m_scrollView);
    if (scrollToBottom) {
        sc->scheduleScrollToBottom();
    } else if (preserveTopOffset) {
        sc->schedulePreserveBottomOffset(prevHeight, prevY);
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
    if (m_replyTarget) {
        ChatMessage target = *m_replyTarget;
        clearReplyTarget();
        if (onSendReply) {
            onSendReply(
                m_chatId,
                body,
                target.logId,
                target.authorId,
                target.msgType & 16383,
                formatBubbleDisplayText(target));
            return;
        }
    }
    if (onSendText) {
        onSendText(m_chatId, body);
    }
}

void ChatRoomWindow::openFilePicker()
{
    std::cerr << "[FilePicker] open chat_id=" << m_chatId << "\n";
    m_fileChooser = std::make_unique<ui::FileChooser>(m_window.get());
    m_fileChooser->setMode(ui::FileChooser::Mode::OpenFiles);
    m_fileChooser->setTitle("전송할 이미지 또는 파일 선택");
    m_fileChooser->onAccepted = [this](const std::vector<std::string>& paths, const std::string&) {
        std::cerr << "[FilePicker] accepted chat_id=" << m_chatId << " count=" << paths.size() << "\n";
        for (const auto& p : paths) {
            if (!p.empty() && onSendFile) {
                onSendFile(m_chatId, p);
            }
        }
    };
    m_fileChooser->onRejected = [this]() {
        std::cerr << "[FilePicker] rejected chat_id=" << m_chatId << "\n";
    };
    m_fileChooser->open();
}

void ChatRoomWindow::handlePaste()
{
    auto mimes = ui::Clipboard::mimeTypes();
    auto pasteImageMime = [&](const std::string& mime, const std::string& ext) -> bool {
        if (std::find(mimes.begin(), mimes.end(), mime) == mimes.end()) return false;
        std::weak_ptr<bool> weakAlive = m_alive;
        ui::Clipboard::requestData(mime, [this, weakAlive, ext](std::optional<std::string> data) {
            if (weakAlive.expired() || !data || data->empty()) return;
            std::string tmpPath = m_mediaCache.createTempFile("paste", ext, *data);
            if (!tmpPath.empty() && onSendFile) {
                onSendFile(m_chatId, tmpPath);
            }
        });
        return true;
    };

    if (pasteImageMime("image/png", "png")) return;
    if (pasteImageMime("image/jpeg", "jpg")) return;
    if (pasteImageMime("image/webp", "webp")) return;
    if (pasteImageMime("image/gif", "gif")) return;

    if (std::find(mimes.begin(), mimes.end(), "text/uri-list") != mimes.end()) {
        std::weak_ptr<bool> weakAlive = m_alive;
        ui::Clipboard::requestData("text/uri-list", [this, weakAlive](std::optional<std::string> data) {
            if (weakAlive.expired() || !data) return;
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

void ChatRoomWindow::setReplyTarget(const ChatMessage& msg)
{
    m_replyTarget = msg;
    std::string author = msg.isMine ? "나" : (msg.authorName.empty() ? "상대" : msg.authorName);
    m_replyBannerLabel->setText("↩ " + author + "에게 답장: " + truncateUtf8(formatBubbleDisplayText(msg), 36));
    m_replyBanner->setVisible(true);
    m_inputArea->setFocus(ui::FocusReason::Other);
}

void ChatRoomWindow::clearReplyTarget()
{
    m_replyTarget.reset();
    if (m_replyBanner) m_replyBanner->setVisible(false);
}

void ChatRoomWindow::toggleSearchBar(bool open)
{
    if (!m_searchBar) return;
    m_searchBar->setVisible(open);
    if (open) {
        m_searchField->setFocus(ui::FocusReason::Other);
        runLocalAndRemoteSearch();
    } else {
        m_searchMatchIds.clear();
        m_searchMatchIdx = -1;
        m_searchCountLabel->setText("");
        m_highlightedLogId = 0;
        for (const auto& child : m_messagesCol->children()) {
            if (auto* row = dynamic_cast<MessageRowView*>(child.get())) {
                row->setHighlighted(false);
            }
        }
        m_inputArea->setFocus(ui::FocusReason::Other);
    }
}

void ChatRoomWindow::runLocalAndRemoteSearch()
{
    m_searchMatchIds.clear();
    m_searchMatchIdx = -1;
    const std::string q = m_searchField->text();
    if (!containsNonSpace(q)) {
        m_searchCountLabel->setText("");
        return;
    }
    for (const auto& m : m_messages) {
        int btype = m.msgType & 16383;
        if (btype == 0 || (m.msgType & 16384) != 0) continue;
        if (containsCaseInsensitive(m.text, q) || containsCaseInsensitive(m.authorName, q)) {
            m_searchMatchIds.push_back(m.logId);
        }
    }
    if (!m_searchMatchIds.empty()) {
        m_searchMatchIdx = static_cast<int>(m_searchMatchIds.size()) - 1;
        m_searchCountLabel->setText(
            std::to_string(m_searchMatchIdx + 1) + " / " + std::to_string(m_searchMatchIds.size()));
        jumpToMessageLogId(m_searchMatchIds[static_cast<size_t>(m_searchMatchIdx)]);
    } else {
        m_searchCountLabel->setText("0 / 0");
    }
    if (onSearchMessages) {
        onSearchMessages(m_chatId, q);
    }
}

void ChatRoomWindow::navigateSearchMatch(int delta)
{
    if (m_searchMatchIds.empty()) return;
    int n = static_cast<int>(m_searchMatchIds.size());
    if (m_searchMatchIdx < 0) m_searchMatchIdx = 0;
    else m_searchMatchIdx = ((m_searchMatchIdx + delta) % n + n) % n;
    m_searchCountLabel->setText(
        std::to_string(m_searchMatchIdx + 1) + " / " + std::to_string(n));
    jumpToMessageLogId(m_searchMatchIds[static_cast<size_t>(m_searchMatchIdx)]);
}

void ChatRoomWindow::jumpToMessageLogId(int64_t logId)
{
    m_highlightedLogId = logId;
    MessageRowView* found = nullptr;
    for (const auto& child : m_messagesCol->children()) {
        auto* row = dynamic_cast<MessageRowView*>(child.get());
        if (!row) continue;
        bool match = (row->logId() == logId);
        row->setHighlighted(match);
        if (match) found = row;
    }
    if (found) {
        m_scrollView->ensureVisible(found->geometry().adjusted(0, -16, 0, 16));
    } else {
        showToast("현재 불러온 대화 범위 밖의 메시지입니다. '이전 대화 더 보기'를 눌러 주세요.");
    }
}

void ChatRoomWindow::openEmojiMenu(ui::View* anchor)
{
    m_emojiMenu = std::make_unique<ui::Menu>();
    static const char* kEmojis[] = {
        "😀 웃음", "😂 눈물웃음", "❤️ 하트", "👍 최고",
        "🙏 부탁/감사", "🎉 축하", "🔥 화이팅", "😭 슬픔",
        "🤔 고민", "👌 오케이", "✨ 반짝", "🚀 로켓",
    };
    static const char* kEmojiGlyphs[] = {
        "😀", "😂", "❤️", "👍", "🙏", "🎉", "🔥", "😭", "🤔", "👌", "✨", "🚀",
    };
    for (size_t i = 0; i < sizeof(kEmojis) / sizeof(kEmojis[0]); ++i) {
        std::string g = kEmojiGlyphs[i];
        m_emojiMenu->addItem(kEmojis[i], [this, g]() {
            std::string cur = m_inputArea->text();
            cur += g;
            m_inputArea->setText(cur);
            m_inputArea->setFocus(ui::FocusReason::Other);
        });
    }
    m_emojiMenu->popupFor(anchor, 4);
}

void ChatRoomWindow::openMembersDialog()
{
    m_infoDialog = std::make_unique<ui::DialogWindow>(
        m_window.get(),
        "참여자 목록 (" + std::to_string(std::max<int>(m_room.memberCount, static_cast<int>(m_members.size()))) + "명)",
        340);
    m_infoDialog->setHeight(360);
    m_infoDialog->setEdgeToEdge(true);
    std::weak_ptr<bool> weakAlive = m_alive;
    m_infoDialog->onClosed = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_infoDialog.reset();
        });
    };

    auto* scroll = m_infoDialog->setContent<ui::ScrollView>();
    auto* col = scroll->setContent<ui::Column>();
    col->setMargins({14, 10, 14, 14});
    col->setSpacing(6);

    if (m_members.empty()) {
        auto* empty = col->addChild<ui::Label>("참여자 정보를 불러오는 중이거나 비어 있습니다.");
        empty->setFontSize(12.5);
        empty->setWrap(true);
        empty->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
    } else {
        for (const auto& mem : m_members) {
            auto* row = col->addChild<ui::Row>();
            row->setSpacing(10);
            ui::LayoutHints rh;
            rh.fillWidth = true;
            rh.preferredHeight = 38;
            row->setLayoutHints(rh);

            auto* av = row->addChild<AvatarThumbView>(
                m_mediaCache, mem.userId, mem.nickname, mem.profileImageUrl, 11.0);
            ui::LayoutHints ah;
            ah.preferredWidth = 32;
            ah.preferredHeight = 32;
            ah.alignment = ui::Alignment::Center;
            av->setLayoutHints(ah);

            auto* lbl = row->addChild<ui::Label>(mem.nickname);
            lbl->setFontSize(13.5);
            lbl->setWeight(600);
            lbl->setElide(ui::Label::Elide::Right);
            ui::LayoutHints lh;
            lh.fillWidth = true;
            lh.stretch = 1;
            lh.alignment = ui::Alignment::Center;
            lbl->setLayoutHints(lh);
        }
    }

    m_infoDialog->show();
}

void ChatRoomWindow::openReadersDialog(const ChatMessage& msg)
{
    std::unordered_map<int64_t, int64_t> wmMap;
    for (const auto& w : m_watermarks) {
        wmMap[w.userId] = w.watermark;
    }

    std::vector<MemberInfo> readers;
    std::vector<MemberInfo> unreaders;
    for (const auto& m : m_members) {
        auto it = wmMap.find(m.userId);
        bool read = (it != wmMap.end() && it->second >= msg.logId)
            || (msg.authorId > 0 && m.userId == msg.authorId);
        if (read) readers.push_back(m);
        else unreaders.push_back(m);
    }

    m_infoDialog = std::make_unique<ui::DialogWindow>(m_window.get(), "읽음 확인", 340);
    m_infoDialog->setHeight(380);
    m_infoDialog->setEdgeToEdge(true);
    std::weak_ptr<bool> weakAlive = m_alive;
    m_infoDialog->onClosed = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_infoDialog.reset();
        });
    };

    auto* scroll = m_infoDialog->setContent<ui::ScrollView>();
    auto* col = scroll->setContent<ui::Column>();
    col->setMargins({14, 10, 14, 14});
    col->setSpacing(6);

    auto addSection = [&](const std::string& title, const std::vector<MemberInfo>& list, const std::string& emptyNote) {
        auto* hdr = col->addChild<ui::Label>(title);
        hdr->setFontSize(12);
        hdr->setWeight(700);
        hdr->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.margins = {0, 6, 0, 2};
        hdr->setLayoutHints(hh);

        if (list.empty()) {
            auto* none = col->addChild<ui::Label>(emptyNote);
            none->setFontSize(12);
            none->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
                return ui::Theme::current().disabledText;
            }));
            return;
        }
        for (const auto& mem : list) {
            auto* row = col->addChild<ui::Row>();
            row->setSpacing(8);
            ui::LayoutHints rh;
            rh.fillWidth = true;
            rh.preferredHeight = 34;
            row->setLayoutHints(rh);

            auto* av = row->addChild<AvatarThumbView>(
                m_mediaCache, mem.userId, mem.nickname, mem.profileImageUrl, 10.0);
            ui::LayoutHints ah;
            ah.preferredWidth = 28;
            ah.preferredHeight = 28;
            ah.alignment = ui::Alignment::Center;
            av->setLayoutHints(ah);

            auto* lbl = row->addChild<ui::Label>(mem.nickname);
            lbl->setFontSize(13);
            lbl->setElide(ui::Label::Elide::Right);
            ui::LayoutHints lh;
            lh.fillWidth = true;
            lh.stretch = 1;
            lh.alignment = ui::Alignment::Center;
            lbl->setLayoutHints(lh);
        }
    };

    if (m_room.memberCount >= 100 || m_watermarks.empty()) {
        auto* note = col->addChild<ui::Label>(
            m_room.memberCount >= 100
                ? "100명 이상 오픈채팅/단체방은 읽음 세부 목록이 제공되지 않습니다."
                : "읽음 워터마크 정보를 아직 불러오지 못했습니다. 방을 다시 열면 동기화됩니다.");
        note->setFontSize(12.5);
        note->setWrap(true);
        note->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
    } else {
        int unreadDisplay = std::max<int>(msg.unreadCount, static_cast<int>(unreaders.size()));
        int readDisplay = std::max<int>(static_cast<int>(readers.size()), m_room.memberCount - unreadDisplay);
        addSection("읽은 사람 (" + std::to_string(readDisplay) + "명)", readers, "아직 읽은 사람이 없습니다.");
        addSection("안 읽은 사람 (" + std::to_string(unreadDisplay) + "명)", unreaders, "모두 읽었습니다.");
    }

    m_infoDialog->show();
}

void ChatRoomWindow::openRenameDialog()
{
    m_infoDialog = std::make_unique<ui::DialogWindow>(m_window.get(), "채팅방 이름 변경", 340);
    std::weak_ptr<bool> weakAlive = m_alive;
    m_infoDialog->onClosed = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_infoDialog.reset();
        });
    };

    auto* col = m_infoDialog->setContent<ui::Column>();
    col->setSpacing(10);

    auto* field = col->addChild<ui::TextField>(m_room.title);
    field->setPlaceholder("새 채팅방 이름");
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 38;
        field->setLayoutHints(lh);
    }

    auto* btnRow = col->addChild<ui::Row>();
    btnRow->setSpacing(8);
    {
        ui::LayoutHints bh;
        bh.fillWidth = true;
        bh.preferredHeight = 34;
        btnRow->setLayoutHints(bh);
    }
    btnRow->addStretch(1);

    auto* cancelBtn = btnRow->addChild<ui::Button>("취소");
    cancelBtn->onClicked = [this]() {
        if (m_infoDialog) m_infoDialog->close();
    };
    {
        ui::LayoutHints bh;
        bh.preferredWidth = 72;
        bh.preferredHeight = 32;
        cancelBtn->setLayoutHints(bh);
    }

    auto submit = [this, field]() {
        std::string next = field->text();
        if (containsNonSpace(next) && onSetRoomTitle) {
            onSetRoomTitle(m_chatId, next);
        }
        if (m_infoDialog) m_infoDialog->close();
    };
    field->onAccepted = submit;

    auto* okBtn = btnRow->addChild<ui::Button>("변경");
    okBtn->onClicked = submit;
    {
        ui::LayoutHints bh;
        bh.preferredWidth = 72;
        bh.preferredHeight = 32;
        okBtn->setLayoutHints(bh);
    }

    m_infoDialog->show();
    field->setFocus(ui::FocusReason::Other);
}

void ChatRoomWindow::confirmLeaveRoom()
{
    m_confirmDialog = std::make_unique<ui::ConfirmDialog>(
        m_window.get(),
        "채팅방 나가기",
        "정말 이 채팅방에서 나가시겠습니까? 대화 목록에서 제거됩니다.");
    m_confirmDialog->setConfirmText("나가기");
    m_confirmDialog->setCancelText("취소");
    m_confirmDialog->setDestructive(true);
    std::weak_ptr<bool> weakAlive = m_alive;
    m_confirmDialog->onAccepted = [this, weakAlive]() {
        if (onLeaveRoom) onLeaveRoom(m_chatId);
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_confirmDialog.reset();
        });
    };
    m_confirmDialog->onRejected = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_confirmDialog.reset();
        });
    };
    m_confirmDialog->show();
}

void ChatRoomWindow::confirmDeleteMessage(const ChatMessage& msg)
{
    m_confirmDialog = std::make_unique<ui::ConfirmDialog>(
        m_window.get(),
        "메시지 삭제",
        "모든 대화 상대방에게서 이 메시지가 삭제됩니다.");
    m_confirmDialog->setConfirmText("삭제");
    m_confirmDialog->setCancelText("취소");
    m_confirmDialog->setDestructive(true);
    int64_t logId = msg.logId;
    std::weak_ptr<bool> weakAlive = m_alive;
    m_confirmDialog->onAccepted = [this, weakAlive, logId]() {
        if (onDeleteMessage) onDeleteMessage(m_chatId, logId);
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_confirmDialog.reset();
        });
    };
    m_confirmDialog->onRejected = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_confirmDialog.reset();
        });
    };
    m_confirmDialog->show();
}

void ChatRoomWindow::showMessageContextMenu(const ChatMessage& msg,
                                            const std::vector<std::string>& cachedPaths,
                                            ui::PointF windowPos)
{
    const bool isDeleted = (msg.msgType & 16384) != 0;
    const int baseType = msg.msgType & 16383;
    const auto entries = isDeleted ? std::vector<MediaEntry>{} : extractMediaEntries(msg);

    m_msgMenu = std::make_unique<ui::Menu>();
    if (!isDeleted) {
        std::string copyStr = formatBubbleDisplayText(msg);
        if (!copyStr.empty()) {
            m_msgMenu->addItem("복사", [this, copyStr]() {
                ui::Clipboard::setText(copyStr);
                showToast("메시지를 복사했습니다.");
            });
        }
        m_msgMenu->addItem("답장", [this, msg]() { setReplyTarget(msg); });
    }

    int total = std::max(1, m_room.memberCount);
    int unread = std::clamp(msg.unreadCount, 0, total);
    int read = std::max(0, total - unread);
    m_msgMenu->addItem(
        "읽음 확인 (" + std::to_string(read) + "/" + std::to_string(total) + "명)",
        [this, msg]() { openReadersDialog(msg); });

    if (!isDeleted && !entries.empty()) {
        std::string existingLocal = cachedPaths.empty() ? msg.localMediaPath : cachedPaths[0];
        if (baseType == 2 || baseType == 27 || baseType == 6 || baseType == 12 || baseType == 20 || baseType == 22 || baseType == 25) {
            m_msgMenu->addItem("크게 보기", [this, entries, cachedPaths, logId = msg.logId]() {
                openImageViewer(entries, cachedPaths, logId, 0);
            });
            m_msgMenu->addItem("이미지 복사", [this, msg, entry = entries[0], existingLocal]() {
                copyImageEntry(msg, entry, existingLocal);
            });
        } else {
            m_msgMenu->addItem("열기", [this, msg, entry = entries[0]]() {
                downloadAndOpenMedia(msg, entry);
            });
        }
        m_msgMenu->addItem("다른 이름으로 저장...", [this, msg, entry = entries[0], existingLocal]() {
            saveMediaEntryAs(msg, entry, existingLocal);
        });
    }

    if (!isDeleted) {
        std::string url = extractFirstHttpUrl(msg.text);
        if (!url.empty() && isSafeHttpUrl(url)) {
            m_msgMenu->addItem("링크 열기", [url]() { openTargetSafely(url); });
        }
    }

    if (msg.isMine && !isDeleted) {
        m_msgMenu->addSeparator();
        m_msgMenu->addItem("메시지 삭제", [this, msg]() { confirmDeleteMessage(msg); });
    }

    m_msgMenu->popup(m_window.get(), windowPos);
}

void ChatRoomWindow::openImageViewer(const std::vector<MediaEntry>& entries,
                                     const std::vector<std::string>& localPaths,
                                     int64_t logId,
                                     size_t initialIdx)
{
    std::vector<ImageViewerWindow::Item> items;
    items.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        ImageViewerWindow::Item it;
        it.url = entries[i].url;
        it.ext = entries[i].ext.empty() ? "jpg" : entries[i].ext;
        it.chatId = m_chatId;
        it.logId = logId;
        if (i < localPaths.size() && isLocalNonEmptyFile(localPaths[i])) {
            it.localPath = localPaths[i];
        }
        items.push_back(std::move(it));
    }
    if (items.empty()) return;

    m_imageViewer = std::make_unique<ImageViewerWindow>(m_mediaCache, std::move(items), initialIdx);
    std::weak_ptr<bool> weakAlive = m_alive;
    m_imageViewer->onClosed = [this, weakAlive]() {
        cutefish::base::EventLoop::current()->post([this, weakAlive]() {
            if (!weakAlive.expired()) m_imageViewer.reset();
        });
    };
    m_imageViewer->show();
}

void ChatRoomWindow::downloadAndOpenMedia(const ChatMessage& msg, const MediaEntry& entry)
{
    if (isLocalNonEmptyFile(msg.localMediaPath)) {
        openTargetSafely(msg.localMediaPath);
        return;
    }
    if (auto cached = m_mediaCache.cachedPathIfExists(entry.url)) {
        openTargetSafely(*cached);
        return;
    }
    showToast("다운로드 중...");
    std::weak_ptr<bool> weakAlive = m_alive;
    m_mediaCache.fetchUrl(entry.url, entry.ext, msg.chatId, msg.logId, true,
        [this, weakAlive](const std::string& path) {
            if (weakAlive.expired()) return;
            if (path.empty()) {
                showToast("파일 다운로드에 실패했습니다.");
            } else {
                openTargetSafely(path);
            }
        });
}

void ChatRoomWindow::saveMediaEntryAs(const ChatMessage& msg,
                                      const MediaEntry& entry,
                                      const std::string& existingLocalPath)
{
    auto openSaveDialog = [this, entry](const std::string& localSrc) {
        m_fileChooser = std::make_unique<ui::FileChooser>(m_window.get());
        m_fileChooser->setMode(ui::FileChooser::Mode::SaveFile);
        m_fileChooser->setTitle("다른 이름으로 저장");
        std::string suggested = !entry.fileName.empty()
            ? entry.fileName
            : ("kakao_media." + (entry.ext.empty() ? "dat" : entry.ext));
        m_fileChooser->setCurrentFile(suggested);
        m_fileChooser->onAccepted = [this, localSrc](const std::vector<std::string>& paths, const std::string&) {
            if (paths.empty() || paths[0].empty()) return;
            if (MediaCache::saveFileAs(localSrc, paths[0])) {
                showToast("저장했습니다.");
            } else {
                showToast("저장에 실패했습니다.");
            }
        };
        m_fileChooser->open();
    };

    if (isLocalNonEmptyFile(existingLocalPath)) {
        openSaveDialog(existingLocalPath);
        return;
    }
    if (auto cached = m_mediaCache.cachedPathIfExists(entry.url)) {
        openSaveDialog(*cached);
        return;
    }
    showToast("파일 준비 중...");
    std::weak_ptr<bool> weakAlive = m_alive;
    m_mediaCache.fetchUrl(entry.url, entry.ext, msg.chatId, msg.logId, true,
        [this, weakAlive, openSaveDialog](const std::string& path) {
            if (weakAlive.expired()) return;
            if (path.empty()) {
                showToast("파일을 불러오지 못했습니다.");
            } else {
                openSaveDialog(path);
            }
        });
}

void ChatRoomWindow::copyImageEntry(const ChatMessage& msg,
                                    const MediaEntry& entry,
                                    const std::string& existingLocalPath)
{
    auto doCopy = [this, ext = entry.ext](const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return;
        std::ostringstream buf;
        buf << in.rdbuf();
        std::string bytes = buf.str();
        if (bytes.empty()) return;

        std::string mime = "image/jpeg";
        if (ext == "png") mime = "image/png";
        else if (ext == "gif") mime = "image/gif";
        else if (ext == "webp") mime = "image/webp";

        ui::MimeData data;
        data.setData(mime, bytes);
        data.setUrls({"file://" + path});
        ui::Clipboard::setMimeData(data);
        showToast("이미지를 클립보드에 복사했습니다.");
    };

    if (isLocalNonEmptyFile(existingLocalPath)) {
        doCopy(existingLocalPath);
        return;
    }
    if (auto cached = m_mediaCache.cachedPathIfExists(entry.url)) {
        doCopy(*cached);
        return;
    }
    std::weak_ptr<bool> weakAlive = m_alive;
    m_mediaCache.fetchUrl(entry.url, entry.ext, msg.chatId, msg.logId, true,
        [this, weakAlive, doCopy](const std::string& path) {
            if (weakAlive.expired() || path.empty()) return;
            doCopy(path);
        });
}

} // namespace cutefish_kakao
