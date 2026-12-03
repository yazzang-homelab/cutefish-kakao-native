#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

#include "json.h"

namespace cutefish_kakao {

struct FriendInfo
{
    int64_t userId = 0;
    std::string nickname;
    std::string statusMessage;
    std::string profileImageUrl;
    bool favorite = false;
};

struct MemberInfo
{
    int64_t userId = 0;
    std::string nickname;
    std::string profileImageUrl;
};

struct WatermarkInfo
{
    int64_t userId = 0;
    int64_t watermark = 0;
};

struct MediaEntry
{
    std::string url;
    std::string thumbnailUrl;
    std::string ext;
    int width = 0;
    int height = 0;
    std::string fileName;
    int64_t size = 0;
    int duration = 0;
};

struct KakaoLinkButton
{
    std::string title;
    std::string url;
};

struct KakaoLinkCard
{
    std::string serviceName;
    std::string iconUrl;
    std::string thumbUrl;
    std::string title;
    std::string description;
    std::vector<KakaoLinkButton> buttons;
};

struct RoomSummary
{
    int64_t chatId = 0;
    std::string title;
    std::string kind;
    int memberCount = 2;
    int64_t unreadCount = 0;
    std::string lastMessage;
    int64_t lastLogId = 0;
    int64_t lastSeenLogId = 0;
    int64_t lastSendAt = 0;
};

struct ChatMessage
{
    int64_t chatId = 0;
    int64_t logId = 0;
    int64_t authorId = 0;
    std::string authorName;
    int msgType = 1;
    std::string text;
    std::string attachment;
    std::string localMediaPath;
    int64_t sendAt = 0;
    int unreadCount = 0;
    bool isMine = false;
};

inline FriendInfo friendFromJson(const Json& j)
{
    FriendInfo f;
    f.userId = j.at("user_id").asInt64();
    f.nickname = j.at("nickname").asString();
    f.statusMessage = j.at("status_message").asString();
    f.profileImageUrl = j.at("profile_image_url").asString();
    f.favorite = j.at("favorite").asBool();
    return f;
}

inline MemberInfo memberFromJson(const Json& j)
{
    MemberInfo m;
    m.userId = j.at("user_id").asInt64();
    m.nickname = j.at("nickname").asString();
    m.profileImageUrl = j.at("profile_image_url").asString();
    return m;
}

inline WatermarkInfo watermarkFromJson(const Json& j)
{
    WatermarkInfo w;
    w.userId = j.at("user_id").asInt64();
    w.watermark = j.at("watermark").asInt64();
    return w;
}

inline RoomSummary roomFromJson(const Json& j)
{
    RoomSummary r;
    r.chatId = j.at("chat_id").asInt64();
    r.title = j.at("title").asString();
    r.kind = j.at("kind").asString();
    r.memberCount = j.at("member_count").asInt(2);
    r.unreadCount = j.at("unread_count").asInt64();
    r.lastMessage = j.at("last_message").asString();
    r.lastLogId = j.at("last_log_id").asInt64();
    r.lastSeenLogId = j.at("last_seen_log_id").asInt64();
    r.lastSendAt = j.at("last_send_at").asInt64();
    return r;
}

inline ChatMessage messageFromJson(const Json& j)
{
    ChatMessage m;
    m.chatId = j.at("chat_id").asInt64();
    m.logId = j.at("log_id").asInt64();
    m.authorId = j.at("author_id").asInt64();
    m.authorName = j.at("author_name").asString();
    m.msgType = j.at("msg_type").asInt(1);
    m.text = j.at("text").asString();
    m.attachment = j.at("attachment").asString();
    m.localMediaPath = j.at("local_media_path").asString();
    m.sendAt = j.at("send_at").asInt64();
    m.unreadCount = j.at("unread_count").asInt(0);
    m.isMine = j.at("is_mine").asBool();
    return m;
}

inline std::string formatKoreanTime(int64_t ts)
{
    if (ts <= 0) return "";
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
    localtime_r(&t, &tm);
    const char* ampm = (tm.tm_hour < 12) ? "오전" : "오후";
    int h = tm.tm_hour % 12;
    if (h == 0) h = 12;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s %d:%02d", ampm, h, tm.tm_min);
    return buf;
}

inline std::string formatKoreanDate(int64_t ts)
{
    if (ts <= 0) return "";
    static const char* kWeekdays[] = {
        "일요일", "월요일", "화요일", "수요일", "목요일", "금요일", "토요일"
    };
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%d년 %d월 %d일 %s",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  kWeekdays[tm.tm_wday % 7]);
    return buf;
}

inline int dayKey(int64_t ts)
{
    if (ts <= 0) return 0;
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
    localtime_r(&t, &tm);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

inline std::string formatListTime(int64_t ts)
{
    if (ts <= 0) return "";
    std::time_t now = std::time(nullptr);
    std::tm nowTm{};
    localtime_r(&now, &nowTm);

    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
    localtime_r(&t, &tm);

    if (tm.tm_year == nowTm.tm_year && tm.tm_yday == nowTm.tm_yday) {
        return formatKoreanTime(ts);
    }
    if (tm.tm_year == nowTm.tm_year && tm.tm_yday + 1 == nowTm.tm_yday) {
        return "어제";
    }
    char buf[32];
    if (tm.tm_year == nowTm.tm_year) {
        std::snprintf(buf, sizeof(buf), "%d월 %d일", tm.tm_mon + 1, tm.tm_mday);
    } else {
        std::snprintf(buf, sizeof(buf), "%d.%02d.%02d",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    }
    return buf;
}

inline std::string urlDecode(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            char hex[3] = { in[i + 1], in[i + 2], 0 };
            char* end = nullptr;
            unsigned long v = std::strtoul(hex, &end, 16);
            if (end == hex + 2) {
                out.push_back(static_cast<char>(v));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

inline std::string fileUrlToLocalPath(const std::string& rawUrl)
{
    std::string s = rawUrl;
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
        s.pop_back();
    }
    if (s.rfind("file://", 0) == 0) {
        std::string rest = s.substr(7);
        if (rest.rfind("localhost/", 0) == 0) {
            rest = rest.substr(9);
        }
        return urlDecode(rest);
    }
    return urlDecode(s);
}

inline std::string decodeUtf16LeToUtf8(const std::string& bytes)
{
    std::string out;
    size_t i = 0;
    if (bytes.size() >= 2 &&
        static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE) {
        i = 2;
    }
    auto appendUtf8 = [&out](uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    while (i + 1 < bytes.size()) {
        uint16_t u1 = static_cast<unsigned char>(bytes[i]) |
                      (static_cast<uint16_t>(static_cast<unsigned char>(bytes[i + 1])) << 8);
        i += 2;
        if (u1 >= 0xD800 && u1 <= 0xDBFF && i + 1 < bytes.size()) {
            uint16_t u2 = static_cast<unsigned char>(bytes[i]) |
                          (static_cast<uint16_t>(static_cast<unsigned char>(bytes[i + 1])) << 8);
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                i += 2;
                uint32_t cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                appendUtf8(cp);
                continue;
            }
        }
        if (u1 != 0) {
            appendUtf8(u1);
        }
    }
    return out;
}

inline std::vector<std::string> parseDroppedFilePaths(const std::string& mime, const std::string& data)
{
    std::vector<std::string> out;
    if (data.empty()) return out;

    std::string text = data;
    if (mime == "text/x-moz-url" && data.find('\0') != std::string::npos) {
        text = decodeUtf16LeToUtf8(data);
    }

    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\0' || line.back() == ' ')) {
            line.pop_back();
        }
        size_t lead = 0;
        while (lead < line.size() && line[lead] == ' ') ++lead;
        if (lead > 0) line.erase(0, lead);
        lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    auto pushIfLocalPath = [&out](const std::string& candidate) {
        if (candidate.empty()) return;
        std::string p = fileUrlToLocalPath(candidate);
        if (!p.empty() && p.front() == '/') {
            out.push_back(std::move(p));
        }
    };

    if (mime == "x-special/gnome-copied-files") {
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i == 0 && (lines[i] == "copy" || lines[i] == "cut")) continue;
            pushIfLocalPath(lines[i]);
        }
        return out;
    }

    if (mime == "text/x-moz-url") {
        for (size_t i = 0; i < lines.size(); i += 2) {
            pushIfLocalPath(lines[i]);
        }
        return out;
    }

    for (const auto& line : lines) {
        if (line.empty() || line.front() == '#') continue;
        pushIfLocalPath(line);
    }
    return out;
}

inline std::string extFromPathOrUrl(const std::string& pathOrUrl)
{
    if (pathOrUrl.empty()) return {};
    size_t q = pathOrUrl.find_first_of("?#");
    std::string clean = (q == std::string::npos) ? pathOrUrl : pathOrUrl.substr(0, q);
    size_t slash = clean.find_last_of('/');
    std::string last = (slash == std::string::npos) ? clean : clean.substr(slash + 1);
    size_t dot = last.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= last.size()) return {};
    std::string ext = last.substr(dot + 1);
    if (ext.size() > 10) return {};
    for (char& c : ext) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc)) return {};
        c = static_cast<char>(std::tolower(uc));
    }
    return ext;
}

