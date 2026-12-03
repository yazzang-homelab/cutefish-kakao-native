use std::collections::{HashMap, HashSet};
use std::fs::{self, File, OpenOptions};
use std::io::ErrorKind;
use std::os::unix::fs::PermissionsExt;
use std::os::unix::io::AsRawFd;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, RwLock};

use anyhow::{anyhow, Context, Result};
use serde::Deserialize;
use serde_json::{json, Value};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{broadcast, mpsc, watch};

use crate::engine::{CoreCommand, EngineHandle};
use crate::models::{RoomSummary, CHAT_TYPE_DELETED_MASK};

const MAX_RECENT_MESSAGES_PER_ROOM: usize = 200;
const IPC_PROTOCOL_VERSION: u32 = 1;

pub fn default_socket_path() -> PathBuf {
    if let Some(dir) = std::env::var_os("XDG_RUNTIME_DIR").filter(|s| !s.is_empty()) {
        return PathBuf::from(dir).join("cutefish-kakao.sock");
    }
    let uid = unsafe { libc::geteuid() };
    std::env::temp_dir().join(format!("cutefish-kakao-{uid}.sock"))
}

pub struct ConfigDirLock {
    _file: File,
    _path: PathBuf,
}

pub fn acquire_config_lock(config_dir: &Path) -> Result<ConfigDirLock> {
    fs::create_dir_all(config_dir)
        .with_context(|| format!("failed to create config dir {}", config_dir.display()))?;
    let lock_path = config_dir.join("cutefish-kakaod.lock");
    let file = OpenOptions::new()
        .create(true)
        .read(true)
        .write(true)
        .open(&lock_path)
        .with_context(|| format!("failed to open lock file {}", lock_path.display()))?;

    let rc = unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) };
    if rc != 0 {
        let err = std::io::Error::last_os_error();
        return Err(anyhow!(
            "another cutefish-kakaod already holds lock {} ({err})",
            lock_path.display()
        ));
    }

    Ok(ConfigDirLock {
        _file: file,
        _path: lock_path,
    })
}

pub struct SocketGuard {
    path: PathBuf,
}

impl Drop for SocketGuard {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.path);
    }
}

pub async fn bind_unix_socket(socket_path: &Path) -> Result<(UnixListener, SocketGuard)> {
    if let Some(parent) = socket_path.parent() {
        fs::create_dir_all(parent)
            .with_context(|| format!("failed to create socket dir {}", parent.display()))?;
    }

    if fs::symlink_metadata(socket_path).is_ok() {
        match UnixStream::connect(socket_path).await {
            Ok(_) => {
                return Err(anyhow!(
                    "another cutefish-kakaod is already listening on {}",
                    socket_path.display()
                ));
            }
            Err(e) if e.kind() == ErrorKind::ConnectionRefused => {
                fs::remove_file(socket_path).with_context(|| {
                    format!("failed removing stale socket {}", socket_path.display())
                })?;
            }
            Err(e) if e.kind() == ErrorKind::NotFound => {}
            Err(e) => {
                return Err(anyhow!(
                    "existing path {} is not a stale socket ({e})",
                    socket_path.display()
                ));
            }
        }
    }

    let listener = UnixListener::bind(socket_path)
        .with_context(|| format!("failed to bind unix socket {}", socket_path.display()))?;
    fs::set_permissions(socket_path, fs::Permissions::from_mode(0o600))
        .with_context(|| format!("failed setting 0600 permissions on {}", socket_path.display()))?;

    let guard = SocketGuard {
        path: socket_path.to_path_buf(),
    };
    Ok((listener, guard))
}

#[derive(Default)]
pub struct DaemonSnapshot {
    pub auth_state: Option<Value>,
    pub connection_state: Option<Value>,
    pub friends_updated: Option<Value>,
    pub rooms: HashMap<i64, RoomSummary>,
    pub total_unread: i64,
    pub recent_messages: HashMap<i64, Vec<Value>>,
}

