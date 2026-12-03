use std::collections::{HashMap, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use anyhow::{anyhow, Result};
use bson::Document;
use serde::Deserialize;
use serde_json::{json, Value};
use tokio::sync::{broadcast, mpsc, watch};

use crate::auth::{
    self, build_http_client, fetch_friends, fetch_my_profile, generate_passcode,
    poll_register_device, refresh_oauth_token, LoginOutcome,
};
use crate::config::{default_config_dir, DeviceIdentity, SessionData};
use crate::demo::DemoBackend;
use crate::loco::packet::{bson_i32, bson_i64, bson_str};
use crate::loco::session::{booking, checkin, LocoSession, PushPacket};
use crate::loco::transport::ensure_rustls_provider;
use crate::media::{
    base64_decode, base64_encode, cached_media_path, download_media_cached,
    parse_attachment_media,
};
use crate::models::{
    base_msg_type, format_display_text, format_message_preview, is_deleted_type,
    is_valid_room_title, parse_feed_message, ChatMessage, FeedAction, MemberInfo, RoomSummary,
    WatermarkInfo,
};
use crate::store::{compute_unread_for_message, Store};

pub struct EventQueue {
    efd: i32,
    ffi_queue_enabled: bool,
    events: Mutex<VecDeque<String>>,
    bcast: broadcast::Sender<Value>,
}

impl EventQueue {
    pub fn new() -> Result<Self> {
        let efd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if efd < 0 {
            return Err(anyhow!("eventfd() failed: {}", std::io::Error::last_os_error()));
        }
        let (bcast, _) = broadcast::channel(1024);
        Ok(Self {
            efd,
            ffi_queue_enabled: true,
            events: Mutex::new(VecDeque::new()),
            bcast,
        })
    }

    pub fn new_daemon() -> Self {
        let (bcast, _) = broadcast::channel(1024);
        Self {
            efd: -1,
            ffi_queue_enabled: false,
            events: Mutex::new(VecDeque::new()),
            bcast,
        }
    }

    pub fn fd(&self) -> i32 {
        self.efd
    }

    pub fn subscribe(&self) -> broadcast::Receiver<Value> {
        self.bcast.subscribe()
    }

    pub fn push(&self, val: Value) {
        let _ = self.bcast.send(val.clone());
        if self.ffi_queue_enabled {
            if let Ok(s) = serde_json::to_string(&val) {
                {
                    let mut q = self.events.lock().unwrap();
                    q.push_back(s);
                }
                let inc: u64 = 1;
                let bytes = inc.to_ne_bytes();
                unsafe {
                    libc::write(self.efd, bytes.as_ptr() as *const libc::c_void, 8);
                }
            }
        }
    }

    pub fn pop(&self) -> Option<String> {
        let mut q = self.events.lock().unwrap();
        q.pop_front()
    }
}

impl Drop for EventQueue {
    fn drop(&mut self) {
        if self.efd >= 0 {
            unsafe {
                libc::close(self.efd);
            }
        }
    }
}

#[derive(Debug, Deserialize)]
#[serde(tag = "cmd", rename_all = "snake_case")]
pub enum CoreCommand {
    Init,
    Login {
        email: String,
        password: String,
        #[serde(default)]
        device_name: String,
    },
    RequestPasscode,
    CancelPasscode,
    Logout,
    RefreshFriends,
    RefreshRooms,
    OpenRoom {
        chat_id: i64,
    },
    LoadOlderMessages {
        chat_id: i64,
        before_log_id: i64,
    },
    SendText {
        chat_id: i64,
        text: String,
    },
    SendReply {
        chat_id: i64,
        text: String,
        src_log_id: i64,
        src_user_id: i64,
        src_type: i32,
        #[serde(default)]
        src_message: String,
    },
    SendFile {
        chat_id: i64,
        #[serde(default)]
        path: String,
        #[serde(default)]
        file_name: String,
        #[serde(default)]
        data_base64: String,
    },
    DeleteMessage {
        chat_id: i64,
        log_id: i64,
    },
    MarkRead {
        chat_id: i64,
        log_id: i64,
    },
    OpenDm {
        user_id: i64,
    },
    CreateChat {
        member_ids: Vec<i64>,
        #[serde(default)]
        title: String,
    },
    InviteMembers {
        chat_id: i64,
        member_ids: Vec<i64>,
    },
    SetRoomTitle {
        chat_id: i64,
        title: String,
    },
    LeaveRoom {
        chat_id: i64,
    },
    SearchMessages {
        chat_id: i64,
        query: String,
    },
    DownloadMedia {
        chat_id: i64,
        log_id: i64,
        url: String,
    },
    FetchMedia {
        chat_id: i64,
        log_id: i64,
        url: String,
        #[serde(default)]
        ext: String,
    },
}

struct PendingCredentials {
    email: String,
    password: String,
    device: DeviceIdentity,
}

pub struct EngineHandle {
    pub queue: Arc<EventQueue>,
    cmd_tx: mpsc::UnboundedSender<CoreCommand>,
    runtime: Option<tokio::runtime::Runtime>,
    store: Option<Arc<Store>>,
    demo_mode: bool,
}

impl EngineHandle {
    pub fn start(config_dir: Option<PathBuf>, demo_mode: bool) -> Result<Self> {
        let queue = Arc::new(EventQueue::new()?);
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(3)
            .enable_all()
            .build()?;
        let rt_handle = runtime.handle().clone();
        Self::start_inner(config_dir, demo_mode, queue, rt_handle, Some(runtime))
    }

    pub fn start_on_runtime(
        config_dir: Option<PathBuf>,
        demo_mode: bool,
        rt: tokio::runtime::Handle,
    ) -> Result<Self> {
        let queue = Arc::new(EventQueue::new_daemon());
        Self::start_inner(config_dir, demo_mode, queue, rt, None)
    }

    fn start_inner(
        config_dir: Option<PathBuf>,
        demo_mode: bool,
        queue: Arc<EventQueue>,
        rt_handle: tokio::runtime::Handle,
        runtime: Option<tokio::runtime::Runtime>,
    ) -> Result<Self> {
        ensure_rustls_provider();
        let dir = config_dir.unwrap_or_else(default_config_dir);
        if !demo_mode {
            std::fs::create_dir_all(&dir)?;
        }

        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let queue_task = Arc::clone(&queue);

        let store = if demo_mode {
            rt_handle.spawn(run_demo_loop(cmd_rx, queue_task, rt_handle.clone()));
            None
        } else {
            let store = Arc::new(Store::open(&dir.join("cache.db"))?);
            rt_handle.spawn(run_live_loop(dir, Arc::clone(&store), cmd_rx, queue_task));
            Some(store)
        };

        Ok(Self {
            queue,
            cmd_tx,
            runtime,
            store,
            demo_mode,
        })
    }

    pub fn store(&self) -> Option<Arc<Store>> {
        self.store.clone()
    }

    pub fn demo_mode(&self) -> bool {
        self.demo_mode
    }

    pub fn subscribe(&self) -> broadcast::Receiver<Value> {
        self.queue.subscribe()
    }

    pub fn send_command(&self, cmd: CoreCommand) -> Result<()> {
        self.cmd_tx
            .send(cmd)
            .map_err(|_| anyhow!("core loop terminated"))
    }

    pub fn send_command_json(&self, raw: &str) -> Result<()> {
        let cmd: CoreCommand = serde_json::from_str(raw)?;
        self.send_command(cmd)
    }

    pub fn shutdown(self) {
        drop(self.cmd_tx);
        if let Some(rt) = self.runtime {
            rt.shutdown_timeout(Duration::from_secs(2));
        }
    }
}

async fn run_demo_loop(
    mut cmd_rx: mpsc::UnboundedReceiver<CoreCommand>,
    queue: Arc<EventQueue>,
    rt: tokio::runtime::Handle,
) {
    let mut demo = DemoBackend::new();
    let (sim_tx, mut sim_rx) = mpsc::unbounded_channel::<(i64, String)>();

    loop {
        tokio::select! {
            maybe_cmd = cmd_rx.recv() => {
                let Some(cmd) = maybe_cmd else { break; };
                if let Some((chat_id, text)) = demo.handle_command(cmd, &queue, &rt) {
                    let tx = sim_tx.clone();
                    tokio::spawn(async move {
                        tokio::time::sleep(Duration::from_millis(1200)).await;
                        let _ = tx.send((chat_id, text));
                    });
                }
            }
            maybe_sim = sim_rx.recv() => {
                if let Some((chat_id, original)) = maybe_sim {
                    demo.inject_simulated_reply(chat_id, &original, &queue);
                }
            }
        }
    }
}

enum InternalEvent {
    SessionConnected {
        generation: u64,
        session_handle: Arc<LocoSession>,
        rooms: Vec<RoomSummary>,
    },
    SessionError {
        generation: u64,
        fatal_auth: bool,
        message: String,
    },
    Push {
        generation: u64,
        packet: PushPacket,
    },
    Disconnected {
        generation: u64,
        reason: String,
    },
    PasscodeApproved {
        email: String,
        password: String,
        device: DeviceIdentity,
    },
    PasscodeFailed {
        message: String,
    },
}

struct LiveState {
    config_dir: PathBuf,
    store: Arc<Store>,
    http: reqwest::Client,
    queue: Arc<EventQueue>,
    session_data: Option<SessionData>,
    loco: Option<Arc<LocoSession>>,
    generation: u64,
    pending_creds: Option<PendingCredentials>,
    passcode_cancel_tx: Option<watch::Sender<bool>>,
    reconnect_task: Option<tokio::task::JoinHandle<()>>,
    reader_forward_task: Option<tokio::task::JoinHandle<()>>,
    internal_tx: mpsc::UnboundedSender<InternalEvent>,
}

async fn run_live_loop(
    config_dir: PathBuf,
    store: Arc<Store>,
    mut cmd_rx: mpsc::UnboundedReceiver<CoreCommand>,
    queue: Arc<EventQueue>,
) {
    let http = match build_http_client() {
        Ok(c) => c,
        Err(e) => {
            queue.push(json!({
                "event": "toast",
                "level": "error",
                "message": format!("HTTP 클라이언트 초기화 실패: {e}"),
            }));
            return;
        }
    };

    let (internal_tx, mut internal_rx) = mpsc::unbounded_channel();
    let mut state = LiveState {
        config_dir,
        store,
        http,
        queue,
        session_data: None,
        loco: None,
        generation: 0,
        pending_creds: None,
        passcode_cancel_tx: None,
        reconnect_task: None,
        reader_forward_task: None,
        internal_tx,
    };

    loop {
        tokio::select! {
            maybe_cmd = cmd_rx.recv() => {
                let Some(cmd) = maybe_cmd else { break; };
                handle_live_command(&mut state, cmd).await;
            }
            maybe_ev = internal_rx.recv() => {
                let Some(ev) = maybe_ev else { break; };
                handle_internal_event(&mut state, ev).await;
            }
        }
    }

    if let Some(cancel) = state.passcode_cancel_tx.take() {
        let _ = cancel.send(true);
    }
    if let Some(t) = state.reconnect_task.take() {
        t.abort();
    }
    if let Some(t) = state.reader_forward_task.take() {
        t.abort();
    }
}

async fn handle_live_command(state: &mut LiveState, cmd: CoreCommand) {
    match cmd {
        CoreCommand::Init => {
            match SessionData::load(&state.config_dir) {
                Ok(Some(sess)) => {
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_in",
                        "user_id": sess.user_id,
                        "nickname": sess.nickname,
                        "email": sess.email,
                        "error": "",
                    }));
                    // Emit cached friends & rooms immediately before network connect completes
                    if let Ok(friends) = state.store.list_friends() {
                        if !friends.is_empty() {
                            state.queue.push(json!({
                                "event": "friends_updated",
                                "friends": friends,
                            }));
                        }
                    }
                    if let Ok(rooms) = state.store.list_rooms() {
                        if !rooms.is_empty() {
                            state.queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": state.store.total_unread(),
                            }));
                        }
                    }
                    state.session_data = Some(sess);
                    start_loco_connection(state, 0);
                }
                Ok(None) | Err(_) => {
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": "",
                    }));
                }
            }
        }
        CoreCommand::Login {
            email,
            password,
            device_name,
        } => {
            let email = email.trim().to_string();
            if email.is_empty() || password.is_empty() {
                state.queue.push(json!({
                    "event": "auth_state",
                    "state": "logged_out",
                    "user_id": 0,
                    "nickname": "",
                    "email": "",
                    "error": "이메일과 비밀번호를 입력해 주세요.",
                }));
                return;
            }
            state.queue.push(json!({
                "event": "auth_state",
                "state": "logging_in",
                "user_id": 0,
                "nickname": "",
                "email": email,
                "error": "",
            }));

            let mut device = match DeviceIdentity::load_or_create(&state.config_dir) {
                Ok(d) => d,
                Err(e) => {
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": format!("기기 식별자 생성 실패: {e}"),
                    }));
                    return;
                }
            };
            if !device_name.trim().is_empty() && device_name.trim() != device.device_name {
                device.device_name = device_name.trim().to_string();
                let _ = device.save(&state.config_dir);
            }

            match auth::login(&state.http, &email, &password, &device).await {
                Ok(LoginOutcome::Success(mut sess)) => {
                    state.pending_creds = None;
                    finish_authenticated_login(state, &mut sess).await;
                }
                Ok(LoginOutcome::NeedsPasscode) => {
                    state.pending_creds = Some(PendingCredentials {
                        email: email.clone(),
                        password,
                        device,
                    });
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "needs_passcode",
                        "user_id": 0,
                        "nickname": "",
                        "email": email,
                        "error": "새 기기 인증이 필요합니다.",
                    }));
                    // Automatically request passcode for seamless UX
                    issue_and_poll_passcode(state).await;
                }
                Ok(LoginOutcome::BadCredentials(code)) => {
                    state.pending_creds = None;
                    let msg = if code == 12 {
                        "비밀번호가 올바르지 않습니다. 확인 후 다시 입력해 주세요. (코드 12)"
                    } else {
                        "계정 또는 이메일을 확인해 주세요. (코드 30)"
                    };
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": msg,
                    }));
                }
                Ok(LoginOutcome::Error(code, msg)) => {
                    state.pending_creds = None;
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": format!("{msg} (코드 {code})"),
                    }));
                }
                Err(e) => {
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": format!("로그인 요청 오류: {e}"),
                    }));
                }
            }
        }
        CoreCommand::RequestPasscode => {
            issue_and_poll_passcode(state).await;
        }
        CoreCommand::CancelPasscode => {
            if let Some(cancel) = state.passcode_cancel_tx.take() {
                let _ = cancel.send(true);
            }
            state.pending_creds = None;
            state.queue.push(json!({
                "event": "auth_state",
                "state": "logged_out",
                "user_id": 0,
                "nickname": "",
                "email": "",
                "error": "기기 등록이 취소되었습니다.",
            }));
        }
        CoreCommand::Logout => {
            disconnect_active(state);
            state.pending_creds = None;
            state.session_data = None;
            let _ = SessionData::delete(&state.config_dir);
            let _ = state.store.clear_all();
            state.queue.push(json!({
                "event": "auth_state",
                "state": "logged_out",
                "user_id": 0,
                "nickname": "",
                "email": "",
                "error": "",
            }));
            state.queue.push(json!({
                "event": "connection_state",
                "state": "disconnected",
                "detail": "로그아웃됨",
            }));
        }
        CoreCommand::RefreshFriends => {
            let Some(sess) = state.session_data.clone() else { return; };
            let http = state.http.clone();
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match fetch_friends(&http, &sess).await {
                    Ok(friends) => {
                        let _ = store.replace_friends(&friends);
                        queue.push(json!({
                            "event": "friends_updated",
                            "friends": friends,
                        }));
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "level": "error",
                            "message": format!("친구 목록 갱신 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::RefreshRooms => {
            if state.loco.is_some() {
                start_loco_connection(state, 0);
            } else if let Ok(rooms) = state.store.list_rooms() {
                state.queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": rooms,
                    "total_unread": state.store.total_unread(),
                }));
            }
        }
        CoreCommand::OpenRoom { chat_id } => {
            open_room_flow(state, chat_id).await;
        }
        CoreCommand::LoadOlderMessages {
            chat_id,
            before_log_id,
        } => {
            if let Ok((older, has_more_local)) =
                state.store.get_older_messages(chat_id, before_log_id, 60)
            {
                if !older.is_empty() {
                    state.queue.push(json!({
                        "event": "messages_prepended",
                        "chat_id": chat_id,
                        "messages": older,
                        "has_more": has_more_local || state.loco.is_some(),
                    }));
                    return;
                }
            }
            let (Some(loco), Some(sess)) = (state.loco.clone(), state.session_data.clone()) else {
                state.queue.push(json!({
                    "event": "messages_prepended",
                    "chat_id": chat_id,
                    "messages": [],
                    "has_more": false,
                }));
                return;
            };
            if before_log_id <= 1 {
                state.queue.push(json!({
                    "event": "messages_prepended",
                    "chat_id": chat_id,
                    "messages": [],
                    "has_more": false,
                }));
                return;
            }
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            let config_dir = state.config_dir.clone();
            tokio::spawn(async move {
                let members = store.list_room_members(chat_id).unwrap_or_default();
                let mut member_map: HashMap<i64, String> = members
                    .into_iter()
                    .map(|m| (m.user_id, m.nickname))
                    .collect();
                member_map.insert(sess.user_id, sess.nickname.clone());

                let mut cur = 0_i64;
                let max = before_log_id - 1;
                let mut collected = Vec::new();
                let mut reached_end = false;
                for batch in 0..6 {
                    let Ok(sync_doc) = loco.sync_messages(chat_id, cur, max).await else {
                        break;
                    };
                    if let Some(min_lid) = bson_i64(&sync_doc, &["minLogId", "jsi"]) {
                        if min_lid >= before_log_id {
                            reached_end = true;
                            break;
                        }
                    }
                    let is_ok = sync_doc.get_bool("isOK").unwrap_or(true);
                    let logs = sync_doc
                        .get_array("chatLogs")
                        .map(|a| a.to_vec())
                        .unwrap_or_default();
                    if logs.is_empty() {
                        reached_end = true;
                        break;
                    }
                    let mut max_seen = cur;
                    for v in logs {
                        let Some(d) = v.as_document() else { continue; };
                        let lid = bson_i64(d, &["logId"]).unwrap_or(0);
                        if lid > max_seen {
                            max_seen = lid;
                        }
                        if lid >= before_log_id {
                            continue;
                        }
                        let author_id = bson_i64(d, &["authorId"]).unwrap_or(0);
                        let nick = bson_str(d, &["authorNickname"]).to_string();
                        let author_name = if !nick.is_empty() {
                            nick
                        } else {
                            member_map
                                .get(&author_id)
                                .cloned()
                                .unwrap_or_else(|| author_id.to_string())
                        };
                        match resolve_chatlog_doc(d, chat_id, sess.user_id, author_name, -1, &config_dir) {
                            Some(ResolvedLog::Deleted { target_log_id, .. }) => {
                                let _ = store.mark_message_deleted(chat_id, target_log_id);
                            }
                            Some(ResolvedLog::Message(m)) => {
                                collected.push(m);
                            }
                            None => {}
                        }
                    }
                    if is_ok || max_seen <= cur {
                        reached_end = is_ok;
                        break;
                    }
                    cur = max_seen;
                    if batch < 5 {
                        tokio::time::sleep(Duration::from_millis(200)).await;
                    }
                }
                if !collected.is_empty() {
                    let _ = store.upsert_messages(&collected);
                    let _ = store.recompute_room_unread_counts(chat_id, sess.user_id, 400);
                }
                let (older, has_more_local) = store
                    .get_older_messages(chat_id, before_log_id, 60)
                    .unwrap_or_default();
                let has_more = has_more_local || (!older.is_empty() && !reached_end);
                queue.push(json!({
                    "event": "messages_prepended",
                    "chat_id": chat_id,
                    "messages": older,
                    "has_more": has_more,
                }));
            });
        }
        CoreCommand::SendText { chat_id, text } => {
            let trimmed = text.trim().to_string();
            if trimmed.is_empty() {
                return;
            }
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let my_id = state.session_data.as_ref().map(|s| s.user_id).unwrap_or(0);
            let my_nick = state
                .session_data
                .as_ref()
                .map(|s| s.nickname.clone())
                .unwrap_or_else(|| "나".into());
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match loco.write_message(chat_id, &trimmed, 1, "{}").await {
                    Ok(resp) => {
                        let log_doc = resp.get_document("chatLog").unwrap_or(&resp);
                        let log_id = bson_i64(log_doc, &["logId"])
                            .or_else(|| bson_i64(&resp, &["logId"]))
                            .unwrap_or_else(now_unix);
                        let send_at = bson_i64(log_doc, &["sendAt"]).unwrap_or_else(now_unix);
                        if my_id > 0 {
                            let _ = store.upsert_room_watermark(chat_id, my_id, log_id);
                        }
                        let unread_count = compute_outgoing_unread(&store, chat_id, log_id, my_id);
                        let msg = ChatMessage {
                            chat_id,
                            log_id,
                            author_id: my_id,
                            author_name: my_nick,
                            msg_type: 1,
                            text: trimmed.clone(),
                            attachment: String::new(),
                            local_media_path: String::new(),
                            send_at,
                            unread_count,
                            is_mine: true,
                        };
                        let _ = store.upsert_messages(std::slice::from_ref(&msg));
                        if let Ok(Some(mut room)) = store.get_room(chat_id) {
                            room.last_message = trimmed.clone();
                            room.last_log_id = room.last_log_id.max(log_id);
                            room.last_seen_log_id = room.last_seen_log_id.max(log_id);
                            room.last_send_at = room.last_send_at.max(send_at);
                            room.unread_count = 0;
                            let _ = store.upsert_rooms(std::slice::from_ref(&room));
                            queue.push(json!({
                                "event": "new_message",
                                "chat_id": chat_id,
                                "message": msg,
                                "room_preview": room,
                                "total_unread": store.total_unread(),
                            }));
                        }
                    }
                    Err(e) => {
                        // Never auto-retry WRITE timeout since server delivery is ambiguous
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("메시지 전송 실패 (재전송 안 함): {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::SendReply {
            chat_id,
            text,
            src_log_id,
            src_user_id,
            src_type,
            src_message,
        } => {
            let trimmed = text.trim().to_string();
            if trimmed.is_empty() {
                return;
            }
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let my_id = state.session_data.as_ref().map(|s| s.user_id).unwrap_or(0);
            let my_nick = state
                .session_data
                .as_ref()
                .map(|s| s.nickname.clone())
                .unwrap_or_else(|| "나".into());
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            let extra_json = json!({
                "attach_only": false,
                "attach_type": 1,
                "src_logId": src_log_id,
                "src_userId": src_user_id,
                "src_type": src_type,
                "src_message": src_message,
                "src_mentions": [],
            })
            .to_string();
            tokio::spawn(async move {
                match loco.write_message(chat_id, &trimmed, 26, &extra_json).await {
                    Ok(resp) => {
                        let log_doc = resp.get_document("chatLog").unwrap_or(&resp);
                        let log_id = bson_i64(log_doc, &["logId"])
                            .or_else(|| bson_i64(&resp, &["logId"]))
                            .unwrap_or_else(now_unix);
                        let send_at = bson_i64(log_doc, &["sendAt"]).unwrap_or_else(now_unix);
                        let att = bson_str(log_doc, &["attachment"]);
                        let attachment = if att.is_empty() {
                            extra_json.clone()
                        } else {
                            att.to_string()
                        };
                        if my_id > 0 {
                            let _ = store.upsert_room_watermark(chat_id, my_id, log_id);
                        }
                        let unread_count = compute_outgoing_unread(&store, chat_id, log_id, my_id);
                        let msg = ChatMessage {
                            chat_id,
                            log_id,
                            author_id: my_id,
                            author_name: my_nick,
                            msg_type: 26,
                            text: trimmed.clone(),
                            attachment,
                            local_media_path: String::new(),
                            send_at,
                            unread_count,
                            is_mine: true,
                        };
                        let _ = store.upsert_messages(std::slice::from_ref(&msg));
                        if let Ok(Some(mut room)) = store.get_room(chat_id) {
                            room.last_message = trimmed.clone();
                            room.last_log_id = room.last_log_id.max(log_id);
                            room.last_seen_log_id = room.last_seen_log_id.max(log_id);
                            room.last_send_at = room.last_send_at.max(send_at);
                            room.unread_count = 0;
                            let _ = store.upsert_rooms(std::slice::from_ref(&room));
                            queue.push(json!({
                                "event": "new_message",
                                "chat_id": chat_id,
                                "message": msg,
                                "room_preview": room,
                                "total_unread": store.total_unread(),
                            }));
                        }
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("답장 전송 실패 (재전송 안 함): {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::SendFile {
            chat_id,
            path,
            file_name,
            data_base64,
        } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let Some(sess) = state.session_data.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "로그인이 필요합니다.",
                }));
                return;
            };
            let http = state.http.clone();
            let my_id = sess.user_id;
            let my_nick = sess.nickname.clone();
            let store = Arc::clone(&state.store);
            let config_dir = state.config_dir.clone();
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                eprintln!(
                    "[cutefish-kakao] send_file start chat_id={chat_id} b64_len={} has_path={}",
                    data_base64.len(),
                    !path.is_empty()
                );
                queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "info",
                    "message": "파일 업로드 중...",
                }));
                let mut uploaded_bytes: Option<Vec<u8>> = None;
                let upload_res = if !data_base64.is_empty() {
                    match base64_decode(&data_base64) {
                        Ok(bytes) => {
                            if bytes.len() > 50 * 1024 * 1024 {
                                Err(anyhow!("파일 크기가 50MB 제한을 초과했습니다"))
                            } else {
                                let name = if file_name.trim().is_empty() {
                                    "file"
                                } else {
                                    file_name.trim()
                                };
                                let res = loco
                                    .upload_media_bytes(&http, &sess, chat_id, name, &bytes)
                                    .await;
                                uploaded_bytes = Some(bytes);
                                res
                            }
                        }
                        Err(e) => Err(anyhow!("base64 디코딩 실패: {e}")),
                    }
                } else if !path.is_empty() {
                    loco.upload_media(&http, &sess, chat_id, Path::new(&path)).await
                } else {
                    Err(anyhow!("전송할 파일 경로 또는 데이터가 없습니다"))
                };

                match upload_res {
                    Ok(maybe_log_doc) => {
                        eprintln!(
                            "[cutefish-kakao] send_file ok chat_id={chat_id} has_log={}",
                            maybe_log_doc.is_some()
                        );
                        if let Some(log_doc) = maybe_log_doc {
                            if let Some(ResolvedLog::Message(mut msg)) =
                                resolve_chatlog_doc(&log_doc, chat_id, my_id, my_nick, 0, &config_dir)
                            {
                                if my_id > 0 {
                                    let _ = store.upsert_room_watermark(chat_id, my_id, msg.log_id);
                                }
                                msg.unread_count =
                                    compute_outgoing_unread(&store, chat_id, msg.log_id, my_id);

                                if base_msg_type(msg.msg_type) == 2 {
                                    if !path.is_empty() && Path::new(&path).is_file() {
                                        msg.local_media_path = path.clone();
                                    } else if let Some(ref raw) = uploaded_bytes {
                                        if let Some((url, ext)) = parse_attachment_media(&msg.attachment, 2) {
                                            let dst = cached_media_path(&config_dir, &url, &ext);
                                            if let Some(p) = dst.parent() {
                                                let _ = tokio::fs::create_dir_all(p).await;
                                            }
                                            if tokio::fs::write(&dst, raw).await.is_ok() {
                                                msg.local_media_path = dst.to_string_lossy().to_string();
                                            }
                                        }
                                    }
                                }
                                let _ = store.upsert_messages(std::slice::from_ref(&msg));
                                if let Ok(Some(mut room)) = store.get_room(chat_id) {
                                    room.last_message = format_message_preview(
                                        msg.msg_type,
                                        &msg.text,
                                        &msg.attachment,
                                    );
                                    room.last_log_id = room.last_log_id.max(msg.log_id);
                                    room.last_seen_log_id = room.last_seen_log_id.max(msg.log_id);
                                    room.last_send_at = room.last_send_at.max(msg.send_at);
                                    room.unread_count = 0;
                                    let _ = store.upsert_rooms(std::slice::from_ref(&room));
                                    queue.push(json!({
                                        "event": "new_message",
                                        "chat_id": chat_id,
                                        "message": msg,
                                        "room_preview": room,
                                        "total_unread": store.total_unread(),
                                    }));
                                }
                            }
                        }
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "info",
                            "message": "파일 전송 완료",
                        }));
                    }
                    Err(e) => {
                        eprintln!(
                            "[cutefish-kakao] upload_media failed (chat_id={chat_id}, path={path}): {e:#}"
                        );
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("파일 전송 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::DeleteMessage { chat_id, log_id } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match loco.delete_message(chat_id, log_id).await {
                    Ok(()) => {
                        emit_deleted_event(&store, &queue, chat_id, log_id, log_id, 0);
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "info",
                            "message": "메시지를 삭제했습니다.",
                        }));
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("메시지 삭제 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::MarkRead { chat_id, log_id } => {
            if log_id <= 0 {
                return;
            }
            let my_id = state.session_data.as_ref().map(|s| s.user_id).unwrap_or(0);
            let _ = state.store.mark_room_read(chat_id, log_id);
            if my_id > 0 {
                let _ = state.store.upsert_room_watermark(chat_id, my_id, log_id);
            }
            if let Ok((msgs, watermarks)) =
                state.store.recompute_room_unread_counts(chat_id, my_id, 200)
            {
                state.queue.push(json!({
                    "event": "read_receipt",
                    "chat_id": chat_id,
                    "user_id": my_id,
                    "watermark": log_id,
                    "messages": msgs,
                    "watermarks": watermarks,
                }));
            }
            if let Ok(rooms) = state.store.list_rooms() {
                state.queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": rooms,
                    "total_unread": state.store.total_unread(),
                }));
            }
            if let Some(loco) = state.loco.clone() {
                tokio::spawn(async move {
                    let _ = loco.noti_read(chat_id, log_id).await;
                });
            }
        }
        CoreCommand::OpenDm { user_id } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            let friend_nick = store
                .list_friends()
                .ok()
                .and_then(|fs| fs.into_iter().find(|f| f.user_id == user_id))
                .map(|f| f.nickname)
                .unwrap_or_else(|| format!("사용자 {user_id}"));
            match loco.create_chat(&[user_id]).await {
                Ok(chat_id) => {
                    if store.get_room(chat_id).ok().flatten().is_none() {
                        let room = RoomSummary {
                            chat_id,
                            title: friend_nick,
                            kind: "DirectChat".into(),
                            member_count: 2,
                            unread_count: 0,
                            last_message: String::new(),
                            last_log_id: 0,
                            last_seen_log_id: 0,
                            last_send_at: now_unix(),
                        };
                        let _ = store.upsert_rooms(&[room]);
                        if let Ok(rooms) = store.list_rooms() {
                            queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": store.total_unread(),
                            }));
                        }
                    }
                    open_room_flow(state, chat_id).await;
                }
                Err(e) => {
                    queue.push(json!({
                        "event": "toast",
                        "level": "error",
                        "message": format!("1:1 대화방 열기 실패: {e}"),
                    }));
                }
            }
        }
        CoreCommand::CreateChat { member_ids, title } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            if member_ids.is_empty() {
                state.queue.push(json!({
                    "event": "toast",
                    "level": "error",
                    "message": "대화 상대를 한 명 이상 선택해 주세요.",
                }));
                return;
            }
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            let friends = store.list_friends().unwrap_or_default();
            let resolved_title = if !title.trim().is_empty() {
                title.trim().to_string()
            } else {
                let nicks: Vec<String> = member_ids
                    .iter()
                    .filter_map(|uid| {
                        friends
                            .iter()
                            .find(|f| f.user_id == *uid)
                            .map(|f| f.nickname.clone())
                    })
                    .take(4)
                    .collect();
                if nicks.is_empty() {
                    format!("사용자 {}", member_ids[0])
                } else {
                    nicks.join(", ")
                }
            };
            match loco.create_chat_with_name(&member_ids, &title).await {
                Ok(chat_id) => {
                    let kind = if member_ids.len() > 1 {
                        "MultiChat"
                    } else {
                        "DirectChat"
                    };
                    let room = RoomSummary {
                        chat_id,
                        title: resolved_title,
                        kind: kind.into(),
                        member_count: (member_ids.len() + 1) as i32,
                        unread_count: 0,
                        last_message: String::new(),
                        last_log_id: 0,
                        last_seen_log_id: 0,
                        last_send_at: now_unix(),
                    };
                    let _ = store.upsert_rooms(&[room]);
                    if let Ok(rooms) = store.list_rooms() {
                        queue.push(json!({
                            "event": "rooms_updated",
                            "rooms": rooms,
                            "total_unread": store.total_unread(),
                        }));
                    }
                    open_room_flow(state, chat_id).await;
                }
                Err(e) => {
                    queue.push(json!({
                        "event": "toast",
                        "level": "error",
                        "message": format!("채팅방 만들기 실패: {e}"),
                    }));
                }
            }
        }
        CoreCommand::InviteMembers {
            chat_id,
            member_ids,
        } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let clean_ids: Vec<i64> = member_ids.into_iter().filter(|&id| id > 0).collect();
            if clean_ids.is_empty() {
                return;
            }
            let Some(sess) = state.session_data.clone() else { return; };
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match loco.add_members(chat_id, &clean_ids).await {
                    Ok(()) => {
                        let mut room = store.get_room(chat_id).ok().flatten().unwrap_or(RoomSummary {
                            chat_id,
                            title: String::new(),
                            kind: "MultiChat".into(),
                            member_count: (clean_ids.len() + 1) as i32,
                            unread_count: 0,
                            last_message: String::new(),
                            last_log_id: 0,
                            last_seen_log_id: 0,
                            last_send_at: now_unix(),
                        });
                        if let Ok(info_doc) = loco.chat_info(chat_id).await {
                            if let Ok(ci) = info_doc.get_document("chatInfo") {
                                if let Some(mc) = bson_i32(ci, &["activeMembersCount"]) {
                                    room.member_count = mc;
                                }
                                let t = extract_title_from_chat_info(ci, sess.user_id);
                                if is_valid_room_title(&t) {
                                    room.title = t;
                                }
                            }
                        }
                        let mut members = store.list_room_members(chat_id).unwrap_or_default();
                        if let Ok(mem_doc) = loco.get_members(chat_id).await {
                            if let Ok(arr) = mem_doc.get_array("members") {
                                let parsed = parse_members_array(arr);
                                if !parsed.is_empty() {
                                    let _ = store.upsert_room_members(chat_id, &parsed);
                                    members = parsed;
                                }
                            }
                        }
                        let _ = store.upsert_rooms(std::slice::from_ref(&room));
                        queue.push(json!({
                            "event": "room_updated",
                            "chat_id": chat_id,
                            "room": room,
                            "members": members,
                        }));
                        if let Ok(rooms) = store.list_rooms() {
                            queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": store.total_unread(),
                            }));
                        }
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "info",
                            "message": "멤버를 초대했습니다.",
                        }));
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("멤버 초대 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::SetRoomTitle { chat_id, title } => {
            let trimmed = title.trim().to_string();
            if trimmed.is_empty() {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅방 이름을 입력해 주세요.",
                }));
                return;
            }
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match loco.set_meta(chat_id, 3, &trimmed).await {
                    Ok(_) => {
                        if let Ok(Some(mut room)) = store.get_room(chat_id) {
                            room.title = trimmed.clone();
                            let _ = store.upsert_rooms(std::slice::from_ref(&room));
                            let members = store.list_room_members(chat_id).unwrap_or_default();
                            queue.push(json!({
                                "event": "room_updated",
                                "chat_id": chat_id,
                                "room": room,
                                "members": members,
                            }));
                        }
                        if let Ok(rooms) = store.list_rooms() {
                            queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": store.total_unread(),
                            }));
                        }
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "info",
                            "message": "채팅방 이름이 변경되었습니다.",
                        }));
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("채팅방 이름 변경 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::LeaveRoom { chat_id } => {
            let Some(loco) = state.loco.clone() else {
                state.queue.push(json!({
                    "event": "toast",
                    "chat_id": chat_id,
                    "level": "error",
                    "message": "채팅 서버에 연결되어 있지 않습니다.",
                }));
                return;
            };
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                match loco.leave_room(chat_id, false).await {
                    Ok(_) => {
                        let _ = store.delete_room(chat_id);
                        queue.push(json!({
                            "event": "room_left",
                            "chat_id": chat_id,
                        }));
                        if let Ok(rooms) = store.list_rooms() {
                            queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": store.total_unread(),
                            }));
                        }
                        queue.push(json!({
                            "event": "toast",
                            "level": "info",
                            "message": "채팅방에서 나갔습니다.",
                        }));
                    }
                    Err(e) => {
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("채팅방 나가기 실패: {e}"),
                        }));
                    }
                }
            });
        }
        CoreCommand::SearchMessages { chat_id, query } => {
            let results = state
                .store
                .search_messages(chat_id, &query, 100)
                .unwrap_or_default();
            state.queue.push(json!({
                "event": "search_results",
                "chat_id": chat_id,
                "query": query,
                "messages": results,
            }));
        }
        CoreCommand::DownloadMedia {
            chat_id,
            log_id,
            url,
        } => {
            let Some(sess) = state.session_data.clone() else { return; };
            let http = state.http.clone();
            let dir = state.config_dir.clone();
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            tokio::spawn(async move {
                if let Ok(local) = download_media_cached(&http, &sess, &dir, &url, "jpg").await {
                    let s = local.to_string_lossy().to_string();
                    let _ = store.update_message_media_path(chat_id, log_id, &s);
                    queue.push(json!({
                        "event": "media_ready",
                        "chat_id": chat_id,
                        "log_id": log_id,
                        "local_path": s,
                    }));
                }
            });
        }
        CoreCommand::FetchMedia {
            chat_id,
            log_id,
            url,
            ext,
        } => {
            if url.trim().is_empty() {
                return;
            }
            let Some(sess) = state.session_data.clone() else { return; };
            let http = state.http.clone();
            let dir = state.config_dir.clone();
            let store = Arc::clone(&state.store);
            let queue = Arc::clone(&state.queue);
            let ext_clean = if ext.trim().is_empty() {
                "dat".to_string()
            } else {
                ext.trim().to_lowercase()
            };
            tokio::spawn(async move {
                match download_media_cached(&http, &sess, &dir, &url, &ext_clean).await {
                    Ok(local) => {
                        let s = local.to_string_lossy().to_string();
                        if log_id > 0 {
                            let _ = store.update_message_media_path(chat_id, log_id, &s);
                        }
                        match tokio::fs::read(&local).await {
                            Ok(bytes) => {
                                if bytes.len() > 25 * 1024 * 1024 {
                                    queue.push(json!({
                                        "event": "toast",
                                        "chat_id": chat_id,
                                        "level": "error",
                                        "message": "파일 크기가 너무 커서 직접 불러올 수 없습니다 (25MB 초과).",
                                    }));
                                    return;
                                }
                                let data_base64 = base64_encode(&bytes);
                                queue.push(json!({
                                    "event": "media_data",
                                    "chat_id": chat_id,
                                    "log_id": log_id,
                                    "url": url,
                                    "ext": ext_clean,
                                    "data_base64": data_base64,
                                }));
                            }
                            Err(e) => {
                                queue.push(json!({
                                    "event": "toast",
                                    "chat_id": chat_id,
                                    "level": "error",
                                    "message": format!("미디어 파일 읽기 실패: {e}"),
                                }));
                            }
                        }
                    }
                    Err(e) => {
                        eprintln!("[cutefish-kakao] fetch_media failed ({url}): {e:#}");
                        queue.push(json!({
                            "event": "toast",
                            "chat_id": chat_id,
                            "level": "error",
                            "message": format!("미디어 다운로드 실패: {e}"),
                        }));
                    }
                }
            });
        }
    }
}

