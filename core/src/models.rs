use serde::{Deserialize, Serialize};
use serde_json::Value;

pub const CHAT_TYPE_DELETED_MASK: i32 = 1 << 14;

pub fn is_deleted_type(msg_type: i32) -> bool {
    (msg_type & CHAT_TYPE_DELETED_MASK) != 0
}

pub fn base_msg_type(msg_type: i32) -> i32 {
    msg_type & !CHAT_TYPE_DELETED_MASK
}

pub fn is_valid_room_title(title: &str) -> bool {
    let t = title.trim();
    if t.is_empty() {
        return false;
    }
    if t.starts_with('{') || t.starts_with('[') || t.starts_with("채팅방 ") {
        return false;
    }
    true
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct FriendInfo {
    pub user_id: i64,
    pub nickname: String,
    pub status_message: String,
    pub profile_image_url: String,
    pub favorite: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct MemberInfo {
    pub user_id: i64,
    pub nickname: String,
    pub profile_image_url: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct WatermarkInfo {
    pub user_id: i64,
    pub watermark: i64,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct RoomSummary {
    pub chat_id: i64,
    pub title: String,
    pub kind: String,
    pub member_count: i32,
    pub unread_count: i64,
    pub last_message: String,
    pub last_log_id: i64,
    pub last_seen_log_id: i64,
    pub last_send_at: i64,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ChatMessage {
    pub chat_id: i64,
    pub log_id: i64,
    pub author_id: i64,
    pub author_name: String,
    pub msg_type: i32,
    pub text: String,
    pub attachment: String,
    pub local_media_path: String,
    pub send_at: i64,
    pub unread_count: i32,
    pub is_mine: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum FeedAction {
    DeleteTarget { target_log_id: i64 },
    SystemNotice(String),
}

fn json_member_names(arr: &[Value]) -> String {
    let names: Vec<&str> = arr
        .iter()
        .filter_map(|v| {
            v.get("nickName")
                .or_else(|| v.get("nickname"))
                .and_then(Value::as_str)
                .filter(|s| !s.is_empty())
        })
        .collect();
    names.join(", ")
}

fn parse_i64_field(v: &Value) -> Option<i64> {
    v.as_i64()
        .or_else(|| v.as_u64().and_then(|n| i64::try_from(n).ok()))
        .or_else(|| v.as_str().and_then(|s| s.parse::<i64>().ok()))
}

pub fn parse_feed_message(raw: &str) -> FeedAction {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return FeedAction::SystemNotice("시스템 알림".to_string());
    }
    if !trimmed.starts_with('{') {
        return FeedAction::SystemNotice(trimmed.to_string());
    }

    let Ok(val) = serde_json::from_str::<Value>(trimmed) else {
        return FeedAction::SystemNotice("시스템 알림".to_string());
    };

    let feed_type = val.get("feedType").and_then(parse_i64_field).unwrap_or(-1);
    let target_log_id = val.get("logId").and_then(parse_i64_field).unwrap_or(0);

    match feed_type {
        14 => {
            return FeedAction::DeleteTarget { target_log_id };
        }
        16 => {
            if target_log_id > 0 {
                return FeedAction::DeleteTarget { target_log_id };
            }
            return FeedAction::SystemNotice("메시지가 가려졌습니다.".to_string());
        }
        1 => {
            let inviter = val
                .get("inviter")
                .and_then(|i| i.get("nickName").or_else(|| i.get("nickname")))
                .and_then(Value::as_str)
                .unwrap_or("");
            let members = val
                .get("members")
                .and_then(Value::as_array)
                .map(|a| json_member_names(a))
                .unwrap_or_default();
            let text = match (!inviter.is_empty(), !members.is_empty()) {
                (true, true) => format!("{inviter}님이 {members}님을 초대했습니다."),
                (false, true) => format!("{members}님이 참여했습니다."),
                _ => "새 멤버를 초대했습니다.".to_string(),
            };
            return FeedAction::SystemNotice(text);
        }
        2 => {
            let member = val
                .get("member")
                .and_then(|m| m.get("nickName").or_else(|| m.get("nickname")))
                .and_then(Value::as_str)
                .unwrap_or("");
            let text = if member.is_empty() {
                "멤버가 나갔습니다.".to_string()
            } else {
                format!("{member}님이 나갔습니다.")
            };
            return FeedAction::SystemNotice(text);
        }
        4 => {
            let members = val
                .get("members")
                .and_then(Value::as_array)
                .map(|a| json_member_names(a))
                .unwrap_or_default();
            let text = if members.is_empty() {
                "새 멤버가 들어왔습니다.".to_string()
            } else {
                format!("{members}님이 들어왔습니다.")
            };
            return FeedAction::SystemNotice(text);
        }
        6 => {
            let member = val
                .get("member")
                .or_else(|| val.get("kicked"))
                .and_then(|m| m.get("nickName").or_else(|| m.get("nickname")))
                .and_then(Value::as_str)
                .unwrap_or("");
            let text = if member.is_empty() {
                "멤버를 내보냈습니다.".to_string()
            } else {
                format!("{member}님을 내보냈습니다.")
            };
            return FeedAction::SystemNotice(text);
        }
        11 | 12 | 15 => {
            return FeedAction::SystemNotice("방장/관리자 권한이 변경되었습니다.".to_string());
        }
        _ => {}
    }

    if let Some(txt) = val
        .get("text")
        .or_else(|| val.get("message"))
        .and_then(Value::as_str)
        .map(str::trim)
        .filter(|s| !s.is_empty() && !s.starts_with('{'))
    {
        return FeedAction::SystemNotice(txt.to_string());
    }

    FeedAction::SystemNotice("시스템 알림".to_string())
}

fn non_json_text(s: &str) -> Option<&str> {
    let t = s.trim();
    if !t.is_empty() && !t.starts_with('{') && !t.starts_with('[') {
        Some(t)
    } else {
        None
    }
}

fn extract_kakaolink_summary(attachment: &str) -> Option<String> {
    if attachment.trim().is_empty() {
        return None;
    }
    let v: Value = serde_json::from_str(attachment).ok()?;
    let candidates = [
        v.get("C")
            .and_then(|c| c.get("THL"))
            .and_then(|a| a.as_array())
            .and_then(|a| a.first())
            .and_then(|x| x.get("TD"))
            .and_then(|td| td.get("T")),
        v.get("C")
            .and_then(|c| c.get("TI"))
            .and_then(|ti| ti.get("TD"))
            .and_then(|td| td.get("T")),
        v.get("C")
            .and_then(|c| c.get("TI"))
            .and_then(|ti| ti.get("TD"))
            .and_then(|td| td.get("D")),
        v.get("C").and_then(|c| c.get("TI")).and_then(|ti| ti.get("T")),
        v.get("C").and_then(|c| c.get("TI")).and_then(|ti| ti.get("D")),
        v.get("P").and_then(|p| p.get("ME")),
    ];
    for c in candidates {
        if let Some(s) = c.and_then(Value::as_str).map(str::trim).filter(|s| !s.is_empty()) {
            return Some(s.to_string());
        }
    }
    None
}

fn extract_attachment_str(attachment: &str, keys: &[&str]) -> Option<String> {
    if attachment.trim().is_empty() {
        return None;
    }
    let v: Value = serde_json::from_str(attachment).ok()?;
    for &k in keys {
        if let Some(s) = v.get(k).and_then(Value::as_str).map(str::trim).filter(|s| !s.is_empty()) {
            return Some(s.to_string());
        }
    }
    None
}

pub fn format_display_text(msg_type: i32, text: &str, attachment: &str) -> String {
    if is_deleted_type(msg_type) {
        return "삭제된 메시지입니다.".to_string();
    }
    match base_msg_type(msg_type) {
        0 => match parse_feed_message(text) {
            FeedAction::DeleteTarget { .. } => "삭제된 메시지입니다.".to_string(),
            FeedAction::SystemNotice(notice) => notice,
        },
        1 => text.to_string(),
        6 | 12 | 20 | 22 | 25 => non_json_text(text)
            .map(String::from)
            .or_else(|| extract_attachment_str(attachment, &["alt", "name", "msg"]))
            .unwrap_or_else(|| "[이모티콘]".to_string()),
        18 => non_json_text(text)
            .map(String::from)
            .or_else(|| extract_attachment_str(attachment, &["name"]))
            .unwrap_or_else(|| "[파일]".to_string()),
        26 => non_json_text(text)
            .map(String::from)
            .unwrap_or_else(|| "[답장]".to_string()),
        71 | 72 => non_json_text(text)
            .map(String::from)
            .or_else(|| extract_kakaolink_summary(attachment))
            .unwrap_or_else(|| "[알림톡/공유]".to_string()),
        _ => non_json_text(text)
            .map(String::from)
            .unwrap_or_else(|| format_message_preview(msg_type, text, attachment)),
    }
}

pub fn format_message_preview(msg_type: i32, text: &str, attachment: &str) -> String {
    if is_deleted_type(msg_type) {
        return "삭제된 메시지입니다.".to_string();
    }
    match base_msg_type(msg_type) {
        0 => match parse_feed_message(text) {
            FeedAction::DeleteTarget { .. } => "삭제된 메시지입니다.".to_string(),
            FeedAction::SystemNotice(notice) => notice,
        },
        1 => text.to_string(),
        2 => "[사진]".to_string(),
        27 => "[사진 여러 장]".to_string(),
        3 => "[동영상]".to_string(),
        4 => "[연락처]".to_string(),
        5 => "[음성메시지]".to_string(),
        6 | 12 | 20 | 22 | 25 => non_json_text(text)
            .map(String::from)
            .unwrap_or_else(|| "[이모티콘]".to_string()),
        13 | 96 => "[일정]".to_string(),
        14 | 97 => "[투표]".to_string(),
        16 => "[지도]".to_string(),
        17 => "[프로필]".to_string(),
        18 => {
            if let Some(name) = extract_attachment_str(attachment, &["name"]) {
                format!("[파일] {name}")
            } else {
                "[파일]".to_string()
            }
        }
        24 | 98 => "[게시판]".to_string(),
        26 => non_json_text(text)
            .map(String::from)
            .unwrap_or_else(|| "[답장]".to_string()),
        71 | 72 => non_json_text(text)
            .map(String::from)
            .or_else(|| extract_kakaolink_summary(attachment))
            .unwrap_or_else(|| "[알림톡/공유]".to_string()),
        _ => non_json_text(text)
            .map(String::from)
            .unwrap_or_else(|| "[메시지]".to_string()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_delete_and_system_feeds() {
        let del = r#"{"byHost":false,"feedType":14,"hidden":true,"logId":123456789012345}"#;
        assert_eq!(
            parse_feed_message(del),
            FeedAction::DeleteTarget {
                target_log_id: 123456789012345
            }
        );
        assert_eq!(format_message_preview(0, del, ""), "삭제된 메시지입니다.");

        let leave = r#"{"feedType":2,"member":{"userId":99,"nickName":"홍길동"}}"#;
        assert_eq!(
            parse_feed_message(leave),
            FeedAction::SystemNotice("홍길동님이 나갔습니다.".to_string())
        );

        let unknown = r#"{"feedType":99,"foo":"bar"}"#;
        assert_eq!(
            parse_feed_message(unknown),
            FeedAction::SystemNotice("시스템 알림".to_string())
        );
    }

    #[test]
    fn formats_chat_types_and_deleted_bit_accurately() {
        assert_eq!(
            format_message_preview(1 | CHAT_TYPE_DELETED_MASK, "비밀글", ""),
            "삭제된 메시지입니다."
        );
        assert_eq!(
            format_message_preview(26, "맞아 동의해", r#"{"src_logId":10,"src_message":"원본"}"#),
            "맞아 동의해"
        );
        assert_eq!(
            format_message_preview(18, "", r#"{"name":"report.pdf","s":2048}"#),
            "[파일] report.pdf"
        );
        assert_eq!(format_message_preview(12, "", r#"{"alt":"(하트)"}"#), "[이모티콘]");
        assert_eq!(
            format_display_text(12, "", r#"{"alt":"(하트)"}"#),
            "(하트)"
        );
        assert_eq!(
            format_message_preview(72, "택배가 오늘 도착 예정입니다.", r#"{"C":{},"P":{}}"#),
            "택배가 오늘 도착 예정입니다."
        );
        assert_eq!(
            format_message_preview(71, "", r#"{"P":{"ME":"카드 메시지"}}"#),
            "카드 메시지"
        );
    }

    #[test]
    fn room_title_validation_rejects_raw_json_and_fallback() {
        assert!(!is_valid_room_title(""));
        assert!(!is_valid_room_title("   "));
        assert!(!is_valid_room_title(r#"{"imageUrl":"https://..."}"#));
        assert!(!is_valid_room_title("[1,2]"));
        assert!(!is_valid_room_title("채팅방 123456"));
        assert!(is_valid_room_title("개발팀 오픈채팅"));
    }
}