impl DaemonSnapshot {
    pub fn apply_event(&mut self, ev: &Value) {
        let Some(kind) = ev.get("event").and_then(Value::as_str) else {
            return;
        };
        match kind {
            "auth_state" => {
                self.auth_state = Some(ev.clone());
            }
            "connection_state" => {
                self.connection_state = Some(ev.clone());
            }
            "friends_updated" => {
                self.friends_updated = Some(ev.clone());
            }
            "rooms_updated" => {
                if let Some(arr) = ev.get("rooms").and_then(Value::as_array) {
                    let mut next = HashMap::new();
                    for item in arr {
                        if let Ok(r) = serde_json::from_value::<RoomSummary>(item.clone()) {
                            next.insert(r.chat_id, r);
                        }
                    }
                    self.rooms = next;
                }
                if let Some(total) = ev.get("total_unread").and_then(Value::as_i64) {
                    self.total_unread = total;
                } else {
                    self.total_unread = self.rooms.values().map(|r| r.unread_count).sum();
                }
            }
            "room_opened" => {
                if let Some(room_val) = ev.get("room") {
                    if let Ok(r) = serde_json::from_value::<RoomSummary>(room_val.clone()) {
                        let cid = r.chat_id;
                        self.rooms.insert(cid, r);
                        if let Some(msgs) = ev.get("messages").and_then(Value::as_array) {
                            let entry = self.recent_messages.entry(cid).or_default();
                            merge_messages_into(entry, msgs);
                        }
                    }
                }
            }
            "messages_prepended" => {
                if let (Some(cid), Some(msgs)) = (
                    ev.get("chat_id").and_then(Value::as_i64),
                    ev.get("messages").and_then(Value::as_array),
                ) {
                    let entry = self.recent_messages.entry(cid).or_default();
                    merge_messages_into(entry, msgs);
                }
            }
            "new_message" => {
                if let Some(preview_val) = ev.get("room_preview") {
                    if let Ok(r) = serde_json::from_value::<RoomSummary>(preview_val.clone()) {
                        self.rooms.insert(r.chat_id, r);
                    }
                }
                if let Some(total) = ev.get("total_unread").and_then(Value::as_i64) {
                    self.total_unread = total;
                }
                if let (Some(cid), Some(msg)) = (
                    ev.get("chat_id").and_then(Value::as_i64),
                    ev.get("message"),
                ) {
                    let entry = self.recent_messages.entry(cid).or_default();
                    merge_messages_into(entry, std::slice::from_ref(msg));
                }
            }
            "message_deleted" => {
                if let Some(preview_val) = ev.get("room_preview") {
                    if let Ok(r) = serde_json::from_value::<RoomSummary>(preview_val.clone()) {
                        self.rooms.insert(r.chat_id, r);
                    }
                }
                if let Some(total) = ev.get("total_unread").and_then(Value::as_i64) {
                    self.total_unread = total;
                }
                if let (Some(cid), Some(target_log_id)) = (
                    ev.get("chat_id").and_then(Value::as_i64),
                    ev.get("log_id").and_then(Value::as_i64),
                ) {
                    if let Some(list) = self.recent_messages.get_mut(&cid) {
                        for m in list.iter_mut() {
                            if m.get("log_id").and_then(Value::as_i64) == Some(target_log_id) {
                                if let Some(obj) = m.as_object_mut() {
                                    let old_type = obj
                                        .get("msg_type")
                                        .and_then(Value::as_i64)
                                        .unwrap_or(1) as i32;
                                    obj.insert(
                                        "msg_type".into(),
                                        json!(old_type | CHAT_TYPE_DELETED_MASK),
                                    );
                                    obj.insert(
                                        "text".into(),
                                        Value::String("삭제된 메시지입니다.".into()),
                                    );
                                    obj.insert("attachment".into(), Value::String(String::new()));
                                    obj.insert(
                                        "local_media_path".into(),
                                        Value::String(String::new()),
                                    );
                                }
                            }
                        }
                    }
                }
            }
            "read_receipt" => {
                if let (Some(cid), Some(msgs)) = (
                    ev.get("chat_id").and_then(Value::as_i64),
                    ev.get("messages").and_then(Value::as_array),
                ) {
                    let entry = self.recent_messages.entry(cid).or_default();
                    merge_messages_into(entry, msgs);
                }
            }
            "media_ready" => {
                if let (Some(cid), Some(lid), Some(local_path)) = (
                    ev.get("chat_id").and_then(Value::as_i64),
                    ev.get("log_id").and_then(Value::as_i64),
                    ev.get("local_path").and_then(Value::as_str),
                ) {
                    if let Some(list) = self.recent_messages.get_mut(&cid) {
                        for m in list.iter_mut() {
                            if m.get("log_id").and_then(Value::as_i64) == Some(lid) {
                                if let Some(obj) = m.as_object_mut() {
                                    obj.insert(
                                        "local_media_path".into(),
                                        Value::String(local_path.to_string()),
                                    );
                                }
                            }
                        }
                    }
                }
            }
            "room_updated" => {
                if let Some(room_val) = ev.get("room") {
                    if let Ok(r) = serde_json::from_value::<RoomSummary>(room_val.clone()) {
                        self.rooms.insert(r.chat_id, r);
                    }
                }
            }
            "room_left" => {
                if let Some(cid) = ev.get("chat_id").and_then(Value::as_i64) {
                    self.rooms.remove(&cid);
                    self.recent_messages.remove(&cid);
                    self.total_unread = self.rooms.values().map(|r| r.unread_count).sum();
                }
            }
            _ => {}
        }
    }

    pub fn sorted_rooms(&self) -> Vec<RoomSummary> {
        let mut out: Vec<RoomSummary> = self.rooms.values().cloned().collect();
        out.sort_by(|a, b| {
            b.last_send_at
                .cmp(&a.last_send_at)
                .then_with(|| a.chat_id.cmp(&b.chat_id))
        });
        out
    }