async fn issue_and_poll_passcode(state: &mut LiveState) {
    let Some(creds) = state.pending_creds.as_ref() else {
        state.queue.push(json!({
            "event": "toast",
            "level": "error",
            "message": "먼저 이메일과 비밀번호를 입력해 주세요.",
        }));
        return;
    };
    if let Some(prev) = state.passcode_cancel_tx.take() {
        let _ = prev.send(true);
    }

    match generate_passcode(&state.http, &creds.email, &creds.password, &creds.device).await {
        Ok(info) => {
            state.queue.push(json!({
                "event": "auth_state",
                "state": "waiting_passcode",
                "user_id": 0,
                "nickname": "",
                "email": creds.email,
                "error": "",
            }));
            state.queue.push(json!({
                "event": "passcode_issued",
                "passcode": info.passcode,
                "remaining_seconds": info.remaining_seconds,
            }));

            let (cancel_tx, cancel_rx) = watch::channel(false);
            state.passcode_cancel_tx = Some(cancel_tx);

            let http = state.http.clone();
            let email = creds.email.clone();
            let password = creds.password.clone();
            let device = creds.device.clone();
            let tx = state.internal_tx.clone();
            tokio::spawn(async move {
                match poll_register_device(&http, &email, &password, &device.device_uuid, cancel_rx)
                    .await
                {
                    Ok(true) => {
                        let _ = tx.send(InternalEvent::PasscodeApproved {
                            email,
                            password,
                            device,
                        });
                    }
                    Ok(false) => {
                        let _ = tx.send(InternalEvent::PasscodeFailed {
                            message: "기기 등록 시간이 만료되었거나 취소되었습니다.".into(),
                        });
                    }
                    Err(e) => {
                        let _ = tx.send(InternalEvent::PasscodeFailed {
                            message: e.to_string(),
                        });
                    }
                }
            });
        }
        Err(e) => {
            state.queue.push(json!({
                "event": "auth_state",
                "state": "logged_out",
                "user_id": 0,
                "nickname": "",
                "email": "",
                "error": format!("인증번호 발급 실패: {e}"),
            }));
        }
    }
}

