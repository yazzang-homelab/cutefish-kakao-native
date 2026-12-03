use std::collections::HashMap;
use std::path::Path;
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use serde_json::{json, Value};

use crate::engine::{CoreCommand, EventQueue};
use crate::media::base64_decode;
use crate::models::{
    base_msg_type, format_message_preview, is_deleted_type, ChatMessage, FriendInfo, MemberInfo,
    RoomSummary, WatermarkInfo, CHAT_TYPE_DELETED_MASK,
};

pub struct DemoBackend {
    my_id: i64,
    next_log_id: AtomicI64,
    friends: Vec<FriendInfo>,
    rooms: HashMap<i64, RoomSummary>,
    members: HashMap<i64, Vec<MemberInfo>>,
    watermarks: HashMap<i64, Vec<WatermarkInfo>>,
    messages: HashMap<i64, Vec<ChatMessage>>,
}

impl DemoBackend {
    pub fn new() -> Self {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs() as i64;
        let my_id = 1000_i64;

        let friends = vec![
            FriendInfo {
                user_id: 2001,
                nickname: "김민수".into(),
                status_message: "웨이랜드 네이티브 쾌적하네 🚀".into(),
                profile_image_url: String::new(),
                favorite: true,
            },
            FriendInfo {
                user_id: 2002,
                nickname: "이서연".into(),
                status_message: "오늘 저녁 7시 강남역".into(),
                profile_image_url: String::new(),
                favorite: true,
            },
            FriendInfo {
                user_id: 2003,
                nickname: "박지훈".into(),
                status_message: "Rust + Cutefish 조합 좋다".into(),
                profile_image_url: String::new(),
                favorite: false,
            },
            FriendInfo {
                user_id: 2004,
                nickname: "최유진".into(),
                status_message: "디자인 리뷰 대기 중".into(),
                profile_image_url: String::new(),
                favorite: false,
            },
        ];

        let mut rooms = HashMap::new();
        let mut members = HashMap::new();
        let mut watermarks = HashMap::new();
        let mut messages = HashMap::new();

        // Room 1: 1:1 with 김민수
        let r1 = 90001_i64;
        rooms.insert(
            r1,
            RoomSummary {
                chat_id: r1,
                title: "김민수".into(),
                kind: "DirectChat".into(),
                member_count: 2,
                unread_count: 2,
                last_message: "한글 입력이랑 멀티 윈도우 완전 잘 되네!".into(),
                last_log_id: 1004,
                last_seen_log_id: 1002,
                last_send_at: now - 120,
            },
        );
        members.insert(
            r1,
            vec![
                MemberInfo { user_id: my_id, nickname: "나".into(), profile_image_url: String::new() },
                MemberInfo { user_id: 2001, nickname: "김민수".into(), profile_image_url: String::new() },
            ],
        );
        watermarks.insert(
            r1,
            vec![
                WatermarkInfo { user_id: my_id, watermark: 1002 },
                WatermarkInfo { user_id: 2001, watermark: 1004 },
            ],
        );
        messages.insert(
            r1,
            vec![
                ChatMessage {
                    chat_id: r1, log_id: 1001, author_id: 2001, author_name: "김민수".into(),
                    msg_type: 1, text: "리눅스 네이티브 카카오톡 테스트 중이야?".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 3600, unread_count: 0, is_mine: false,
                },
                ChatMessage {
                    chat_id: r1, log_id: 1002, author_id: my_id, author_name: "나".into(),
                    msg_type: 1, text: "응! 이제 친구목록 탭 눌러도 채팅창이 안 닫히고 개별 팝업창으로 떠 👍".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 3500, unread_count: 0, is_mine: true,
                },
                ChatMessage {
                    chat_id: r1, log_id: 1003, author_id: 2001, author_name: "김민수".into(),
                    msg_type: 1, text: "다른 모니터로 창 끌어다 놓아도 선명하게 나와?".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 180, unread_count: 1, is_mine: false,
                },
                ChatMessage {
                    chat_id: r1, log_id: 1004, author_id: 2001, author_name: "김민수".into(),
                    msg_type: 1, text: "한글 입력이랑 멀티 윈도우 완전 잘 되네!".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 120, unread_count: 1, is_mine: false,
                },
            ],
        );

        // Room 2: Group Chat
        let r2 = 90002_i64;
        rooms.insert(
            r2,
            RoomSummary {
                chat_id: r2,
                title: "리눅스 데스크톱 개발방".into(),
                kind: "MultiChat".into(),
                member_count: 4,
                unread_count: 1,
                last_message: "드래그 앤 드롭으로 파일이나 이미지도 바로 보내봐!".into(),
                last_log_id: 2003,
                last_seen_log_id: 2002,
                last_send_at: now - 45,
            },
        );
        members.insert(
            r2,
            vec![
                MemberInfo { user_id: my_id, nickname: "나".into(), profile_image_url: String::new() },
                MemberInfo { user_id: 2001, nickname: "김민수".into(), profile_image_url: String::new() },
                MemberInfo { user_id: 2002, nickname: "이서연".into(), profile_image_url: String::new() },
                MemberInfo { user_id: 2003, nickname: "박지훈".into(), profile_image_url: String::new() },
            ],
        );
        watermarks.insert(
            r2,
            vec![
                WatermarkInfo { user_id: my_id, watermark: 2002 },
                WatermarkInfo { user_id: 2001, watermark: 2004 },
                WatermarkInfo { user_id: 2002, watermark: 2004 },
                WatermarkInfo { user_id: 2003, watermark: 2002 },
            ],
        );
        messages.insert(
            r2,
            vec![
                ChatMessage {
                    chat_id: r2, log_id: 2000, author_id: 0, author_name: String::new(),
                    msg_type: 0, text: "김민수님이 이서연, 박지훈님을 초대했습니다.".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 1000, unread_count: 0, is_mine: false,
                },
                ChatMessage {
                    chat_id: r2, log_id: 2001, author_id: 2002, author_name: "이서연".into(),
                    msg_type: 1, text: "다중 모니터 1.25x 스케일링 완벽하다 ✨".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 900, unread_count: 0, is_mine: false,
                },
                ChatMessage {
                    chat_id: r2, log_id: 2002, author_id: 2003, author_name: "박지훈".into(),
                    msg_type: 26, text: "fcitx5 한글 조합도 네이티브 zwp_text_input_v3라 잔존 버그 없지?".into(),
                    attachment: r#"{"src_logId":2001,"src_type":1,"src_message":"다중 모니터 1.25x 스케일링 완벽하다 ✨"}"#.into(),
                    local_media_path: String::new(),
                    send_at: now - 300, unread_count: 1, is_mine: false,
                },
                ChatMessage {
                    chat_id: r2, log_id: 2003, author_id: 2003, author_name: "박지훈".into(),
                    msg_type: 1 | CHAT_TYPE_DELETED_MASK, text: "삭제된 메시지입니다.".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 180, unread_count: 0, is_mine: false,
                },
                ChatMessage {
                    chat_id: r2, log_id: 2004, author_id: 2002, author_name: "이서연".into(),
                    msg_type: 1, text: "드래그 앤 드롭으로 파일이나 이미지도 바로 보내봐!".into(),
                    attachment: String::new(), local_media_path: String::new(),
                    send_at: now - 45, unread_count: 1, is_mine: false,
                },
            ],
        );

        // Room 3: MemoChat
        let r3 = 90003_i64;
        rooms.insert(
            r3,
            RoomSummary {
                chat_id: r3,
                title: "나와의 채팅".into(),
                kind: "MemoChat".into(),
                member_count: 1,
                unread_count: 0,
                last_message: "메모 및 파일 전송 테스트용 방".into(),
                last_log_id: 3001,
                last_seen_log_id: 3001,
                last_send_at: now - 7200,
            },
        );
        members.insert(
            r3,
            vec![MemberInfo { user_id: my_id, nickname: "나".into(), profile_image_url: String::new() }],
        );
        watermarks.insert(
            r3,
            vec![WatermarkInfo { user_id: my_id, watermark: 3001 }],
        );
        messages.insert(
            r3,
            vec![ChatMessage {
                chat_id: r3, log_id: 3001, author_id: my_id, author_name: "나".into(),
                msg_type: 1, text: "메모 및 파일 전송 테스트용 방".into(),
                attachment: String::new(), local_media_path: String::new(),
                send_at: now - 7200, unread_count: 0, is_mine: true,
            }],
        );

        Self {
            my_id,
            next_log_id: AtomicI64::new(5000),
            friends,
            rooms,
            members,
            watermarks,
            messages,
        }
    }