    pub fn ui_replay_events(&self) -> Vec<Value> {
        let mut out = Vec::new();
        if let Some(v) = &self.auth_state {
            out.push(v.clone());
        }
        if let Some(v) = &self.connection_state {
            out.push(v.clone());
        }
        if let Some(v) = &self.friends_updated {
            out.push(v.clone());
        }
        if !self.rooms.is_empty() {
            out.push(json!({
                "event": "rooms_updated",
                "rooms": self.sorted_rooms(),
                "total_unread": self.total_unread,
            }));
        }
        out
    }
}

fn merge_messages_into(target: &mut Vec<Value>, incoming: &[Value]) {
    let mut by_id: HashMap<i64, Value> = HashMap::new();
    for item in target.drain(..) {
        if let Some(lid) = item.get("log_id").and_then(Value::as_i64) {
            by_id.insert(lid, item);
        }
    }
    for item in incoming {
        if let Some(lid) = item.get("log_id").and_then(Value::as_i64) {
            by_id.insert(lid, item.clone());
        }
    }
    let mut merged: Vec<(i64, Value)> = by_id.into_iter().collect();
    merged.sort_by_key(|(lid, _)| *lid);
    if merged.len() > MAX_RECENT_MESSAGES_PER_ROOM {
        let drop_n = merged.len() - MAX_RECENT_MESSAGES_PER_ROOM;
        merged.drain(0..drop_n);
    }
    *target = merged.into_iter().map(|(_, v)| v).collect();
}

#[derive(Debug, Clone)]
pub enum ClientRole {
    Ui,
    Bot { allowed_chat_ids: HashSet<i64> },
}

#[derive(Debug, Clone)]
pub struct ClientPolicy {
    pub client_id: String,
    pub role: ClientRole,
}

impl ClientPolicy {
    pub fn is_bot(&self) -> bool {
        matches!(self.role, ClientRole::Bot { .. })
    }

    pub fn allows_chat(&self, chat_id: i64) -> bool {
        match &self.role {
            ClientRole::Ui => true,
            ClientRole::Bot { allowed_chat_ids } => allowed_chat_ids.contains(&chat_id),
        }
    }

    pub fn subscribed_chat_ids_json(&self) -> Value {
        match &self.role {
            ClientRole::Ui => Value::Null,
            ClientRole::Bot { allowed_chat_ids } => {
                let mut ids: Vec<i64> = allowed_chat_ids.iter().copied().collect();
                ids.sort_unstable();
                json!(ids)
            }
        }
    }

    pub fn filter_event(&self, ev: &Value) -> Option<Value> {
        match &self.role {
            ClientRole::Ui => Some(ev.clone()),
            ClientRole::Bot { allowed_chat_ids } => {
                let kind = ev.get("event").and_then(Value::as_str)?;
                match kind {
                    "friends_updated" | "passcode_issued" | "toast" => None,
                    "auth_state" => Some(redact_auth_state(ev)),
                    "connection_state" => Some(ev.clone()),
                    "rooms_updated" => {
                        let rooms = ev.get("rooms").and_then(Value::as_array)?;
                        let filtered: Vec<Value> = rooms
                            .iter()
                            .filter(|r| {
                                r.get("chat_id")
                                    .and_then(Value::as_i64)
                                    .is_some_and(|cid| allowed_chat_ids.contains(&cid))
                            })
                            .cloned()
                            .collect();
                        let total_unread: i64 = filtered
                            .iter()
                            .filter_map(|r| r.get("unread_count").and_then(Value::as_i64))
                            .sum();
                        let mut out = ev.clone();
                        if let Some(obj) = out.as_object_mut() {
                            obj.insert("rooms".into(), Value::Array(filtered));
                            obj.insert("total_unread".into(), json!(total_unread));
                        }
                        Some(out)
                    }
                    "new_message" | "messages_prepended" | "message_deleted" | "read_receipt"
                    | "media_ready" | "media_data" | "room_updated" => {
                        let cid = ev.get("chat_id").and_then(Value::as_i64)?;
                        allowed_chat_ids.contains(&cid).then(|| ev.clone())
                    }
                    "room_opened" => {
                        let cid = ev
                            .get("room")
                            .and_then(|r| r.get("chat_id"))
                            .and_then(Value::as_i64)?;
                        allowed_chat_ids.contains(&cid).then(|| ev.clone())
                    }
                    _ => None,
                }
            }
        }
    }
}

fn redact_auth_state(ev: &Value) -> Value {
    let mut out = ev.clone();
    if let Some(obj) = out.as_object_mut() {
        obj.remove("email");
    }
    out
}

#[derive(Debug, Deserialize)]
struct HelloArgs {
    #[serde(default)]
    client_id: String,
    #[serde(default = "default_bot_role")]
    role: String,
    #[serde(default)]
    subscribe_chat_ids: Option<Vec<i64>>,
}