async fn finish_authenticated_login(state: &mut LiveState, sess: &mut SessionData) {
    if let Ok(profile) = fetch_my_profile(&state.http, sess).await {
        if !profile.nickname.is_empty() {
            sess.nickname = profile.nickname;
        }
    }
    let _ = sess.save(&state.config_dir);
    state.session_data = Some(sess.clone());
    state.queue.push(json!({
        "event": "auth_state",
        "state": "logged_in",
        "user_id": sess.user_id,
        "nickname": sess.nickname,
        "email": sess.email,
        "error": "",
    }));

    if let Ok(friends) = fetch_friends(&state.http, sess).await {
        let _ = state.store.replace_friends(&friends);
        state.queue.push(json!({
            "event": "friends_updated",
            "friends": friends,
        }));
    }

    start_loco_connection(state, 0);
}

fn disconnect_active(state: &mut LiveState) {
    if let Some(t) = state.reconnect_task.take() {
        t.abort();
    }
    if let Some(t) = state.reader_forward_task.take() {
        t.abort();
    }
    state.loco = None;
}

fn start_loco_connection(state: &mut LiveState, delay_secs: u64) {
    let Some(mut sess) = state.session_data.clone() else {
        return;
    };
    disconnect_active(state);
    state.generation += 1;
    let gen = state.generation;

    state.queue.push(json!({
        "event": "connection_state",
        "state": if delay_secs > 0 { "reconnecting" } else { "connecting" },
        "detail": if delay_secs > 0 { format!("{delay_secs}초 후 재연결 중...") } else { "LOCO 서버 연결 중...".into() },
    }));

    let http = state.http.clone();
    let config_dir = state.config_dir.clone();
    let store = Arc::clone(&state.store);
    let tx = state.internal_tx.clone();
    let queue = Arc::clone(&state.queue);

    state.reconnect_task = Some(tokio::spawn(async move {
        if delay_secs > 0 {
            tokio::time::sleep(Duration::from_secs(delay_secs)).await;
        }

        let book = match booking(sess.user_id).await {
            Ok(b) => b,
            Err(e) => {
                let _ = tx.send(InternalEvent::SessionError {
                    generation: gen,
                    fatal_auth: false,
                    message: format!("Booking 실패: {e}"),
                });
                return;
            }
        };

        let chk = match checkin(sess.user_id, &book.checkin_hosts, &book.ports).await {
            Ok(c) => c,
            Err(e) => {
                let _ = tx.send(InternalEvent::SessionError {
                    generation: gen,
                    fatal_auth: false,
                    message: format!("Checkin 실패: {e}"),
                });
                return;
            }
        };

        let (loco, mut push_rx, disc_rx) = match LocoSession::connect(&chk.host, chk.port).await {
            Ok(v) => v,
            Err(e) => {
                let _ = tx.send(InternalEvent::SessionError {
                    generation: gen,
                    fatal_auth: false,
                    message: format!("LOCO TLS 연결 실패: {e}"),
                });
                return;
            }
        };

        let mut login_doc = match loco.login_list(&sess).await {
            Ok(doc) => doc,
            Err(e) if e.to_string().contains("status=-950") => {
                // Single automatic OAuth refresh attempt when access token expired
                if let Ok(true) = refresh_oauth_token(&http, &mut sess).await {
                    let _ = sess.save(&config_dir);
                    match loco.login_list(&sess).await {
                        Ok(d) => d,
                        Err(e2) => {
                            loco.close();
                            let _ = tx.send(InternalEvent::SessionError {
                                generation: gen,
                                fatal_auth: true,
                                message: format!("토큰 갱신 후 로그인 실패: {e2}"),
                            });
                            return;
                        }
                    }
                } else {
                    loco.close();
                    let _ = tx.send(InternalEvent::SessionError {
                        generation: gen,
                        fatal_auth: true,
                        message: "세션이 만료되었습니다. 다시 로그인해 주세요.".into(),
                    });
                    return;
                }
            }
            Err(e) => {
                let msg = e.to_string();
                let fatal_auth = msg.contains("status=-950") || msg.contains("status=-999");
                loco.close();
                let _ = tx.send(InternalEvent::SessionError {
                    generation: gen,
                    fatal_auth,
                    message: format!("LOGINLIST 실패: {e}"),
                });
                return;
            }
        };

        // Persist updated last_token_id & lbk
        if let Some(lt) = bson_i64(&login_doc, &["lastTokenId"]) {
            sess.last_token_id = lt;
        }
        if let Some(lbk) = bson_i64(&login_doc, &["lbk"]) {
            sess.lbk = lbk;
        }
        let _ = sess.save(&config_dir);

        let mut raw_chat_datas: Vec<Document> = login_doc
            .get_array("chatDatas")
            .map(|arr| arr.iter().filter_map(|v| v.as_document().cloned()).collect())
            .unwrap_or_default();

        // Paginate LCHATLIST if LOGINLIST wasn't EOF
        let mut eof = login_doc.get_bool("eof").unwrap_or(true);
        let mut last_token_id = bson_i64(&login_doc, &["lastTokenId"]).unwrap_or(0);
        let mut last_chat_id = bson_i64(&login_doc, &["lastChatId"]).unwrap_or(0);
        let mut pages = 0;
        while !eof && pages < 20 {
            pages += 1;
            match loco.lchat_list(last_token_id, last_chat_id).await {
                Ok(page) => {
                    if let Ok(arr) = page.get_array("chatDatas") {
                        raw_chat_datas.extend(arr.iter().filter_map(|v| v.as_document().cloned()));
                    }
                    eof = page.get_bool("eof").unwrap_or(true);
                    last_token_id = bson_i64(&page, &["lastTokenId"]).unwrap_or(last_token_id);
                    last_chat_id = bson_i64(&page, &["lastChatId"]).unwrap_or(last_chat_id);
                }
                Err(_) => break,
            }
        }
        let _ = &mut login_doc;

        let mut rooms = Vec::new();
        let mut preview_msgs = Vec::new();
        let mut open_link_ids: Vec<(usize, i64)> = Vec::new();
        for cd in &raw_chat_datas {
            let link_id = bson_i64(cd, &["li"]).unwrap_or(0);
            if let Some((room, members, maybe_msg)) = parse_chat_data(cd, sess.user_id, &store) {
                if !members.is_empty() {
                    let _ = store.upsert_room_members(room.chat_id, &members);
                }
                if let Some(m) = maybe_msg {
                    preview_msgs.push(m);
                }
                if room.title.is_empty() && is_open_chat_kind(&room.kind) && link_id > 0 {
                    open_link_ids.push((rooms.len(), link_id));
                }
                rooms.push(room);
            }
        }

        // Resolve OM/OD room titles in at most ONE low-traffic batched INFOLINK request (max 30 ids)
        if !open_link_ids.is_empty() {
            let mut uniq: Vec<i64> = open_link_ids.iter().map(|(_, li)| *li).collect();
            uniq.sort_unstable();
            uniq.dedup();
            uniq.truncate(30);
            if let Ok(link_doc) = loco.info_links(&uniq).await {
                if let Ok(ols) = link_doc.get_array("ols") {
                    let mut by_li: HashMap<i64, String> = HashMap::new();
                    for item in ols {
                        if let Some(d) = item.as_document() {
                            let li = bson_i64(d, &["li"]).unwrap_or(0);
                            let ln = bson_str(d, &["ln"]);
                            if li > 0 && is_valid_room_title(ln) {
                                by_li.insert(li, ln.to_string());
                            }
                        }
                    }
                    for (idx, li) in open_link_ids {
                        if let Some(name) = by_li.get(&li) {
                            rooms[idx].title = name.clone();
                        }
                    }
                }
            }
        }

        let _ = store.upsert_rooms(&rooms);
        let _ = store.upsert_messages(&preview_msgs);

        // Fetch friend list concurrently/sequentially
        if let Ok(friends) = fetch_friends(&http, &sess).await {
            let _ = store.replace_friends(&friends);
            queue.push(json!({
                "event": "friends_updated",
                "friends": friends,
            }));
        }

        let loco_arc = Arc::new(loco);
        // Forward pushes & disconnect notification back into LiveState loop
        let tx_fwd = tx.clone();
        tokio::spawn(async move {
            let mut disc_rx = disc_rx;
            loop {
                tokio::select! {
                    maybe_push = push_rx.recv() => {
                        match maybe_push {
                            Some(pkt) => {
                                if tx_fwd.send(InternalEvent::Push { generation: gen, packet: pkt }).is_err() {
                                    break;
                                }
                            }
                            None => break,
                        }
                    }
                    maybe_reason = &mut disc_rx => {
                        let reason = maybe_reason.unwrap_or_else(|_| "연결 종료됨".into());
                        let _ = tx_fwd.send(InternalEvent::Disconnected { generation: gen, reason });
                        break;
                    }
                }
            }
        });

        let cached_rooms = store.list_rooms().unwrap_or(rooms);
        let _ = tx.send(InternalEvent::SessionConnected {
            generation: gen,
            session_handle: loco_arc,
            rooms: cached_rooms,
        });
    }));
}