inline std::string extFromMimeOrPath(const std::string& mime,
                                     const std::string& pathOrUrl,
                                     const std::string& fallback)
{
    std::string m = mime;
    size_t semi = m.find(';');
    if (semi != std::string::npos) m.resize(semi);
    for (char& c : m) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (m == "image/jpeg" || m == "image/jpg") return "jpg";
    if (m == "image/png") return "png";
    if (m == "image/gif") return "gif";
    if (m == "image/webp") return "webp";
    if (m == "video/mp4") return "mp4";
    if (m == "video/quicktime") return "mov";
    if (m == "video/webm") return "webm";
    if (m == "audio/m4a" || m == "audio/mp4") return "m4a";
    if (m == "audio/mpeg") return "mp3";
    std::string e = extFromPathOrUrl(pathOrUrl);
    if (!e.empty()) return e;
    return fallback;
}

inline std::vector<MediaEntry> extractMediaEntries(const ChatMessage& msg)
{
    std::vector<MediaEntry> out;
    if ((msg.msgType & 16384) != 0 || msg.attachment.empty()) return out;
    Json att;
    if (!Json::parse(msg.attachment, att) || !att.isObject()) return out;

    const int baseType = msg.msgType & 16383;
    if (baseType == 2) {
        MediaEntry e;
        std::string k = att.at("k").asString();
        e.thumbnailUrl = att.at("thumbnailUrl").asString();
        e.url = att.at("url").asString();
        if (e.url.empty() && !k.empty()) {
            e.url = "https://dn-m.talk.kakao.com/talkm/" + k;
        }
        if (e.url.empty()) e.url = e.thumbnailUrl;
        if (e.url.empty()) return out;
        e.fileName = att.at("name").asString();
        e.ext = extFromMimeOrPath(
            att.at("mt").asString(),
            !e.fileName.empty() ? e.fileName : (!k.empty() ? k : e.url),
            "jpg");
        e.width = att.at("w").asInt(0);
        e.height = att.at("h").asInt(0);
        e.size = att.at("s").asInt64(att.at("size").asInt64(0));
        out.push_back(std::move(e));
        return out;
    }

    if (baseType == 27) {
        const auto& imageUrls = att.at("imageUrls").asArray();
        const auto& thumbUrls = att.at("thumbnailUrls").asArray();
        const auto& kl = att.at("kl").asArray();
        const auto& wl = att.at("wl").asArray();
        const auto& hl = att.at("hl").asArray();
        const auto& sl = att.at("sl").asArray();
        const auto& mtl = att.at("mtl").asArray();
        size_t count = std::max({imageUrls.size(), kl.size(), thumbUrls.size()});
        for (size_t i = 0; i < count; ++i) {
            MediaEntry e;
            std::string k = (i < kl.size()) ? kl[i].asString() : std::string();
            std::string img = (i < imageUrls.size()) ? imageUrls[i].asString() : std::string();
            e.thumbnailUrl = (i < thumbUrls.size()) ? thumbUrls[i].asString() : std::string();
            e.url = !img.empty()
                ? img
                : (!k.empty() ? ("https://dn-m.talk.kakao.com/talkm/" + k) : e.thumbnailUrl);
            if (e.url.empty()) continue;
            std::string mt = (i < mtl.size()) ? mtl[i].asString() : std::string();
            e.ext = extFromMimeOrPath(mt, !k.empty() ? k : e.url, "jpg");
            e.width = (i < wl.size()) ? wl[i].asInt(0) : 0;
            e.height = (i < hl.size()) ? hl[i].asInt(0) : 0;
            e.size = (i < sl.size()) ? sl[i].asInt64(0) : 0;
            out.push_back(std::move(e));
        }
        return out;
    }

    if (baseType == 6 || baseType == 12 || baseType == 20 || baseType == 22 || baseType == 25) {
        MediaEntry e;
        std::string rawUrl = att.at("url").asString();
        std::string path = att.at("path").asString();
        if (path.empty()) path = att.at("emoticonItemPath").asString();
        if (!rawUrl.empty()) {
            e.url = rawUrl;
        } else if (!path.empty()) {
            if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
                e.url = path;
            } else {
                while (!path.empty() && path.front() == '/') path.erase(path.begin());
                e.url = "https://item.kakaocdn.net/dw/" + path;
            }
        }
        if (e.url.empty()) return out;
        e.ext = extFromMimeOrPath("", !path.empty() ? path : e.url, baseType == 12 ? "png" : "webp");
        e.width = att.at("w").asInt(att.at("width").asInt(0));
        e.height = att.at("h").asInt(att.at("height").asInt(0));
        e.fileName = att.at("alt").asString();
        if (e.fileName.empty()) e.fileName = att.at("name").asString();
        out.push_back(std::move(e));
        return out;
    }

    if (baseType == 3) {
        MediaEntry e;
        std::string tk = att.at("tk").asString();
        if (tk.empty()) tk = att.at("tkh").asString();
        e.url = att.at("url").asString();
        if (e.url.empty()) e.url = att.at("urlh").asString();
        if (e.url.empty() && !tk.empty()) {
            e.url = "https://dn-v.talk.kakao.com/talkv/" + tk;
        }
        if (e.url.empty()) return out;
        e.thumbnailUrl = att.at("thumbnailUrl").asString();
        e.ext = extFromMimeOrPath("", !tk.empty() ? tk : e.url, "mp4");
        e.width = att.at("w").asInt(att.at("wh").asInt(0));
        e.height = att.at("h").asInt(att.at("hh").asInt(0));
        e.size = att.at("s").asInt64(att.at("sh").asInt64(0));
        e.duration = att.at("d").asInt(att.at("dh").asInt(0));
        e.fileName = att.at("name").asString();
        out.push_back(std::move(e));
        return out;
    }

    if (baseType == 5) {
        MediaEntry e;
        std::string k = att.at("k").asString();
        e.url = att.at("url").asString();
        if (e.url.empty() && !k.empty()) {
            e.url = "https://dn-a.talk.kakao.com/talka/" + k;
        }
        if (e.url.empty()) return out;
        e.ext = extFromMimeOrPath("", !k.empty() ? k : e.url, "m4a");
        e.size = att.at("s").asInt64(att.at("size").asInt64(0));
        e.duration = att.at("d").asInt(0);
        out.push_back(std::move(e));
        return out;
    }

    if (baseType == 18) {
        MediaEntry e;
        std::string k = att.at("k").asString();
        e.url = att.at("url").asString();
        if (e.url.empty() && !k.empty()) {
            e.url = "https://dn-m.talk.kakao.com/talkm/" + k;
        }
        if (e.url.empty()) return out;
        e.fileName = att.at("name").asString();
        if (e.fileName.empty()) e.fileName = msg.text;
        e.ext = extFromMimeOrPath(
            att.at("mime").asString(),
            !e.fileName.empty() ? e.fileName : (!k.empty() ? k : e.url),
            "bin");
        e.size = att.at("size").asInt64(att.at("s").asInt64(0));
        out.push_back(std::move(e));
        return out;
    }

    return out;
}

