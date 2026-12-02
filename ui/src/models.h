#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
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

} // namespace cutefish_kakao