async fn handle_internal_event(state: &mut LiveState, ev: InternalEvent) {
    match ev {
        InternalEvent::SessionConnected {
            generation,
            session_handle,
            rooms,
        } => {
            if generation != state.generation {
                return;
            }
            state.loco = Some(session_handle);
            state.queue.push(json!({
                "event": "connection_state",
                "state": "connected",
                "detail": "실시간 연결됨 (TLS 1.3 LOCO)",
            }));
            state.queue.push(json!({
                "event": "rooms_updated",
                "rooms": rooms,
                "total_unread": state.store.total_unread(),
            }));
        }
        InternalEvent::SessionError {
            generation,
            fatal_auth,
            message,
        } => {
            if generation != state.generation {
                return;
            }
            state.loco = None;
            if fatal_auth {
                let _ = SessionData::delete(&state.config_dir);
                state.session_data = None;
                state.queue.push(json!({
                    "event": "auth_state",
                    "state": "logged_out",
                    "user_id": 0,
                    "nickname": "",
                    "email": "",
                    "error": message,
                }));
                state.queue.push(json!({
                    "event": "connection_state",
                    "state": "disconnected",
                    "detail": "인증 만료",
                }));
            } else {
                state.queue.push(json!({
                    "event": "connection_state",
                    "state": "reconnecting",
                    "detail": message,
                }));
                start_loco_connection(state, 5);
            }
        }
        InternalEvent::Disconnected { generation, reason } => {
            if generation != state.generation {
                return;
            }
            state.loco = None;
            state.queue.push(json!({
                "event": "connection_state",
                "state": "reconnecting",
                "detail": reason,
            }));
            start_loco_connection(state, 3);
        }
        InternalEvent::Push { generation, packet } => {
            if generation != state.generation {
                return;
            }
            handle_push_packet(state, packet).await;
        }
        InternalEvent::PasscodeApproved {
            email,
            password,
            device,
        } => {
            state.passcode_cancel_tx = None;
            match auth::login(&state.http, &email, &password, &device).await {
                Ok(LoginOutcome::Success(mut sess)) => {
                    state.pending_creds = None;
                    finish_authenticated_login(state, &mut sess).await;
                }
                Ok(other) => {
                    state.pending_creds = None;
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": format!("등록 승인 후 로그인 실패: {other:?}"),
                    }));
                }
                Err(e) => {
                    state.pending_creds = None;
                    state.queue.push(json!({
                        "event": "auth_state",
                        "state": "logged_out",
                        "user_id": 0,
                        "nickname": "",
                        "email": "",
                        "error": format!("등록 승인 후 로그인 오류: {e}"),
                    }));
                }
            }
        }
        InternalEvent::PasscodeFailed { message } => {
            state.passcode_cancel_tx = None;
            state.queue.push(json!({
                "event": "auth_state",
                "state": "logged_out",
                "user_id": 0,
                "nickname": "",
                "email": "",
                "error": message,
            }));
        }
    }
}