inline std::optional<KakaoLinkCard> extractKakaoLinkCard(const ChatMessage& msg)
{
    const int baseType = msg.msgType & 16383;
    if ((baseType != 71 && baseType != 72) || (msg.msgType & 16384) != 0 || msg.attachment.empty()) {
        return std::nullopt;
    }
    Json att;
    if (!Json::parse(msg.attachment, att) || !att.isObject()) return std::nullopt;

    KakaoLinkCard card;
    const Json& p = att.at("P");
    const Json& c = att.at("C");
    card.serviceName = p.at("SNM").asString();
    card.iconUrl = p.at("SIC").asString();

    const Json& ti = c.at("TI");
    const Json& td = ti.at("TD");
    card.title = td.at("T").asString();
    if (card.title.empty()) card.title = ti.at("T").asString();
    card.description = td.at("D").asString();
    if (card.description.empty()) card.description = ti.at("D").asString();

    const auto& thl = c.at("THL").asArray();
    if (!thl.empty()) {
        const Json& first = thl[0];
        card.thumbUrl = first.at("TH").at("THU").asString();
        if (card.title.empty()) card.title = first.at("TD").at("T").asString();
        if (card.description.empty()) card.description = first.at("TD").at("D").asString();
    }
    if (card.thumbUrl.empty()) {
        card.thumbUrl = c.at("THC").at("TH").at("THU").asString();
    }
    if (card.title.empty()) card.title = p.at("ME").asString();
    if (card.title.empty()) card.title = msg.text;

    for (const auto& item : c.at("BUL").asArray()) {
        std::string btitle = item.at("BU").at("T").asString();
        const Json& l = item.at("L");
        std::string burl = l.at("LPC").asString();
        if (burl.empty()) burl = l.at("LMO").asString();
        if (burl.empty()) burl = l.at("LCA").asString();
        if (!btitle.empty()) {
            card.buttons.push_back({std::move(btitle), std::move(burl)});
        }
    }
    if (card.buttons.empty()) {
        std::string fallbackUrl = p.at("DID").asString();
        if (fallbackUrl.empty()) fallbackUrl = p.at("SL").at("LPC").asString();
        if (!fallbackUrl.empty()) {
            card.buttons.push_back({"자세히 보기", std::move(fallbackUrl)});
        }
    }

    if (card.title.empty() && card.description.empty() && card.serviceName.empty()) {
        return std::nullopt;
    }
    return card;
}