fn default_bot_role() -> String {
    "bot".to_string()
}

pub struct ServerContext {
    pub engine: Arc<EngineHandle>,
    pub snapshot: Arc<RwLock<DaemonSnapshot>>,
    pub ipc_bcast: broadcast::Sender<Value>,
    pub init_dispatched: AtomicBool,
}

impl ServerContext {
    pub fn new(engine: Arc<EngineHandle>, init_already_sent: bool) -> Arc<Self> {
        let (ipc_bcast, _) = broadcast::channel(1024);
        let ctx = Arc::new(Self {
            engine,
            snapshot: Arc::new(RwLock::new(DaemonSnapshot::default())),
            ipc_bcast,
            init_dispatched: AtomicBool::new(init_already_sent),
        });

        let mut rx = ctx.engine.subscribe();
        let ctx_bg = Arc::clone(&ctx);
        tokio::spawn(async move {
            let mut seq: u64 = 0;
            loop {
                match rx.recv().await {
                    Ok(mut ev) => {
                        {
                            let mut snap = ctx_bg.snapshot.write().unwrap();
                            snap.apply_event(&ev);
                        }
                        seq += 1;
                        if let Some(obj) = ev.as_object_mut() {
                            obj.insert("seq".into(), json!(seq));
                        }
                        let _ = ctx_bg.ipc_bcast.send(ev);
                    }
                    Err(broadcast::error::RecvError::Lagged(skipped)) => {
                        eprintln!("[cutefish-kakaod] event fan-out lagged by {skipped} events");
                    }
                    Err(broadcast::error::RecvError::Closed) => break,
                }
            }
        });

        ctx
    }
}

pub async fn serve(
    listener: UnixListener,
    ctx: Arc<ServerContext>,
    mut shutdown_rx: watch::Receiver<bool>,
) -> Result<()> {
    let mut client_seq: u64 = 0;
    loop {
        tokio::select! {
            changed = shutdown_rx.changed() => {
                if changed.is_err() || *shutdown_rx.borrow() {
                    break;
                }
            }
            accepted = listener.accept() => {
                match accepted {
                    Ok((stream, _)) => {
                        client_seq += 1;
                        let conn_id = client_seq;
                        let conn_ctx = Arc::clone(&ctx);
                        let conn_shutdown = shutdown_rx.clone();
                        tokio::spawn(async move {
                            if let Err(e) = handle_client(conn_id, stream, conn_ctx, conn_shutdown).await {
                                eprintln!("[cutefish-kakaod] client #{conn_id} ended with error: {e}");
                            }
                        });
                    }
                    Err(e) => {
                        eprintln!("[cutefish-kakaod] accept error: {e}");
                    }
                }
            }
        }
    }
    Ok(())
}

async fn handle_client(
    conn_id: u64,
    stream: UnixStream,
    ctx: Arc<ServerContext>,
    mut shutdown_rx: watch::Receiver<bool>,
) -> Result<()> {
    let (reader, mut writer) = stream.into_split();
    let mut lines = BufReader::new(reader).lines();

    let (out_tx, mut out_rx) = mpsc::unbounded_channel::<Value>();
    let writer_task = tokio::spawn(async move {
        while let Some(msg) = out_rx.recv().await {
            let Ok(mut line) = serde_json::to_string(&msg) else {
                continue;
            };
            line.push('\n');
            if writer.write_all(line.as_bytes()).await.is_err() {
                break;
            }
        }
        let _ = writer.shutdown().await;
    });

    let mut policy: Option<ClientPolicy> = None;
    let mut bcast_rx = ctx.ipc_bcast.subscribe();

    loop {
        tokio::select! {
            changed = shutdown_rx.changed() => {
                if changed.is_err() || *shutdown_rx.borrow() {
                    break;
                }
            }
            ev_res = bcast_rx.recv() => {
                match ev_res {
                    Ok(ev) => {
                        if let Some(pol) = &policy {
                            if let Some(filtered) = pol.filter_event(&ev) {
                                if out_tx.send(filtered).is_err() {
                                    break;
                                }
                            }
                        }
                    }
                    Err(broadcast::error::RecvError::Lagged(n)) => {
                        eprintln!("[cutefish-kakaod] client #{conn_id} lagged by {n} events");
                    }
                    Err(broadcast::error::RecvError::Closed) => break,
                }
            }
            line_res = lines.next_line() => {
                match line_res {
                    Ok(Some(raw)) => {
                        let trimmed = raw.trim();
                        if trimmed.is_empty() {
                            continue;
                        }
                        let val: Value = match serde_json::from_str(trimmed) {
                            Ok(v) => v,
                            Err(e) => {
                                eprintln!("[cutefish-kakaod] client #{conn_id} invalid_json: {e}");
                                let _ = out_tx.send(error_response(Value::Null, "invalid_json", &e.to_string()));
                                continue;
                            }
                        };
                        let req_id = val.get("req_id").cloned().unwrap_or(Value::Null);
                        let cmd_name = val.get("cmd").and_then(Value::as_str).unwrap_or("");

                        if policy.is_none() {
                            if cmd_name != "hello" {
                                let _ = out_tx.send(error_response(
                                    req_id,
                                    "hello_required",
                                    "send hello before any other command",
                                ));
                                continue;
                            }
                            match parse_hello(conn_id, &val) {
                                Ok(pol) => {
                                    let ack = json!({
                                        "event": "hello_ack",
                                        "req_id": req_id,
                                        "ok": true,
                                        "protocol_version": IPC_PROTOCOL_VERSION,
                                        "client_id": pol.client_id,
                                        "role": if pol.is_bot() { "bot" } else { "ui" },
                                        "subscribed_chat_ids": pol.subscribed_chat_ids_json(),
                                        "demo_mode": ctx.engine.demo_mode(),
                                    });
                                    policy = Some(pol);
                                    if out_tx.send(ack).is_err() {
                                        break;
                                    }
                                }
                                Err(code) => {
                                    let _ = out_tx.send(error_response(
                                        req_id,
                                        code,
                                        "invalid hello handshake",
                                    ));
                                }
                            }
                            continue;
                        }

                        let pol = policy.as_ref().unwrap();
                        if let Some(resp) = handle_client_command(&ctx, pol, &out_tx, cmd_name, &val, req_id).await {
                            if out_tx.send(resp).is_err() {
                                break;
                            }
                        }
                    }
                    Ok(None) => break,
                    Err(e) => {
                        eprintln!("[cutefish-kakaod] client #{conn_id} read error: {e}");
                        break;
                    }
                }
            }
        }
    }

    drop(out_tx);
    let _ = writer_task.await;
    Ok(())
}