fn is_open_chat_kind(kind: &str) -> bool {
    matches!(kind, "OM" | "OD" | "OpenDirectChat" | "OpenMultiChat")
}

enum ResolvedLog {
    Deleted {
        target_log_id: i64,
        feed_log_id: i64,
        send_at: i64,
    },
    Message(ChatMessage),
}

fn resolve_chatlog_doc(
    log_doc: &Document,
    chat_id: i64,
    my_id: i64,
    author_name: String,
    unread_count: i32,
    config_dir: &Path,
) -> Option<ResolvedLog> {
    let log_id = bson_i64(log_doc, &["logId"])?;
    if log_id <= 0 {
        return None;
    }
    let author_id = bson_i64(log_doc, &["authorId"]).unwrap_or(0);
    let raw_type = bson_i32(log_doc, &["type"]).unwrap_or(1);
    let raw_text = bson_str(log_doc, &["message"]);
    let raw_attachment = bson_str(log_doc, &["attachment"]);
    let send_at = bson_i64(log_doc, &["sendAt"]).unwrap_or(0);

    if is_deleted_type(raw_type) {
        return Some(ResolvedLog::Message(ChatMessage {
            chat_id,
            log_id,
            author_id,
            author_name,
            msg_type: raw_type,
            text: "삭제된 메시지입니다.".to_string(),
            attachment: String::new(),
            local_media_path: String::new(),
            send_at,
            unread_count,
            is_mine: author_id == my_id,
        }));
    }

    if base_msg_type(raw_type) == 0 {
        match parse_feed_message(raw_text) {
            FeedAction::DeleteTarget { target_log_id } => {
                return Some(ResolvedLog::Deleted {
                    target_log_id: if target_log_id > 0 { target_log_id } else { log_id },
                    feed_log_id: log_id,
                    send_at,
                });
            }
            FeedAction::SystemNotice(notice) => {
                return Some(ResolvedLog::Message(ChatMessage {
                    chat_id,
                    log_id,
                    author_id,
                    author_name,
                    msg_type: 0,
                    text: notice,
                    attachment: String::new(),
                    local_media_path: String::new(),
                    send_at,
                    unread_count: 0,
                    is_mine: false,
                }));
            }
        }
    }

    let text = format_display_text(raw_type, raw_text, raw_attachment);
    let mut local_media_path = String::new();
    if matches!(base_msg_type(raw_type), 2 | 27) {
        if let Some((url, ext)) = parse_attachment_media(raw_attachment, base_msg_type(raw_type)) {
            let cached_path = crate::media::cached_media_path(config_dir, &url, &ext);
            if cached_path.exists() {
                local_media_path = cached_path.to_string_lossy().to_string();
            }
        }
    }

    Some(ResolvedLog::Message(ChatMessage {
        chat_id,
        log_id,
        author_id,
        author_name,
        msg_type: raw_type,
        text,
        attachment: raw_attachment.to_string(),
        local_media_path,
        send_at,
        unread_count,
        is_mine: author_id == my_id,
    }))
}