    fn sorted_rooms(&self) -> Vec<RoomSummary> {
        let mut out: Vec<RoomSummary> = self.rooms.values().cloned().collect();
        out.sort_by(|a, b| {
            b.last_send_at
                .cmp(&a.last_send_at)
                .then_with(|| a.chat_id.cmp(&b.chat_id))
        });
        out
    }

    fn total_unread(&self) -> i64 {
        self.rooms.values().map(|r| r.unread_count).sum()
    }

    pub fn emit_initial(&self, queue: &EventQueue) {
        queue.push(json!({
            "event": "auth_state",
            "state": "logged_in",
            "user_id": self.my_id,
            "nickname": "데모 사용자",
            "email": "demo@cutefish.local",
            "error": "",
        }));
        queue.push(json!({
            "event": "connection_state",
            "state": "connected",
            "detail": "Demo 모드 연결됨",
        }));
        queue.push(json!({
            "event": "friends_updated",
            "friends": self.friends,
        }));
        queue.push(json!({
            "event": "rooms_updated",
            "rooms": self.sorted_rooms(),
            "total_unread": self.total_unread(),
        }));
    }

    pub fn handle_command(
        &mut self,
        cmd: CoreCommand,
        queue: &Arc<EventQueue>,
        rt: &tokio::runtime::Handle,
    ) -> Option<(i64, String)> {
        match cmd {
            CoreCommand::Init => {
                self.emit_initial(queue);
            }
            CoreCommand::RefreshFriends => {
                queue.push(json!({ "event": "friends_updated", "friends": self.friends }));
            }
            CoreCommand::RefreshRooms => {
                queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": self.sorted_rooms(),
                    "total_unread": self.total_unread(),
                }));
            }
            CoreCommand::OpenRoom { chat_id } => {
                if let Some(room) = self.rooms.get(&chat_id).cloned() {
                    let members = self.members.get(&chat_id).cloned().unwrap_or_default();
                    let wms = self.watermarks.get(&chat_id).cloned().unwrap_or_default();
                    let msgs = self.messages.get(&chat_id).cloned().unwrap_or_default();
                    queue.push(json!({
                        "event": "room_opened",
                        "room": room,
                        "members": members,
                        "watermarks": wms,
                        "messages": msgs,
                        "has_more": false,
                    }));
                }
            }
            CoreCommand::OpenDm { user_id } => {
                let target_chat_id = if user_id == 2001 {
                    90001
                } else {
                    91000 + (user_id % 1000)
                };
                if !self.rooms.contains_key(&target_chat_id) {
                    let nick = self
                        .friends
                        .iter()
                        .find(|f| f.user_id == user_id)
                        .map(|f| f.nickname.clone())
                        .unwrap_or_else(|| format!("친구 {user_id}"));
                    let now = now_unix();
                    self.rooms.insert(
                        target_chat_id,
                        RoomSummary {
                            chat_id: target_chat_id,
                            title: nick.clone(),
                            kind: "DirectChat".into(),
                            member_count: 2,
                            unread_count: 0,
                            last_message: String::new(),
                            last_log_id: 0,
                            last_seen_log_id: 0,
                            last_send_at: now,
                        },
                    );
                    self.members.insert(
                        target_chat_id,
                        vec![
                            MemberInfo { user_id: self.my_id, nickname: "나".into(), profile_image_url: String::new() },
                            MemberInfo { user_id, nickname: nick, profile_image_url: String::new() },
                        ],
                    );
                    self.watermarks.insert(
                        target_chat_id,
                        vec![
                            WatermarkInfo { user_id: self.my_id, watermark: 0 },
                            WatermarkInfo { user_id, watermark: 0 },
                        ],
                    );
                    self.messages.entry(target_chat_id).or_default();
                }
                queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": self.sorted_rooms(),
                    "total_unread": self.total_unread(),
                }));
                let room = self.rooms.get(&target_chat_id).cloned().unwrap();
                let members = self.members.get(&target_chat_id).cloned().unwrap_or_default();
                let wms = self.watermarks.get(&target_chat_id).cloned().unwrap_or_default();
                let msgs = self.messages.get(&target_chat_id).cloned().unwrap_or_default();
                queue.push(json!({
                    "event": "room_opened",
                    "room": room,
                    "members": members,
                    "watermarks": wms,
                    "messages": msgs,
                    "has_more": false,
                }));
            }
            CoreCommand::CreateChat { member_ids, title } => {
                if member_ids.is_empty() {
                    return None;
                }
                let target_chat_id = if member_ids.len() == 1 && member_ids[0] == 2001 {
                    90001
                } else {
                    92000 + (self.next_log_id.fetch_add(1, Ordering::Relaxed) % 1000)
                };
                if !self.rooms.contains_key(&target_chat_id) {
                    let mut ms = vec![MemberInfo {
                        user_id: self.my_id,
                        nickname: "나".into(),
                        profile_image_url: String::new(),
                    }];
                    let mut wms = vec![WatermarkInfo {
                        user_id: self.my_id,
                        watermark: 0,
                    }];
                    let mut nicks = Vec::new();
                    for uid in &member_ids {
                        if *uid == self.my_id {
                            continue;
                        }
                        let nick = self
                            .friends
                            .iter()
                            .find(|f| f.user_id == *uid)
                            .map(|f| f.nickname.clone())
                            .unwrap_or_else(|| format!("사용자 {uid}"));
                        nicks.push(nick.clone());
                        ms.push(MemberInfo {
                            user_id: *uid,
                            nickname: nick,
                            profile_image_url: String::new(),
                        });
                        wms.push(WatermarkInfo {
                            user_id: *uid,
                            watermark: 0,
                        });
                    }
                    let room_title = if !title.trim().is_empty() {
                        title.trim().to_string()
                    } else {
                        nicks.join(", ")
                    };
                    let kind = if ms.len() > 2 { "MultiChat" } else { "DirectChat" };
                    let count = ms.len() as i32;
                    self.rooms.insert(
                        target_chat_id,
                        RoomSummary {
                            chat_id: target_chat_id,
                            title: room_title,
                            kind: kind.into(),
                            member_count: count,
                            unread_count: 0,
                            last_message: String::new(),
                            last_log_id: 0,
                            last_seen_log_id: 0,
                            last_send_at: now_unix(),
                        },
                    );
                    self.members.insert(target_chat_id, ms);
                    self.watermarks.insert(target_chat_id, wms);
                    self.messages.entry(target_chat_id).or_default();
                }
                queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": self.sorted_rooms(),
                    "total_unread": self.total_unread(),
                }));
                let room = self.rooms.get(&target_chat_id).cloned().unwrap();
                let members = self.members.get(&target_chat_id).cloned().unwrap_or_default();
                let wms = self.watermarks.get(&target_chat_id).cloned().unwrap_or_default();
                let msgs = self.messages.get(&target_chat_id).cloned().unwrap_or_default();
                queue.push(json!({
                    "event": "room_opened",
                    "room": room,
                    "members": members,
                    "watermarks": wms,
                    "messages": msgs,
                    "has_more": false,
                }));
            }
            CoreCommand::InviteMembers {
                chat_id,
                member_ids,
            } => {
                if let Some(ms) = self.members.get_mut(&chat_id) {
                    let wms = self.watermarks.entry(chat_id).or_default();
                    for uid in member_ids {
                        if uid > 0 && !ms.iter().any(|m| m.user_id == uid) {
                            let nick = self
                                .friends
                                .iter()
                                .find(|f| f.user_id == uid)
                                .map(|f| f.nickname.clone())
                                .unwrap_or_else(|| format!("사용자 {uid}"));
                            ms.push(MemberInfo {
                                user_id: uid,
                                nickname: nick,
                                profile_image_url: String::new(),
                            });
                            wms.push(WatermarkInfo {
                                user_id: uid,
                                watermark: 0,
                            });
                        }
                    }
                    let count = ms.len() as i32;
                    let members_clone = ms.clone();
                    if let Some(room) = self.rooms.get_mut(&chat_id) {
                        room.member_count = count;
                        queue.push(json!({
                            "event": "room_updated",
                            "chat_id": chat_id,
                            "room": room.clone(),
                            "members": members_clone,
                        }));
                    }
                    queue.push(json!({
                        "event": "rooms_updated",
                        "rooms": self.sorted_rooms(),
                        "total_unread": self.total_unread(),
                    }));
                    queue.push(json!({
                        "event": "toast",
                        "chat_id": chat_id,
                        "level": "info",
                        "message": "멤버를 초대했습니다.",
                    }));
                }
            }
            CoreCommand::SetRoomTitle { chat_id, title } => {
                let trimmed = title.trim();
                if !trimmed.is_empty() {
                    if let Some(room) = self.rooms.get_mut(&chat_id) {
                        room.title = trimmed.to_string();
                        let members = self.members.get(&chat_id).cloned().unwrap_or_default();
                        queue.push(json!({
                            "event": "room_updated",
                            "chat_id": chat_id,
                            "room": room.clone(),
                            "members": members,
                        }));
                        queue.push(json!({
                            "event": "rooms_updated",
                            "rooms": self.sorted_rooms(),
                            "total_unread": self.total_unread(),
                        }));
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "info",
                            "message": "채팅방 이름이 변경되었습니다.",
                        }));
                    }
                }
            }
            CoreCommand::LeaveRoom { chat_id } => {
                self.rooms.remove(&chat_id);
                self.members.remove(&chat_id);
                self.watermarks.remove(&chat_id);
                self.messages.remove(&chat_id);
                queue.push(json!({
                    "event": "room_left",
                    "chat_id": chat_id,
                }));
                queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": self.sorted_rooms(),
                    "total_unread": self.total_unread(),
                }));
                queue.push(json!({
                    "event": "toast",
                    "level": "info",
                    "message": "채팅방에서 나갔습니다.",
                }));
            }
            CoreCommand::MarkRead { chat_id, log_id } => {
                if let Some(room) = self.rooms.get_mut(&chat_id) {
                    room.unread_count = 0;
                    room.last_seen_log_id = room.last_seen_log_id.max(log_id);
                }
                let wms = self.watermarks.entry(chat_id).or_default();
                if let Some(w) = wms.iter_mut().find(|w| w.user_id == self.my_id) {
                    w.watermark = w.watermark.max(log_id);
                } else {
                    wms.push(WatermarkInfo {
                        user_id: self.my_id,
                        watermark: log_id,
                    });
                }
                let wms_clone = wms.clone();
                if let Some(msgs) = self.messages.get_mut(&chat_id) {
                    for m in msgs.iter_mut() {
                        if m.log_id <= log_id && !m.is_mine && m.unread_count > 0 {
                            m.unread_count -= 1;
                        }
                    }
                    queue.push(json!({
                        "event": "read_receipt",
                        "chat_id": chat_id,
                        "user_id": self.my_id,
                        "watermark": log_id,
                        "messages": msgs,
                        "watermarks": wms_clone,
                    }));
                }
                queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": self.sorted_rooms(),
                    "total_unread": self.total_unread(),
                }));
            }
            CoreCommand::SendText { chat_id, text } => {
                let trimmed = text.trim();
                if trimmed.is_empty() {
                    return None;
                }
                let log_id = self.next_log_id.fetch_add(1, Ordering::Relaxed);
                let now = now_unix();
                let member_count = self
                    .rooms
                    .get(&chat_id)
                    .map(|r| r.member_count)
                    .unwrap_or(2);
                let unread = if chat_id == 90003 || member_count <= 1 {
                    0
                } else {
                    (member_count - 1).max(0)
                };
                if let Some(wms) = self.watermarks.get_mut(&chat_id) {
                    if let Some(w) = wms.iter_mut().find(|w| w.user_id == self.my_id) {
                        w.watermark = w.watermark.max(log_id);
                    }
                }
                let msg = ChatMessage {
                    chat_id,
                    log_id,
                    author_id: self.my_id,
                    author_name: "나".into(),
                    msg_type: 1,
                    text: trimmed.to_string(),
                    attachment: String::new(),
                    local_media_path: String::new(),
                    send_at: now,
                    unread_count: unread,
                    is_mine: true,
                };
                self.messages.entry(chat_id).or_default().push(msg.clone());
                if let Some(room) = self.rooms.get_mut(&chat_id) {
                    room.last_message = trimmed.to_string();
                    room.last_log_id = log_id;
                    room.last_seen_log_id = log_id;
                    room.last_send_at = now;
                    queue.push(json!({
                        "event": "new_message",
                        "chat_id": chat_id,
                        "message": msg,
                        "room_preview": room.clone(),
                        "total_unread": self.total_unread(),
                    }));
                }
                if chat_id != 90003 {
                    return Some((chat_id, trimmed.to_string()));
                }
            }
            CoreCommand::SendReply {
                chat_id,
                text,
                src_log_id,
                src_user_id,
                src_type,
                src_message,
            } => {
                let trimmed = text.trim();
                if trimmed.is_empty() {
                    return None;
                }
                let log_id = self.next_log_id.fetch_add(1, Ordering::Relaxed);
                let now = now_unix();
                let member_count = self
                    .rooms
                    .get(&chat_id)
                    .map(|r| r.member_count)
                    .unwrap_or(2);
                let unread = if chat_id == 90003 || member_count <= 1 {
                    0
                } else {
                    (member_count - 1).max(0)
                };
                let attachment = json!({
                    "attach_only": false,
                    "attach_type": 1,
                    "src_logId": src_log_id,
                    "src_userId": src_user_id,
                    "src_type": src_type,
                    "src_message": src_message,
                })
                .to_string();
                let msg = ChatMessage {
                    chat_id,
                    log_id,
                    author_id: self.my_id,
                    author_name: "나".into(),
                    msg_type: 26,
                    text: trimmed.to_string(),
                    attachment,
                    local_media_path: String::new(),
                    send_at: now,
                    unread_count: unread,
                    is_mine: true,
                };
                self.messages.entry(chat_id).or_default().push(msg.clone());
                if let Some(room) = self.rooms.get_mut(&chat_id) {
                    room.last_message = trimmed.to_string();
                    room.last_log_id = log_id;
                    room.last_seen_log_id = log_id;
                    room.last_send_at = now;
                    queue.push(json!({
                        "event": "new_message",
                        "chat_id": chat_id,
                        "message": msg,
                        "room_preview": room.clone(),
                        "total_unread": self.total_unread(),
                    }));
                }
                if chat_id != 90003 {
                    return Some((chat_id, trimmed.to_string()));
                }
            }
            CoreCommand::SendFile {
                chat_id,
                path,
                file_name,
                data_base64,
            } => {
                let name = if !file_name.trim().is_empty() {
                    file_name.trim().to_string()
                } else {
                    Path::new(&path)
                        .file_name()
                        .and_then(|s| s.to_str())
                        .unwrap_or("attachment")
                        .to_string()
                };
                let ext = Path::new(&name)
                    .extension()
                    .and_then(|s| s.to_str())
                    .unwrap_or("")
                    .to_lowercase();
                let decoded = if !data_base64.is_empty() {
                    base64_decode(&data_base64).ok()
                } else {
                    None
                };
                let is_img = matches!(ext.as_str(), "png" | "jpg" | "jpeg" | "gif" | "webp")
                    || decoded
                        .as_ref()
                        .is_some_and(|b| crate::media::detect_media_type(b, &ext).0 == 2);
                let msg_type = if is_img { 2 } else { 18 };
                let log_id = self.next_log_id.fetch_add(1, Ordering::Relaxed);
                let now = now_unix();
                let size = decoded.as_ref().map(|b| b.len()).unwrap_or(0);
                let attachment = json!({ "name": name, "s": size }).to_string();
                let preview = format_message_preview(msg_type, &name, &attachment);
                let member_count = self
                    .rooms
                    .get(&chat_id)
                    .map(|r| r.member_count)
                    .unwrap_or(2);
                let unread = if chat_id == 90003 || member_count <= 1 {
                    0
                } else {
                    (member_count - 1).max(0)
                };
                let msg = ChatMessage {
                    chat_id,
                    log_id,
                    author_id: self.my_id,
                    author_name: "나".into(),
                    msg_type,
                    text: if is_img { String::new() } else { name.clone() },
                    attachment,
                    local_media_path: if is_img && !path.is_empty() {
                        path.clone()
                    } else {
                        String::new()
                    },
                    send_at: now,
                    unread_count: unread,
                    is_mine: true,
                };
                self.messages.entry(chat_id).or_default().push(msg.clone());
                if let Some(room) = self.rooms.get_mut(&chat_id) {
                    room.last_message = preview;
                    room.last_log_id = log_id;
                    room.last_seen_log_id = log_id;
                    room.last_send_at = now;
                    queue.push(json!({
                        "event": "new_message",
                        "chat_id": chat_id,
                        "message": msg,
                        "room_preview": room.clone(),
                        "total_unread": self.total_unread(),
                    }));
                }
            }
            CoreCommand::DeleteMessage { chat_id, log_id } => {
                if let Some(msgs) = self.messages.get_mut(&chat_id) {
                    for m in msgs.iter_mut() {
                        if m.log_id == log_id {
                            m.msg_type = base_msg_type(m.msg_type) | CHAT_TYPE_DELETED_MASK;
                            m.text = "삭제된 메시지입니다.".to_string();
                            m.attachment.clear();
                            m.local_media_path.clear();
                        }
                    }
                }
                if let Some(room) = self.rooms.get_mut(&chat_id) {
                    if log_id >= room.last_log_id {
                        room.last_message = "삭제된 메시지입니다.".to_string();
                    }
                    queue.push(json!({
                        "event": "message_deleted",
                        "chat_id": chat_id,
                        "log_id": log_id,
                        "room_preview": room.clone(),
                        "total_unread": self.total_unread(),
                    }));
                }
            }
            CoreCommand::SearchMessages { chat_id, query } => {
                let q = query.trim().to_lowercase();
                let matched: Vec<ChatMessage> = self
                    .messages
                    .get(&chat_id)
                    .map(|list| {
                        list.iter()
                            .filter(|m| {
                                !q.is_empty()
                                    && base_msg_type(m.msg_type) != 0
                                    && !is_deleted_type(m.msg_type)
                                    && (m.text.to_lowercase().contains(&q)
                                        || m.author_name.to_lowercase().contains(&q))
                            })
                            .cloned()
                            .collect()
                    })
                    .unwrap_or_default();
                queue.push(json!({
                    "event": "search_results",
                    "chat_id": chat_id,
                    "query": query,
                    "messages": matched,
                }));
            }
            CoreCommand::Logout => {
                queue.push(json!({
                    "event": "auth_state",
                    "state": "logged_out",
                    "user_id": 0,
                    "nickname": "",
                    "email": "",
                    "error": "",
                }));
            }
            _ => {
                let _ = rt;
            }
        }
        None
    }

    pub fn inject_simulated_reply(&mut self, chat_id: i64, original: &str, queue: &EventQueue) {
        let log_id = self.next_log_id.fetch_add(1, Ordering::Relaxed);
        let now = now_unix();
        let (author_id, author_name) = self
            .members
            .get(&chat_id)
            .and_then(|ms| ms.iter().find(|m| m.user_id != self.my_id))
            .map(|m| (m.user_id, m.nickname.clone()))
            .unwrap_or((2001, "김민수".into()));
        let reply = format!("(데모 응답) \"{original}\" 잘 받았어!");
        let msg = ChatMessage {
            chat_id,
            log_id,
            author_id,
            author_name,
            msg_type: 1,
            text: reply.clone(),
            attachment: String::new(),
            local_media_path: String::new(),
            send_at: now,
            unread_count: 0,
            is_mine: false,
        };
        let wms = self.watermarks.entry(chat_id).or_default();
        if let Some(w) = wms.iter_mut().find(|w| w.user_id == author_id) {
            w.watermark = w.watermark.max(log_id);
        } else {
            wms.push(WatermarkInfo {
                user_id: author_id,
                watermark: log_id,
            });
        }
        let wms_clone = wms.clone();
        if let Some(list) = self.messages.get_mut(&chat_id) {
            for m in list.iter_mut() {
                if m.is_mine && m.unread_count > 0 {
                    m.unread_count = (m.unread_count - 1).max(0);
                }
            }
            list.push(msg.clone());
            queue.push(json!({
                "event": "read_receipt",
                "chat_id": chat_id,
                "user_id": author_id,
                "watermark": log_id - 1,
                "messages": list,
                "watermarks": wms_clone,
            }));
        }
        if let Some(room) = self.rooms.get_mut(&chat_id) {
            room.last_message = reply;
            room.last_log_id = log_id;
            room.last_send_at = now;
            room.unread_count += 1;
            queue.push(json!({
                "event": "new_message",
                "chat_id": chat_id,
                "message": msg,
                "room_preview": room.clone(),
                "total_unread": self.total_unread(),
            }));
        }
    }
}

fn now_unix() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs() as i64
}

pub fn serialize_demo_echo(_v: Value) {}