inline std::string extractFirstHttpUrl(const std::string& text)
{
    size_t pos = text.find("https://");
    size_t httpPos = text.find("http://");
    if (pos == std::string::npos || (httpPos != std::string::npos && httpPos < pos)) {
        pos = httpPos;
    }
    if (pos == std::string::npos) return {};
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
    return text.substr(pos, end - pos);
}

inline std::string formatFileSizeHuman(int64_t bytes)
{
    if (bytes <= 0) return {};
    char buf[64];
    if (bytes < 1024) {
        std::snprintf(buf, sizeof(buf), "%lld B", static_cast<long long>(bytes));
    } else if (bytes < 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    } else if (bytes < 1024LL * 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

inline std::string formatDurationMMSS(int seconds)
{
    if (seconds <= 0) return {};
    int m = seconds / 60;
    int s = seconds % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    return buf;
}

inline bool isRedundantMediaPlaceholderText(int baseType, const std::string& text)
{
    if (text.empty()) return true;
    if (baseType == 2) {
        return text == "사진" || text == "[사진]";
    }
    if (baseType == 27) {
        if (text == "[사진 여러 장]" || text == "사진") return true;
        if (text.rfind("사진 ", 0) == 0 && text.size() > 5 && text.compare(text.size() - 3, 3, "장") == 0) {
            return true;
        }
    }
    if (baseType == 6 || baseType == 12 || baseType == 20 || baseType == 22 || baseType == 25) {
        return text == "이모티콘" || text == "[이모티콘]" || text == "(이모티콘)" || text == "카카오 이모티콘";
    }
    return false;
}

} // namespace cutefish_kakao