fn compute_outgoing_unread(store: &Store, chat_id: i64, log_id: i64, my_id: i64) -> i32 {
    let room_opt = store.get_room(chat_id).ok().flatten();
    let kind = room_opt
        .as_ref()
        .map(|r| r.kind.as_str())
        .unwrap_or("DirectChat");
    let member_count = room_opt.as_ref().map(|r| r.member_count).unwrap_or(2);
    if kind == "MemoChat" || member_count <= 1 || member_count >= 100 {
        return 0;
    }
    let wm_map = store.room_watermark_map(chat_id);
    if wm_map.is_empty() {
        (member_count - 1).max(0)
    } else {
        compute_unread_for_message(log_id, my_id, my_id, member_count, kind, log_id, &wm_map)
    }
}

fn parse_members_array(arr: &[bson::Bson]) -> Vec<MemberInfo> {
    let mut parsed = Vec::with_capacity(arr.len());
    for v in arr {
        if let Some(d) = v.as_document() {
            let uid = bson_i64(d, &["userId"]).unwrap_or(0);
            let nick = bson_str(d, &["friendNickName", "nickName", "nickname"]).to_string();
            let img = bson_str(d, &["profileImageUrl", "pi", "originalProfileImageUrl", "fullProfileImageUrl"]).to_string();
            if uid > 0 && !nick.is_empty() {
                parsed.push(MemberInfo {
                    user_id: uid,
                    nickname: nick,
                    profile_image_url: img,
                });
            }
        }
    }
    parsed
}

fn bson_array_i64(v: &bson::Bson) -> i64 {
    match v {
        bson::Bson::Int64(n) => *n,
        bson::Bson::Int32(n) => *n as i64,
        _ => 0,
    }
}

fn emit_deleted_event(
    store: &Store,
    queue: &EventQueue,
    chat_id: i64,
    target_log_id: i64,
    feed_log_id: i64,
    send_at: i64,
) {
    let _ = store.mark_message_deleted(chat_id, target_log_id);
    if let Ok(Some(mut room)) = store.get_room(chat_id) {
        if target_log_id >= room.last_log_id || feed_log_id >= room.last_log_id {
            room.last_message = "삭제된 메시지입니다.".to_string();
            if feed_log_id > room.last_log_id {
                room.last_log_id = feed_log_id;
            }
            if send_at > room.last_send_at {
                room.last_send_at = send_at;
            }
            let _ = store.upsert_rooms(std::slice::from_ref(&room));
        }
        queue.push(json!({
            "event": "message_deleted",
            "chat_id": chat_id,
            "log_id": target_log_id,
            "room_preview": room,
            "total_unread": store.total_unread(),
        }));
    }
}

fn extract_title_from_chat_info(ci: &Document, my_user_id: i64) -> String {
    // Only use chatMetas with type == 3 (Title)! Other types (Notice=1, Profile=4, etc.) hold raw JSON.
    if let Ok(arr) = ci.get_array("chatMetas") {
        for v in arr {
            if let Some(d) = v.as_document() {
                if bson_i32(d, &["type"]) == Some(3) {
                    let content = bson_str(d, &["content"]).trim();
                    if is_valid_room_title(content) {
                        return content.to_string();
                    }
                }
            }
        }
    }

    if let Ok(name) = ci.get_str("name") {
        if is_valid_room_title(name) {
            return name.trim().to_string();
        }
    }

    if let Ok(disp) = ci.get_array("displayMembers") {
        let mut names = Vec::new();
        for v in disp {
            if let Some(d) = v.as_document() {
                let uid = bson_i64(d, &["userId"]).unwrap_or(0);
                if uid == my_user_id && disp.len() > 1 {
                    continue;
                }
                let nick = bson_str(d, &["friendNickName", "nickName", "nickname"]).trim();
                if is_valid_room_title(nick) {
                    names.push(nick.to_string());
                }
            }
        }
        if !names.is_empty() {
            return names.join(", ");
        }
    }

    String::new()
}