fn parse_hello(conn_id: u64, val: &Value) -> std::result::Result<ClientPolicy, &'static str> {
    let args: HelloArgs = serde_json::from_value(val.clone()).map_err(|_| "invalid_hello")?;
    let client_id = if args.client_id.trim().is_empty() {
        format!("client-{conn_id}")
    } else {
        args.client_id.trim().to_string()
    };
    let role = match args.role.as_str() {
        "ui" => ClientRole::Ui,
        "bot" => {
            let allowed: HashSet<i64> = args.subscribe_chat_ids.unwrap_or_default().into_iter().collect();
            ClientRole::Bot {
                allowed_chat_ids: allowed,
            }
        }
        _ => return Err("invalid_role"),
    };
    Ok(ClientPolicy { client_id, role })
}

async fn handle_client_command(
    ctx: &ServerContext,
    pol: &ClientPolicy,
    out_tx: &mpsc::UnboundedSender<Value>,
    cmd_name: &str,
    val: &Value,
    req_id: Value,
) -> Option<Value> {
    match cmd_name {
        "hello" => Some(error_response(
            req_id,
            "already_greeted",
            "hello was already completed on this connection",
        )),
        "ping" => Some(ok_response(req_id, json!({ "pong": true }))),
        "get_state" => {
            let snap = ctx.snapshot.read().unwrap();
            let auth = snap.auth_state.as_ref().map(|a| {
                if pol.is_bot() {
                    redact_auth_state(a)
                } else {
                    a.clone()
                }
            });
            Some(ok_response(
                req_id,
                json!({
                    "auth_state": auth,
                    "connection_state": snap.connection_state,
                    "demo_mode": ctx.engine.demo_mode(),
                    "subscribed_chat_ids": pol.subscribed_chat_ids_json(),
                }),
            ))
        }
        "list_rooms" => {
            let rooms: Vec<RoomSummary> = if let Some(store) = ctx.engine.store() {
                store.list_rooms().unwrap_or_default()
            } else {
                ctx.snapshot.read().unwrap().sorted_rooms()
            };
            let filtered: Vec<RoomSummary> = rooms
                .into_iter()
                .filter(|r| pol.allows_chat(r.chat_id))
                .collect();
            let total_unread: i64 = filtered.iter().map(|r| r.unread_count).sum();
            Some(ok_response(
                req_id,
                json!({
                    "rooms": filtered,
                    "total_unread": total_unread,
                }),
            ))
        }
        "get_messages" => {
            let Some(chat_id) = val.get("chat_id").and_then(Value::as_i64) else {
                return Some(error_response(req_id, "invalid_params", "missing integer chat_id"));
            };
            if !pol.allows_chat(chat_id) {
                return Some(error_response(
                    req_id,
                    "forbidden_chat_id",
                    "chat_id is outside this client's subscribed_chat_ids ACL",
                ));
            }
            let limit = val
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(50)
                .clamp(1, 200) as usize;
            let before_log_id = val.get("before_log_id").and_then(Value::as_i64).unwrap_or(0);

            if let Some(store) = ctx.engine.store() {
                let (msgs, has_more) = if before_log_id > 0 {
                    store
                        .get_older_messages(chat_id, before_log_id, limit)
                        .unwrap_or_default()
                } else {
                    let recent = store.get_recent_messages(chat_id, limit).unwrap_or_default();
                    let hm = recent
                        .first()
                        .is_some_and(|m| store.count_older_than(chat_id, m.log_id));
                    (recent, hm)
                };
                Some(ok_response(
                    req_id,
                    json!({
                        "chat_id": chat_id,
                        "messages": msgs,
                        "has_more": has_more,
                    }),
                ))
            } else {
                let snap = ctx.snapshot.read().unwrap();
                let all = snap
                    .recent_messages
                    .get(&chat_id)
                    .cloned()
                    .unwrap_or_default();
                let filtered: Vec<Value> = if before_log_id > 0 {
                    all.into_iter()
                        .filter(|m| {
                            m.get("log_id")
                                .and_then(Value::as_i64)
                                .is_some_and(|lid| lid < before_log_id)
                        })
                        .collect()
                } else {
                    all
                };
                let has_more = filtered.len() > limit;
                let slice_start = filtered.len().saturating_sub(limit);
                let out_msgs = filtered[slice_start..].to_vec();
                Some(ok_response(
                    req_id,
                    json!({
                        "chat_id": chat_id,
                        "messages": out_msgs,
                        "has_more": has_more,
                    }),
                ))
            }
        }
        _ => {
            let cmd: CoreCommand = match serde_json::from_value(val.clone()) {
                Ok(c) => c,
                Err(e) => {
                    eprintln!("[cutefish-kakaod] invalid_command cmd={cmd_name}: {e}");
                    return Some(error_response(
                        req_id,
                        "invalid_command",
                        &format!("failed to parse command: {e}"),
                    ));
                }
            };

            if matches!(cmd, CoreCommand::Init) {
                if pol.is_bot() {
                    return Some(error_response(
                        req_id,
                        "forbidden_command",
                        "bot clients cannot invoke init",
                    ));
                }
                if !ctx.init_dispatched.swap(true, Ordering::SeqCst) {
                    if let Err(e) = ctx.engine.send_command(CoreCommand::Init) {
                        return Some(error_response(req_id, "engine_error", &e.to_string()));
                    }
                } else {
                    let replay = ctx.snapshot.read().unwrap().ui_replay_events();
                    let has_friends = replay
                        .iter()
                        .any(|v| v.get("event").and_then(Value::as_str) == Some("friends_updated"));
                    let has_rooms = replay
                        .iter()
                        .any(|v| v.get("event").and_then(Value::as_str) == Some("rooms_updated"));
                    for ev in replay {
                        let _ = out_tx.send(ev);
                    }
                    if let Some(store) = ctx.engine.store() {
                        if !has_friends {
                            if let Ok(friends) = store.list_friends() {
                                if !friends.is_empty() {
                                    let _ = out_tx.send(json!({
                                        "event": "friends_updated",
                                        "friends": friends,
                                    }));
                                }
                            }
                        }
                        if !has_rooms {
                            if let Ok(rooms) = store.list_rooms() {
                                if !rooms.is_empty() {
                                    let _ = out_tx.send(json!({
                                        "event": "rooms_updated",
                                        "rooms": rooms,
                                        "total_unread": store.total_unread(),
                                    }));
                                }
                            }
                        }
                    }
                }
                return if req_id.is_null() {
                    None
                } else {
                    Some(ok_response(req_id, json!({ "queued": true })))
                };
            }

            if pol.is_bot() {
                match &cmd {
                    CoreCommand::Login { .. }
                    | CoreCommand::RequestPasscode
                    | CoreCommand::CancelPasscode
                    | CoreCommand::Logout
                    | CoreCommand::RefreshFriends
                    | CoreCommand::RefreshRooms
                    | CoreCommand::OpenDm { .. }
                    | CoreCommand::CreateChat { .. }
                    | CoreCommand::InviteMembers { .. }
                    | CoreCommand::SetRoomTitle { .. }
                    | CoreCommand::LeaveRoom { .. }
                    | CoreCommand::DeleteMessage { .. }
                    | CoreCommand::SearchMessages { .. }
                    | CoreCommand::Init => {
                        return Some(error_response(
                            req_id,
                            "forbidden_command",
                            "command is restricted to UI clients",
                        ));
                    }
                    CoreCommand::OpenRoom { chat_id }
                    | CoreCommand::LoadOlderMessages { chat_id, .. }
                    | CoreCommand::SendText { chat_id, .. }
                    | CoreCommand::SendReply { chat_id, .. }
                    | CoreCommand::SendFile { chat_id, .. }
                    | CoreCommand::MarkRead { chat_id, .. }
                    | CoreCommand::DownloadMedia { chat_id, .. }
                    | CoreCommand::FetchMedia { chat_id, .. } => {
                        if !pol.allows_chat(*chat_id) {
                            return Some(error_response(
                                req_id,
                                "forbidden_chat_id",
                                "chat_id is outside this bot's subscribed_chat_ids ACL",
                            ));
                        }
                    }
                }
            }

            if let Err(e) = ctx.engine.send_command(cmd) {
                return Some(error_response(req_id, "engine_error", &e.to_string()));
            }
            if req_id.is_null() {
                None
            } else {
                Some(ok_response(req_id, json!({ "queued": true })))
            }
        }
    }
}