async fn handle_push_packet(state: &mut LiveState, pkt: PushPacket) {
    let my_id = state.session_data.as_ref().map(|s| s.user_id).unwrap_or(0);
    match pkt.method.as_str() {
        "MSG" => {
            let log_doc = pkt.body.get_document("chatLog").unwrap_or(&pkt.body);
            let chat_id = bson_i64(log_doc, &["chatId"])
                .or_else(|| bson_i64(&pkt.body, &["chatId"]))
                .unwrap_or(0);
            let log_id = bson_i64(log_doc, &["logId"])
                .or_else(|| bson_i64(&pkt.body, &["logId"]))
                .unwrap_or(0);
            if chat_id <= 0 || log_id <= 0 {
                return;
            }
            let author_id = bson_i64(log_doc, &["authorId"]).unwrap_or(0);
            let mut author_name = pkt
                .body
                .get_str("authorNickname")
                .or_else(|_| log_doc.get_str("authorNickname"))
                .unwrap_or("")
                .to_string();
            if author_name.is_empty() {
                if author_id == my_id {
                    author_name = state
                        .session_data
                        .as_ref()
                        .map(|s| s.nickname.clone())
                        .unwrap_or_else(|| "나".into());
                } else {
                    author_name = state
                        .store
                        .lookup_member_name(chat_id, author_id)
                        .unwrap_or_else(|| author_id.to_string());
                }
            }

            let is_mine = author_id == my_id;
            if author_id > 0 {
                let _ = state.store.upsert_room_watermark(chat_id, author_id, log_id);
            }
            let room_opt = state.store.get_room(chat_id).ok().flatten();
            let member_count = room_opt.as_ref().map(|r| r.member_count).unwrap_or(2);
            let kind = room_opt
                .as_ref()
                .map(|r| r.kind.as_str())
                .unwrap_or("DirectChat");
            let last_seen = room_opt
                .as_ref()
                .map(|r| r.last_seen_log_id)
                .unwrap_or(0);
            let wm_map = state.store.room_watermark_map(chat_id);
            let unread_for_msg = if kind == "MemoChat" || member_count <= 1 || member_count >= 100 {
                0
            } else if !wm_map.is_empty() {
                compute_unread_for_message(
                    log_id,
                    author_id,
                    my_id,
                    member_count,
                    kind,
                    last_seen,
                    &wm_map,
                )
            } else if is_mine {
                (member_count - 1).max(0)
            } else {
                (member_count - 2).max(0)
            };

            let Some(resolved) = resolve_chatlog_doc(
                log_doc,
                chat_id,
                my_id,
                author_name,
                unread_for_msg,
                &state.config_dir,
            ) else {
                return;
            };

            match resolved {
                ResolvedLog::Deleted {
                    target_log_id,
                    feed_log_id,
                    send_at,
                } => {
                    emit_deleted_event(
                        &state.store,
                        &state.queue,
                        chat_id,
                        target_log_id,
                        feed_log_id,
                        send_at,
                    );
                }
                ResolvedLog::Message(mut msg) => {
                    if msg.send_at <= 0 {
                        msg.send_at = now_unix();
                    }
                    let _ = state.store.upsert_messages(std::slice::from_ref(&msg));

                    let mut room = room_opt.unwrap_or(RoomSummary {
                        chat_id,
                        title: if is_mine { String::new() } else { msg.author_name.clone() },
                        kind: "DirectChat".into(),
                        member_count: 2,
                        unread_count: 0,
                        last_message: String::new(),
                        last_log_id: 0,
                        last_seen_log_id: 0,
                        last_send_at: msg.send_at,
                    });
                    room.last_message =
                        format_message_preview(msg.msg_type, &msg.text, &msg.attachment);
                    room.last_log_id = room.last_log_id.max(msg.log_id);
                    room.last_send_at = room.last_send_at.max(msg.send_at);
                    if !is_mine && base_msg_type(msg.msg_type) != 0 {
                        room.unread_count += 1;
                    }
                    let _ = state.store.upsert_rooms(std::slice::from_ref(&room));

                    state.queue.push(json!({
                        "event": "new_message",
                        "chat_id": chat_id,
                        "message": msg,
                        "room_preview": room,
                        "total_unread": state.store.total_unread(),
                    }));

                    if matches!(base_msg_type(msg.msg_type), 2 | 27) && !is_deleted_type(msg.msg_type) {
                        if let (Some(sess), Some((url, ext))) = (
                            state.session_data.clone(),
                            parse_attachment_media(&msg.attachment, base_msg_type(msg.msg_type)),
                        ) {
                            let http = state.http.clone();
                            let dir = state.config_dir.clone();
                            let store = Arc::clone(&state.store);
                            let queue = Arc::clone(&state.queue);
                            let mid = msg.log_id;
                            tokio::spawn(async move {
                                if let Ok(local) =
                                    download_media_cached(&http, &sess, &dir, &url, &ext).await
                                {
                                    let s = local.to_string_lossy().to_string();
                                    let _ = store.update_message_media_path(chat_id, mid, &s);
                                    queue.push(json!({
                                        "event": "media_ready",
                                        "chat_id": chat_id,
                                        "log_id": mid,
                                        "local_path": s,
                                    }));
                                }
                            });
                        }
                    }
                }
            }
        }
        "SYNCDLMSG" => {
            let log_doc = pkt.body.get_document("chatLog").unwrap_or(&pkt.body);
            let chat_id = bson_i64(log_doc, &["chatId"])
                .or_else(|| bson_i64(&pkt.body, &["chatId"]))
                .unwrap_or(0);
            let feed_log_id = bson_i64(log_doc, &["logId"])
                .or_else(|| bson_i64(&pkt.body, &["logId"]))
                .unwrap_or(0);
            let mut target_log_id = feed_log_id;
            let msg_body = bson_str(log_doc, &["message"]);
            if let FeedAction::DeleteTarget { target_log_id: tid } = parse_feed_message(msg_body) {
                if tid > 0 {
                    target_log_id = tid;
                }
            }
            if chat_id > 0 && target_log_id > 0 {
                let send_at = bson_i64(log_doc, &["sendAt"]).unwrap_or_else(now_unix);
                emit_deleted_event(
                    &state.store,
                    &state.queue,
                    chat_id,
                    target_log_id,
                    feed_log_id,
                    send_at,
                );
            }
        }
        "DECUNREAD" => {
            let chat_id = bson_i64(&pkt.body, &["chatId"]).unwrap_or(0);
            let user_id = bson_i64(&pkt.body, &["userId"]).unwrap_or(0);
            let watermark = bson_i64(&pkt.body, &["watermark"]).unwrap_or(0);
            if chat_id > 0 && watermark > 0 {
                if user_id > 0 {
                    let _ = state.store.upsert_room_watermark(chat_id, user_id, watermark);
                }
                if user_id == my_id && my_id > 0 {
                    let _ = state.store.mark_room_read(chat_id, watermark);
                    if let Ok(rooms) = state.store.list_rooms() {
                        state.queue.push(json!({
                            "event": "rooms_updated",
                            "rooms": rooms,
                            "total_unread": state.store.total_unread(),
                        }));
                    }
                }
                let (msgs, watermarks) = state
                    .store
                    .recompute_room_unread_counts(chat_id, my_id, 200)
                    .unwrap_or_default();
                state.queue.push(json!({
                    "event": "read_receipt",
                    "chat_id": chat_id,
                    "user_id": user_id,
                    "watermark": watermark,
                    "messages": msgs,
                    "watermarks": watermarks,
                }));
            }
        }
        "FEED" => {
            let log_doc = pkt.body.get_document("chatLog").unwrap_or(&pkt.body);
            let chat_id = bson_i64(log_doc, &["chatId"])
                .or_else(|| bson_i64(&pkt.body, &["c", "chatId"]))
                .unwrap_or(0);
            if chat_id <= 0 {
                return;
            }
            let author_id = bson_i64(log_doc, &["authorId"]).unwrap_or(0);
            let author_name = state
                .store
                .lookup_member_name(chat_id, author_id)
                .unwrap_or_else(|| author_id.to_string());
            match resolve_chatlog_doc(log_doc, chat_id, my_id, author_name, 0, &state.config_dir) {
                Some(ResolvedLog::Deleted {
                    target_log_id,
                    feed_log_id,
                    send_at,
                }) => {
                    emit_deleted_event(
                        &state.store,
                        &state.queue,
                        chat_id,
                        target_log_id,
                        feed_log_id,
                        send_at,
                    );
                }
                Some(ResolvedLog::Message(mut msg)) => {
                    if msg.send_at <= 0 {
                        msg.send_at = now_unix();
                    }
                    let _ = state.store.upsert_messages(std::slice::from_ref(&msg));
                    if let Ok(Some(mut room)) = state.store.get_room(chat_id) {
                        room.last_message =
                            format_message_preview(msg.msg_type, &msg.text, &msg.attachment);
                        room.last_log_id = room.last_log_id.max(msg.log_id);
                        room.last_send_at = room.last_send_at.max(msg.send_at);
                        let _ = state.store.upsert_rooms(std::slice::from_ref(&room));
                        state.queue.push(json!({
                            "event": "new_message",
                            "chat_id": chat_id,
                            "message": msg,
                            "room_preview": room,
                            "total_unread": state.store.total_unread(),
                        }));
                    }
                }
                None => {}
            }
        }
        "NEWMEM" | "DELMEM" => {
            let log_doc = pkt.body.get_document("chatLog").unwrap_or(&pkt.body);
            let chat_id = bson_i64(log_doc, &["chatId"])
                .or_else(|| bson_i64(&pkt.body, &["c", "chatId"]))
                .unwrap_or(0);
            if chat_id <= 0 {
                return;
            }
            let raw_body = bson_str(log_doc, &["message"]);
            if let Ok(val) = serde_json::from_str::<Value>(raw_body) {
                if pkt.method == "NEWMEM" {
                    if let Some(arr) = val.get("members").and_then(Value::as_array) {
                        let mut added = Vec::new();
                        for m in arr {
                            let uid = m.get("userId").and_then(Value::as_i64).unwrap_or(0);
                            let nick = m
                                .get("nickName")
                                .or_else(|| m.get("nickname"))
                                .and_then(Value::as_str)
                                .unwrap_or("")
                                .to_string();
                            let pi = m
                                .get("profileImageUrl")
                                .and_then(Value::as_str)
                                .unwrap_or("")
                                .to_string();
                            if uid > 0 && !nick.is_empty() {
                                added.push(MemberInfo {
                                    user_id: uid,
                                    nickname: nick,
                                    profile_image_url: pi,
                                });
                            }
                        }
                        if !added.is_empty() {
                            let delta = added.len() as i32;
                            let _ = state.store.upsert_room_members(chat_id, &added);
                            if let Ok(Some(mut room)) = state.store.get_room(chat_id) {
                                room.member_count = (room.member_count + delta).max(2);
                                let _ = state.store.upsert_rooms(std::slice::from_ref(&room));
                            }
                        }
                    }
                } else {
                    let uid = val
                        .get("member")
                        .or_else(|| val.get("kicked"))
                        .and_then(|m| m.get("userId"))
                        .and_then(Value::as_i64)
                        .unwrap_or(0);
                    if uid > 0 {
                        let _ = state.store.remove_room_member(chat_id, uid);
                        if let Ok(Some(mut room)) = state.store.get_room(chat_id) {
                            room.member_count = (room.member_count - 1).max(1);
                            let _ = state.store.upsert_rooms(std::slice::from_ref(&room));
                        }
                        if let Ok((msgs, watermarks)) =
                            state.store.recompute_room_unread_counts(chat_id, my_id, 200)
                        {
                            state.queue.push(json!({
                                "event": "read_receipt",
                                "chat_id": chat_id,
                                "user_id": uid,
                                "watermark": 0,
                                "messages": msgs,
                                "watermarks": watermarks,
                            }));
                        }
                    }
                }
            }

            let author_id = bson_i64(log_doc, &["authorId"]).unwrap_or(0);
            let author_name = state
                .store
                .lookup_member_name(chat_id, author_id)
                .unwrap_or_else(|| author_id.to_string());
            if let Some(ResolvedLog::Message(mut msg)) =
                resolve_chatlog_doc(log_doc, chat_id, my_id, author_name, 0, &state.config_dir)
            {
                if msg.send_at <= 0 {
                    msg.send_at = now_unix();
                }
                let _ = state.store.upsert_messages(std::slice::from_ref(&msg));
                if let Ok(Some(mut room)) = state.store.get_room(chat_id) {
                    room.last_message =
                        format_message_preview(msg.msg_type, &msg.text, &msg.attachment);
                    room.last_log_id = room.last_log_id.max(msg.log_id);
                    room.last_send_at = room.last_send_at.max(msg.send_at);
                    let _ = state.store.upsert_rooms(std::slice::from_ref(&room));
                    let members = state.store.list_room_members(chat_id).unwrap_or_default();
                    state.queue.push(json!({
                        "event": "room_updated",
                        "chat_id": chat_id,
                        "room": room,
                        "members": members,
                    }));
                    state.queue.push(json!({
                        "event": "new_message",
                        "chat_id": chat_id,
                        "message": msg,
                        "room_preview": room,
                        "total_unread": state.store.total_unread(),
                    }));
                }
            }
            if let Ok(rooms) = state.store.list_rooms() {
                state.queue.push(json!({
                    "event": "rooms_updated",
                    "rooms": rooms,
                    "total_unread": state.store.total_unread(),
                }));
            }
        }
        "CHGMETA" => {
            let chat_id = bson_i64(&pkt.body, &["chatId", "c"]).unwrap_or(0);
            if chat_id <= 0 {
                return;
            }
            if let Ok(meta) = pkt.body.get_document("meta") {
                if bson_i32(meta, &["type"]) == Some(3) {
                    let content = bson_str(meta, &["content"]).trim();
                    if is_valid_room_title(content) {
                        if let Ok(Some(mut room)) = state.store.get_room(chat_id) {
                            room.title = content.to_string();
                            let _ = state.store.upsert_rooms(std::slice::from_ref(&room));
                            let members = state.store.list_room_members(chat_id).unwrap_or_default();
                            state.queue.push(json!({
                                "event": "room_updated",
                                "chat_id": chat_id,
                                "room": room,
                                "members": members,
                            }));
                        }
                        if let Ok(rooms) = state.store.list_rooms() {
                            state.queue.push(json!({
                                "event": "rooms_updated",
                                "rooms": rooms,
                                "total_unread": state.store.total_unread(),
                            }));
                        }
                    }
                }
            }
        }
        "LEFT" => {
            let chat_id = bson_i64(&pkt.body, &["chatId", "c"]).unwrap_or(0);
            if chat_id > 0 {
                let _ = state.store.delete_room(chat_id);
                state.queue.push(json!({
                    "event": "room_left",
                    "chat_id": chat_id,
                }));
                if let Ok(rooms) = state.store.list_rooms() {
                    state.queue.push(json!({
                        "event": "rooms_updated",
                        "rooms": rooms,
                        "total_unread": state.store.total_unread(),
                    }));
                }
            }
        }
        "KICKOUT" => {
            let reason = bson_i32(&pkt.body, &["reason"]).unwrap_or(-1);
            disconnect_active(state);
            let detail = match reason {
                0 => "다른 기기에서 로그인되어 연결이 종료되었습니다.",
                1 => "계정이 삭제되었습니다.",
                _ => "서버에 의해 연결이 종료되었습니다.",
            };
            state.queue.push(json!({
                "event": "connection_state",
                "state": "disconnected",
                "detail": detail,
            }));
            state.queue.push(json!({
                "event": "toast",
                "level": "error",
                "message": detail,
            }));
        }
        "CHANGESVR" => {
            start_loco_connection(state, 1);
        }
        _ => {}
    }
}

async fn open_room_flow(state: &mut LiveState, chat_id: i64) {
    let cached_room = state.store.get_room(chat_id).ok().flatten().unwrap_or(RoomSummary {
        chat_id,
        title: String::new(),
        kind: "DirectChat".into(),
        member_count: 2,
        unread_count: 0,
        last_message: String::new(),
        last_log_id: 0,
        last_seen_log_id: 0,
        last_send_at: now_unix(),
    });
    let cached_members = state.store.list_room_members(chat_id).unwrap_or_default();
    let cached_watermarks = state.store.list_room_watermarks(chat_id).unwrap_or_default();
    let cached_msgs = state.store.get_recent_messages(chat_id, 80).unwrap_or_default();
    let has_more_cached = cached_msgs
        .first()
        .is_some_and(|m| state.store.count_older_than(chat_id, m.log_id));

    state.queue.push(json!({
        "event": "room_opened",
        "room": cached_room,
        "members": cached_members,
        "watermarks": cached_watermarks,
        "messages": cached_msgs,
        "has_more": has_more_cached,
    }));

    let Some(loco) = state.loco.clone() else { return; };
    let Some(sess) = state.session_data.clone() else { return; };
    let store = Arc::clone(&state.store);
    let queue = Arc::clone(&state.queue);
    let http = state.http.clone();
    let config_dir = state.config_dir.clone();

    tokio::spawn(async move {
        let mut room = store.get_room(chat_id).ok().flatten().unwrap_or(cached_room);
        let mut members = store.list_room_members(chat_id).unwrap_or_default();

        // Fetch CHATINFO (+ INFOLINK for open chats) lazily only when user opens this room
        if let Ok(info_doc) = loco.chat_info(chat_id).await {
            if let Ok(ci) = info_doc.get_document("chatInfo") {
                let kind = bson_str(ci, &["type"]).to_string();
                if !kind.is_empty() {
                    room.kind = kind;
                }
                if let Some(mc) = bson_i32(ci, &["activeMembersCount"]) {
                    room.member_count = mc;
                }
                let mut resolved_title = extract_title_from_chat_info(ci, sess.user_id);

                if (!is_valid_room_title(&resolved_title) || room.kind == "OM") && is_open_chat_kind(&room.kind) {
                    if let Some(li) = bson_i64(ci, &["li"]) {
                        if let Ok(link_doc) = loco.info_links(&[li]).await {
                            if let Some(ln) = link_doc
                                .get_array("ols")
                                .ok()
                                .and_then(|a| a.first())
                                .and_then(|v| v.as_document())
                                .and_then(|d| d.get_str("ln").ok())
                            {
                                if is_valid_room_title(ln) && (room.kind == "OM" || !is_valid_room_title(&resolved_title)) {
                                    resolved_title = ln.trim().to_string();
                                }
                            }
                        }
                    }
                }
                if is_valid_room_title(&resolved_title) {
                    room.title = resolved_title;
                }
            }
        }

        if let Ok(mem_doc) = loco.get_members(chat_id).await {
            if let Ok(arr) = mem_doc.get_array("members") {
                let parsed = parse_members_array(arr);
                if !parsed.is_empty() {
                    let _ = store.upsert_room_members(chat_id, &parsed);
                    members = parsed;
                    if !is_valid_room_title(&room.title) {
                        let names: Vec<String> = members
                            .iter()
                            .filter(|m| m.user_id != sess.user_id || members.len() == 1)
                            .take(4)
                            .map(|m| m.nickname.clone())
                            .collect();
                        if !names.is_empty() {
                            room.title = names.join(", ");
                        }
                    }
                }
            }
        }

        let mut last_log_id = room.last_log_id;
        if let Ok(on_doc) = loco.chat_on_room(chat_id).await {
            if let Some(l) = bson_i64(&on_doc, &["l"]) {
                last_log_id = last_log_id.max(l);
            }
            if members.is_empty() {
                if let Ok(m_arr) = on_doc.get_array("m") {
                    let parsed = parse_members_array(m_arr);
                    if !parsed.is_empty() {
                        let _ = store.upsert_room_members(chat_id, &parsed);
                        members = parsed;
                    }
                }
            }
            if let (Ok(a_arr), Ok(w_arr)) = (on_doc.get_array("a"), on_doc.get_array("w")) {
                let mut wms = Vec::with_capacity(a_arr.len().min(w_arr.len()));
                for (ub, wb) in a_arr.iter().zip(w_arr.iter()) {
                    let uid = bson_array_i64(ub);
                    let wm = bson_array_i64(wb);
                    if uid > 0 {
                        wms.push(WatermarkInfo {
                            user_id: uid,
                            watermark: wm,
                        });
                    }
                }
                if !wms.is_empty() {
                    let _ = store.replace_room_watermarks(chat_id, &wms);
                }
            } else {
                let keys: Vec<&str> = on_doc.keys().map(|k| k.as_str()).collect();
                eprintln!(
                    "[cutefish-kakao] CHATONROOM chat_id={chat_id} missing a/w arrays, keys={keys:?}"
                );
            }
            if sess.user_id > 0 && room.last_seen_log_id > 0 {
                let _ = store.upsert_room_watermark(chat_id, sess.user_id, room.last_seen_log_id);
            }
        }

        let mut member_map: HashMap<i64, String> = members
            .iter()
            .map(|m| (m.user_id, m.nickname.clone()))
            .collect();
        member_map.insert(sess.user_id, sess.nickname.clone());

        // Conservative rate-limited SYNCMSG (open chats stricter to avoid abuse heuristics)
        let (max_batches, delay_ms) = if is_open_chat_kind(&room.kind) {
            (3, 500_u64)
        } else {
            (10, 200_u64)
        };

        let mut cur = store.max_log_id(chat_id);
        if last_log_id > cur {
            let mut batches = 0;
            let mut collected = Vec::new();
            while batches < max_batches {
                batches += 1;
                let Ok(sync_doc) = loco.sync_messages(chat_id, cur, last_log_id).await else {
                    break;
                };
                let is_ok = sync_doc.get_bool("isOK").unwrap_or(true);
                let logs = sync_doc
                    .get_array("chatLogs")
                    .map(|a| a.to_vec())
                    .unwrap_or_default();
                if logs.is_empty() {
                    break;
                }
                let mut max_seen = cur;
                for v in logs {
                    let Some(d) = v.as_document() else { continue; };
                    let lid = bson_i64(d, &["logId"]).unwrap_or(0);
                    if lid > max_seen {
                        max_seen = lid;
                    }
                    let author_id = bson_i64(d, &["authorId"]).unwrap_or(0);
                    let nick = bson_str(d, &["authorNickname"]).to_string();
                    let author_name = if !nick.is_empty() {
                        nick
                    } else {
                        member_map
                            .get(&author_id)
                            .cloned()
                            .unwrap_or_else(|| author_id.to_string())
                    };
                    match resolve_chatlog_doc(d, chat_id, sess.user_id, author_name, -1, &config_dir) {
                        Some(ResolvedLog::Deleted { target_log_id, .. }) => {
                            let _ = store.mark_message_deleted(chat_id, target_log_id);
                        }
                        Some(ResolvedLog::Message(m)) => {
                            collected.push(m);
                        }
                        None => {}
                    }
                }
                if is_ok || max_seen <= cur {
                    break;
                }
                cur = max_seen;
                tokio::time::sleep(Duration::from_millis(delay_ms)).await;
            }

            if !collected.is_empty() {
                if let Some(last) = collected.last() {
                    room.last_message = format_message_preview(last.msg_type, &last.text, &last.attachment);
                    room.last_log_id = room.last_log_id.max(last.log_id);
                    room.last_send_at = room.last_send_at.max(last.send_at);
                }
                let _ = store.upsert_messages(&collected);
                for m in collected.iter().rev().take(8) {
                    if matches!(base_msg_type(m.msg_type), 2 | 27)
                        && !is_deleted_type(m.msg_type)
                        && m.local_media_path.is_empty()
                    {
                        if let Some((url, ext)) =
                            parse_attachment_media(&m.attachment, base_msg_type(m.msg_type))
                        {
                            let h = http.clone();
                            let s = sess.clone();
                            let d = config_dir.clone();
                            let st = Arc::clone(&store);
                            let q = Arc::clone(&queue);
                            let mid = m.log_id;
                            tokio::spawn(async move {
                                if let Ok(p) = download_media_cached(&h, &s, &d, &url, &ext).await {
                                    let ps = p.to_string_lossy().to_string();
                                    let _ = st.update_message_media_path(chat_id, mid, &ps);
                                    q.push(json!({
                                        "event": "media_ready",
                                        "chat_id": chat_id,
                                        "log_id": mid,
                                        "local_path": ps,
                                    }));
                                }
                            });
                        }
                    }
                }
            }
        }

        let _ = store.upsert_rooms(std::slice::from_ref(&room));
        let (_, watermarks) = store
            .recompute_room_unread_counts(chat_id, sess.user_id, 200)
            .unwrap_or_default();
        let recent = store.get_recent_messages(chat_id, 80).unwrap_or_default();
        let has_more = recent
            .first()
            .is_some_and(|m| store.count_older_than(chat_id, m.log_id));
        queue.push(json!({
            "event": "room_opened",
            "room": room,
            "members": members,
            "watermarks": watermarks,
            "messages": recent,
            "has_more": has_more,
        }));
    });
}

fn parse_chat_data(
    cd: &Document,
    my_user_id: i64,
    store: &Store,
) -> Option<(RoomSummary, Vec<MemberInfo>, Option<ChatMessage>)> {
    let chat_id = bson_i64(cd, &["c", "chatId"])?;
    if chat_id <= 0 {
        return None;
    }
    let kind = bson_str(cd, &["t", "type"]).to_string();
    let last_log_id = bson_i64(cd, &["s", "lastLogId"]).unwrap_or(0);
    let last_seen_log_id = bson_i64(cd, &["ll", "lastSeenLogId"]).unwrap_or(0);
    let explicit_unread = bson_i64(cd, &["n", "unreadCount"]).unwrap_or(0);
    let unread_count = if explicit_unread > 0 {
        explicit_unread
    } else if last_log_id > last_seen_log_id && last_log_id > 0 {
        1
    } else {
        0
    };
    let member_count = bson_i32(cd, &["a", "activeMembersCount"]).unwrap_or(2);

    let mut members = Vec::new();
    let mut member_nicks = Vec::new();
    if let (Ok(ids), Ok(kicks)) = (cd.get_array("i"), cd.get_array("k")) {
        for (uid_b, nick_b) in ids.iter().zip(kicks.iter()) {
            let uid = match uid_b {
                bson::Bson::Int64(n) => *n,
                bson::Bson::Int32(n) => *n as i64,
                _ => 0,
            };
            let nick = nick_b.as_str().unwrap_or("").trim().to_string();
            if !nick.is_empty() && uid != my_user_id {
                member_nicks.push(nick.clone());
            }
            if uid > 0 && !nick.is_empty() {
                members.push(MemberInfo {
                    user_id: uid,
                    nickname: nick,
                    profile_image_url: String::new(),
                });
            }
        }
    } else if let Ok(kicks) = cd.get_array("k") {
        for nick_b in kicks {
            if let Some(s) = nick_b.as_str() {
                let t = s.trim();
                if !t.is_empty() {
                    member_nicks.push(t.to_string());
                }
            }
        }
    }

    let mut title = String::new();
    if let Ok(m_name) = cd.get_document("m").and_then(|m| m.get_str("name")) {
        if is_valid_room_title(m_name) {
            title = m_name.trim().to_string();
        }
    }
    if title.is_empty() {
        if let Ok(ci_name) = cd.get_document("chatInfo").and_then(|ci| ci.get_str("name")) {
            if is_valid_room_title(ci_name) {
                title = ci_name.trim().to_string();
            }
        }
    }
    if title.is_empty() && !member_nicks.is_empty() {
        title = member_nicks.join(", ");
    }
    if title.is_empty() && kind == "MemoChat" {
        title = "나와의 채팅".to_string();
    }

    let mut last_message = String::new();
    let mut last_send_at = 0_i64;
    let mut last_msg_struct = None;
    let log_doc_opt = cd
        .get_document("l")
        .ok()
        .or_else(|| cd.get_document("chatLog").ok());
    if let Some(ld) = log_doc_opt {
        let lid = bson_i64(ld, &["logId"]).unwrap_or(last_log_id);
        let author_id = bson_i64(ld, &["authorId"]).unwrap_or(0);
        let raw_type = bson_i32(ld, &["type"]).unwrap_or(1);
        let raw_msg = bson_str(ld, &["message"]);
        let raw_att = bson_str(ld, &["attachment"]);
        let send_at = bson_i64(ld, &["sendAt"]).unwrap_or(0);
        last_message = format_message_preview(raw_type, raw_msg, raw_att);
        last_send_at = send_at;

        if lid > 0 {
            let author_name = members
                .iter()
                .find(|m| m.user_id == author_id)
                .map(|m| m.nickname.clone())
                .unwrap_or_else(|| {
                    if author_id == my_user_id {
                        "나".to_string()
                    } else {
                        author_id.to_string()
                    }
                });

            if base_msg_type(raw_type) == 0 {
                match parse_feed_message(raw_msg) {
                    FeedAction::DeleteTarget { target_log_id } => {
                        let tgt = if target_log_id > 0 { target_log_id } else { lid };
                        let _ = store.mark_message_deleted(chat_id, tgt);
                    }
                    FeedAction::SystemNotice(notice) => {
                        last_msg_struct = Some(ChatMessage {
                            chat_id,
                            log_id: lid,
                            author_id,
                            author_name,
                            msg_type: 0,
                            text: notice,
                            attachment: String::new(),
                            local_media_path: String::new(),
                            send_at,
                            unread_count: 0,
                            is_mine: false,
                        });
                    }
                }
            } else {
                let text = format_display_text(raw_type, raw_msg, raw_att);
                let deleted = is_deleted_type(raw_type);
                last_msg_struct = Some(ChatMessage {
                    chat_id,
                    log_id: lid,
                    author_id,
                    author_name,
                    msg_type: raw_type,
                    text,
                    attachment: if deleted { String::new() } else { raw_att.to_string() },
                    local_media_path: String::new(),
                    send_at,
                    unread_count: -1,
                    is_mine: author_id == my_user_id,
                });
            }
        }
    }

    Some((
        RoomSummary {
            chat_id,
            title,
            kind,
            member_count,
            unread_count,
            last_message,
            last_log_id,
            last_seen_log_id,
            last_send_at,
        },
        members,
        last_msg_struct,
    ))
}

fn now_unix() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs() as i64
}