fn ok_response(req_id: Value, data: Value) -> Value {
    json!({
        "event": "response",
        "req_id": req_id,
        "ok": true,
        "data": data,
    })
}

fn error_response(req_id: Value, error: &str, detail: &str) -> Value {
    json!({
        "event": "response",
        "req_id": req_id,
        "ok": false,
        "error": error,
        "detail": detail,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;
    use tokio::time::timeout;

    struct ClientConn {
        lines: tokio::io::Lines<BufReader<tokio::net::unix::OwnedReadHalf>>,
        writer: tokio::net::unix::OwnedWriteHalf,
    }

    impl ClientConn {
        async fn connect(path: &Path) -> Self {
            let stream = UnixStream::connect(path).await.unwrap();
            let (r, w) = stream.into_split();
            Self {
                lines: BufReader::new(r).lines(),
                writer: w,
            }
        }

        async fn send_json(&mut self, val: Value) {
            let mut s = serde_json::to_string(&val).unwrap();
            s.push('\n');
            self.writer.write_all(s.as_bytes()).await.unwrap();
        }

        async fn recv_json(&mut self) -> Value {
            let line = timeout(Duration::from_secs(3), self.lines.next_line())
                .await
                .expect("timed out waiting for ipc line")
                .unwrap()
                .expect("unexpected eof");
            serde_json::from_str(&line).unwrap()
        }

        async fn recv_until<F>(&mut self, mut pred: F) -> Value
        where
            F: FnMut(&Value) -> bool,
        {
            for _ in 0..30 {
                let v = self.recv_json().await;
                if pred(&v) {
                    return v;
                }
            }
            panic!("predicate was not satisfied within 30 IPC frames");
        }
    }

    #[tokio::test]
    async fn daemon_multiplexing_and_room_acl_enforced() {
        let tmp_dir = std::env::temp_dir().join(format!(
            "cutefish_kakaod_test_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir_all(&tmp_dir).unwrap();
        let sock_path = tmp_dir.join("kakao.sock");

        let engine = Arc::new(
            EngineHandle::start_on_runtime(Some(tmp_dir.clone()), true, tokio::runtime::Handle::current())
                .unwrap(),
        );
        let (listener, _guard) = bind_unix_socket(&sock_path).await.unwrap();
        let ctx = ServerContext::new(Arc::clone(&engine), false);
        let (shutdown_tx, shutdown_rx) = watch::channel(false);

        let srv_ctx = Arc::clone(&ctx);
        let srv_handle = tokio::spawn(async move {
            serve(listener, srv_ctx, shutdown_rx).await.unwrap();
        });

        let mut ui = ClientConn::connect(&sock_path).await;
        // Reject commands before hello
        ui.send_json(json!({ "cmd": "ping", "req_id": 99 })).await;
        let pre_hello = ui.recv_json().await;
        assert_eq!(pre_hello["ok"], false);
        assert_eq!(pre_hello["error"], "hello_required");

        ui.send_json(json!({ "cmd": "hello", "req_id": 1, "client_id": "ui-1", "role": "ui" }))
            .await;
        let ui_ack = ui.recv_json().await;
        assert_eq!(ui_ack["event"], "hello_ack");
        assert_eq!(ui_ack["role"], "ui");

        let mut bot_a = ClientConn::connect(&sock_path).await;
        bot_a
            .send_json(json!({
                "cmd": "hello",
                "req_id": 1,
                "client_id": "bot-a",
                "role": "bot",
                "subscribe_chat_ids": [90001]
            }))
            .await;
        let ack_a = bot_a.recv_json().await;
        assert_eq!(ack_a["event"], "hello_ack");
        assert_eq!(ack_a["subscribed_chat_ids"], json!([90001]));

        let mut bot_b = ClientConn::connect(&sock_path).await;
        bot_b
            .send_json(json!({
                "cmd": "hello",
                "req_id": 1,
                "client_id": "bot-b",
                "role": "bot",
                "subscribe_chat_ids": [90002]
            }))
            .await;
        let ack_b = bot_b.recv_json().await;
        assert_eq!(ack_b["event"], "hello_ack");
        assert_eq!(ack_b["subscribed_chat_ids"], json!([90002]));

        // UI triggers init
        ui.send_json(json!({ "cmd": "init", "req_id": 2 })).await;
        let ui_rooms = ui
            .recv_until(|v| v.get("event").and_then(Value::as_str) == Some("rooms_updated"))
            .await;
        assert_eq!(ui_rooms["rooms"].as_array().unwrap().len(), 3);

        // Bot A sees only 90001 in rooms_updated and email redacted in auth_state
        let a_auth = bot_a
            .recv_until(|v| v.get("event").and_then(Value::as_str) == Some("auth_state"))
            .await;
        assert!(a_auth.get("email").is_none());
        let a_rooms = bot_a
            .recv_until(|v| v.get("event").and_then(Value::as_str) == Some("rooms_updated"))
            .await;
        assert_eq!(a_rooms["rooms"].as_array().unwrap().len(), 1);
        assert_eq!(a_rooms["rooms"][0]["chat_id"], 90001);

        // Bot B sees only 90002 in list_rooms
        bot_b.send_json(json!({ "cmd": "list_rooms", "req_id": 10 })).await;
        let b_list = bot_b
            .recv_until(|v| v.get("req_id").and_then(Value::as_i64) == Some(10))
            .await;
        assert_eq!(b_list["ok"], true);
        assert_eq!(b_list["data"]["rooms"].as_array().unwrap().len(), 1);
        assert_eq!(b_list["data"]["rooms"][0]["chat_id"], 90002);

        // Bot B cannot send_text or get_messages or open_room for 90001
        bot_b
            .send_json(json!({ "cmd": "send_text", "req_id": 11, "chat_id": 90001, "text": "hack" }))
            .await;
        let b_denied_send = bot_b
            .recv_until(|v| v.get("req_id").and_then(Value::as_i64) == Some(11))
            .await;
        assert_eq!(b_denied_send["ok"], false);
        assert_eq!(b_denied_send["error"], "forbidden_chat_id");

        bot_b
            .send_json(json!({ "cmd": "get_messages", "req_id": 12, "chat_id": 90001 }))
            .await;
        let b_denied_msgs = bot_b
            .recv_until(|v| v.get("req_id").and_then(Value::as_i64) == Some(12))
            .await;
        assert_eq!(b_denied_msgs["ok"], false);
        assert_eq!(b_denied_msgs["error"], "forbidden_chat_id");

        bot_b.send_json(json!({ "cmd": "logout", "req_id": 13 })).await;
        let b_denied_logout = bot_b
            .recv_until(|v| v.get("req_id").and_then(Value::as_i64) == Some(13))
            .await;
        assert_eq!(b_denied_logout["ok"], false);
        assert_eq!(b_denied_logout["error"], "forbidden_command");

        // Bot A opens 90001 and queries get_messages
        bot_a
            .send_json(json!({ "cmd": "open_room", "req_id": 20, "chat_id": 90001 }))
            .await;
        let _ = bot_a
            .recv_until(|v| v.get("event").and_then(Value::as_str) == Some("room_opened"))
            .await;
        bot_a
            .send_json(json!({ "cmd": "get_messages", "req_id": 21, "chat_id": 90001, "limit": 10 }))
            .await;
        let a_msgs = bot_a
            .recv_until(|v| v.get("req_id").and_then(Value::as_i64) == Some(21))
            .await;
        assert_eq!(a_msgs["ok"], true);
        assert!(a_msgs["data"]["messages"].as_array().unwrap().len() >= 4);

        // Bot A sends a message in 90001 -> UI and Bot A receive new_message + simulated reply; Bot B gets NO 90001 event
        bot_a
            .send_json(json!({ "cmd": "send_text", "req_id": 22, "chat_id": 90001, "text": "hello pickle" }))
            .await;
        let _ = bot_a
            .recv_until(|v| {
                v.get("event").and_then(Value::as_str) == Some("new_message")
                    && v["message"]["text"] == "hello pickle"
            })
            .await;
        let _ = bot_a
            .recv_until(|v| {
                v.get("event").and_then(Value::as_str) == Some("new_message")
                    && v["message"]["author_id"] == 2001
            })
            .await;
        let _ = ui
            .recv_until(|v| {
                v.get("event").and_then(Value::as_str) == Some("new_message")
                    && v["message"]["text"] == "hello pickle"
            })
            .await;

        // Verify Bot B never receives a chat_id=90001 new_message
        let stray = timeout(Duration::from_millis(200), async {
            while let Ok(Some(line)) = bot_b.lines.next_line().await {
                let v: Value = serde_json::from_str(&line).unwrap();
                if v.get("chat_id").and_then(Value::as_i64) == Some(90001) {
                    return Some(v);
                }
            }
            None
        })
        .await;
        assert!(
            matches!(stray, Err(_) | Ok(None)),
            "Bot B leaked room 90001 event: {stray:?}"
        );

        let _ = shutdown_tx.send(true);
        let _ = srv_handle.await;
        drop(_guard);
        let _ = fs::remove_dir_all(&tmp_dir);
    }
}
