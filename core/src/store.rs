use std::collections::HashMap;
use std::path::Path;
use std::sync::Mutex;

use anyhow::{Context, Result};
use rusqlite::{params, Connection, OptionalExtension};

use crate::models::{
    base_msg_type, is_deleted_type, parse_feed_message, ChatMessage, FeedAction, FriendInfo,
    MemberInfo, RoomSummary, WatermarkInfo, CHAT_TYPE_DELETED_MASK,
};

pub struct Store {
    conn: Mutex<Connection>,
}

impl Store {
    pub fn open(db_path: &Path) -> Result<Self> {
        if let Some(parent) = db_path.parent() {
            std::fs::create_dir_all(parent)?;
        }
        let mut conn = Connection::open(db_path)
            .with_context(|| format!("failed opening sqlite at {}", db_path.display()))?;
        conn.execute_batch(
            "
            PRAGMA journal_mode = WAL;
            PRAGMA synchronous = NORMAL;
            CREATE TABLE IF NOT EXISTS friends (
                user_id INTEGER PRIMARY KEY,
                nickname TEXT NOT NULL,
                status_message TEXT NOT NULL,
                profile_image_url TEXT NOT NULL,
                favorite INTEGER NOT NULL DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS rooms (
                chat_id INTEGER PRIMARY KEY,
                title TEXT NOT NULL,
                kind TEXT NOT NULL,
                member_count INTEGER NOT NULL DEFAULT 2,
                unread_count INTEGER NOT NULL DEFAULT 0,
                last_message TEXT NOT NULL DEFAULT '',
                last_log_id INTEGER NOT NULL DEFAULT 0,
                last_seen_log_id INTEGER NOT NULL DEFAULT 0,
                last_send_at INTEGER NOT NULL DEFAULT 0
            );
            CREATE TABLE IF NOT EXISTS room_members (
                chat_id INTEGER NOT NULL,
                user_id INTEGER NOT NULL,
                nickname TEXT NOT NULL,
                profile_image_url TEXT NOT NULL DEFAULT '',
                PRIMARY KEY (chat_id, user_id)
            );
            CREATE TABLE IF NOT EXISTS messages (
                chat_id INTEGER NOT NULL,
                log_id INTEGER NOT NULL,
                author_id INTEGER NOT NULL,
                author_name TEXT NOT NULL,
                msg_type INTEGER NOT NULL,
                text TEXT NOT NULL,
                attachment TEXT NOT NULL DEFAULT '',
                local_media_path TEXT NOT NULL DEFAULT '',
                send_at INTEGER NOT NULL,
                unread_count INTEGER NOT NULL DEFAULT 0,
                is_mine INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (chat_id, log_id)
            );
            CREATE INDEX IF NOT EXISTS idx_messages_chat_log
                ON messages (chat_id, log_id DESC);
            CREATE TABLE IF NOT EXISTS deleted_logs (
                chat_id INTEGER NOT NULL,
                log_id INTEGER NOT NULL,
                PRIMARY KEY (chat_id, log_id)
            );
            CREATE TABLE IF NOT EXISTS room_watermarks (
                chat_id INTEGER NOT NULL,
                user_id INTEGER NOT NULL,
                watermark INTEGER NOT NULL,
                PRIMARY KEY (chat_id, user_id)
            );
            ",
        )?;
        Self::run_migrations(&mut conn)?;
        Ok(Self {
            conn: Mutex::new(conn),
        })
    }

    fn run_migrations(conn: &mut Connection) -> Result<()> {
        let tx = conn.transaction()?;

        // 1. Heal corrupted room titles (raw JSON meta or "채팅방 <id>" placeholder)
        tx.execute(
            "UPDATE rooms SET title = ''
             WHERE title LIKE '{%' OR title LIKE '[%' OR title LIKE '채팅방 %'",
            [],
        )?;

        // 2. Heal raw JSON in rooms.last_message
        let raw_room_previews: Vec<(i64, String)> = {
            let mut stmt = tx.prepare(
                "SELECT chat_id, last_message FROM rooms WHERE last_message LIKE '{%'",
            )?;
            let rows = stmt.query_map([], |r| Ok((r.get(0)?, r.get(1)?)))?;
            rows.filter_map(Result::ok).collect()
        };
        for (cid, raw_msg) in raw_room_previews {
            let cleaned = match parse_feed_message(&raw_msg) {
                FeedAction::DeleteTarget { .. } => "삭제된 메시지입니다.".to_string(),
                FeedAction::SystemNotice(notice) => notice,
            };
            tx.execute(
                "UPDATE rooms SET last_message = ?2 WHERE chat_id = ?1",
                params![cid, cleaned],
            )?;
        }

        // 3. Migrate raw JSON system/delete feeds in existing messages table
        let raw_feeds: Vec<(i64, i64, String)> = {
            let mut stmt = tx.prepare(
                "SELECT chat_id, log_id, text FROM messages
                 WHERE (msg_type & 16383) = 0 AND text LIKE '{%'",
            )?;
            let rows = stmt.query_map([], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)))?;
            rows.filter_map(Result::ok).collect()
        };
        for (cid, feed_log_id, raw_text) in raw_feeds {
            match parse_feed_message(&raw_text) {
                FeedAction::DeleteTarget { target_log_id } => {
                    let tgt = if target_log_id > 0 {
                        target_log_id
                    } else {
                        feed_log_id
                    };
                    tx.execute(
                        "INSERT OR IGNORE INTO deleted_logs (chat_id, log_id) VALUES (?1, ?2)",
                        params![cid, tgt],
                    )?;
                    tx.execute(
                        "UPDATE messages
                         SET msg_type = msg_type | ?3,
                             text = '삭제된 메시지입니다.',
                             attachment = '',
                             local_media_path = ''
                         WHERE chat_id = ?1 AND log_id = ?2",
                        params![cid, tgt, CHAT_TYPE_DELETED_MASK],
                    )?;
                    if tgt != feed_log_id {
                        tx.execute(
                            "DELETE FROM messages WHERE chat_id = ?1 AND log_id = ?2",
                            params![cid, feed_log_id],
                        )?;
                    }
                }
                FeedAction::SystemNotice(notice) => {
                    tx.execute(
                        "UPDATE messages SET text = ?3 WHERE chat_id = ?1 AND log_id = ?2",
                        params![cid, feed_log_id, notice],
                    )?;
                }
            }
        }

        tx.commit()?;
        Ok(())
    }

    pub fn replace_friends(&self, friends: &[FriendInfo]) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM friends", [])?;
        {
            let mut stmt = tx.prepare(
                "INSERT INTO friends (user_id, nickname, status_message, profile_image_url, favorite)
                 VALUES (?1, ?2, ?3, ?4, ?5)",
            )?;
            for f in friends {
                stmt.execute(params![
                    f.user_id,
                    f.nickname,
                    f.status_message,
                    f.profile_image_url,
                    if f.favorite { 1 } else { 0 },
                ])?;
            }
        }
        tx.commit()?;
        Ok(())
    }

    pub fn list_friends(&self) -> Result<Vec<FriendInfo>> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT user_id, nickname, status_message, profile_image_url, favorite
             FROM friends
             ORDER BY favorite DESC, nickname COLLATE NOCASE ASC",
        )?;
        let rows = stmt.query_map([], |row| {
            Ok(FriendInfo {
                user_id: row.get(0)?,
                nickname: row.get(1)?,
                status_message: row.get(2)?,
                profile_image_url: row.get(3)?,
                favorite: row.get::<_, i32>(4)? != 0,
            })
        })?;
        Ok(rows.filter_map(Result::ok).collect())
    }

    pub fn upsert_rooms(&self, rooms: &[RoomSummary]) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        {
            let mut stmt = tx.prepare(
                "INSERT INTO rooms (
                    chat_id, title, kind, member_count, unread_count,
                    last_message, last_log_id, last_seen_log_id, last_send_at
                 ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)
                 ON CONFLICT(chat_id) DO UPDATE SET
                    title = CASE
                        WHEN excluded.title != ''
                             AND excluded.title NOT LIKE '{%'
                             AND excluded.title NOT LIKE '[%'
                             AND excluded.title NOT LIKE '채팅방 %'
                        THEN excluded.title
                        WHEN rooms.title LIKE '{%'
                             OR rooms.title LIKE '[%'
                             OR rooms.title LIKE '채팅방 %'
                        THEN ''
                        ELSE rooms.title
                    END,
                    kind = CASE WHEN excluded.kind != '' THEN excluded.kind ELSE rooms.kind END,
                    member_count = CASE WHEN excluded.member_count > 0 THEN excluded.member_count ELSE rooms.member_count END,
                    unread_count = excluded.unread_count,
                    last_message = CASE WHEN excluded.last_log_id >= rooms.last_log_id AND excluded.last_message != '' THEN excluded.last_message ELSE rooms.last_message END,
                    last_log_id = MAX(rooms.last_log_id, excluded.last_log_id),
                    last_seen_log_id = MAX(rooms.last_seen_log_id, excluded.last_seen_log_id),
                    last_send_at = MAX(rooms.last_send_at, excluded.last_send_at)",
            )?;
            for r in rooms {
                stmt.execute(params![
                    r.chat_id,
                    r.title,
                    r.kind,
                    r.member_count,
                    r.unread_count,
                    r.last_message,
                    r.last_log_id,
                    r.last_seen_log_id,
                    r.last_send_at,
                ])?;
            }
        }
        tx.commit()?;
        Ok(())
    }

    pub fn list_rooms(&self) -> Result<Vec<RoomSummary>> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT chat_id, title, kind, member_count, unread_count,
                    last_message, last_log_id, last_seen_log_id, last_send_at
             FROM rooms
             ORDER BY last_send_at DESC, last_log_id DESC, chat_id ASC",
        )?;
        let rows = stmt.query_map([], |row| {
            Ok(RoomSummary {
                chat_id: row.get(0)?,
                title: row.get(1)?,
                kind: row.get(2)?,
                member_count: row.get(3)?,
                unread_count: row.get(4)?,
                last_message: row.get(5)?,
                last_log_id: row.get(6)?,
                last_seen_log_id: row.get(7)?,
                last_send_at: row.get(8)?,
            })
        })?;
        Ok(rows.filter_map(Result::ok).collect())
    }

    pub fn get_room(&self, chat_id: i64) -> Result<Option<RoomSummary>> {
        let conn = self.conn.lock().unwrap();
        conn.query_row(
            "SELECT chat_id, title, kind, member_count, unread_count,
                    last_message, last_log_id, last_seen_log_id, last_send_at
             FROM rooms WHERE chat_id = ?1",
            params![chat_id],
            |row| {
                Ok(RoomSummary {
                    chat_id: row.get(0)?,
                    title: row.get(1)?,
                    kind: row.get(2)?,
                    member_count: row.get(3)?,
                    unread_count: row.get(4)?,
                    last_message: row.get(5)?,
                    last_log_id: row.get(6)?,
                    last_seen_log_id: row.get(7)?,
                    last_send_at: row.get(8)?,
                })
            },
        )
        .optional()
        .map_err(Into::into)
    }

    pub fn upsert_room_members(&self, chat_id: i64, members: &[MemberInfo]) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        {
            let mut stmt = tx.prepare(
                "INSERT INTO room_members (chat_id, user_id, nickname, profile_image_url)
                 VALUES (?1, ?2, ?3, ?4)
                 ON CONFLICT(chat_id, user_id) DO UPDATE SET
                    nickname = excluded.nickname,
                    profile_image_url = CASE WHEN excluded.profile_image_url != '' THEN excluded.profile_image_url ELSE room_members.profile_image_url END",
            )?;
            let mut backfill = tx.prepare(
                "UPDATE messages SET author_name = ?1
                 WHERE chat_id = ?2 AND author_id = ?3
                   AND (author_name = '' OR author_name = CAST(author_id AS TEXT))",
            )?;
            for m in members {
                stmt.execute(params![chat_id, m.user_id, m.nickname, m.profile_image_url])?;
                if !m.nickname.is_empty() {
                    backfill.execute(params![m.nickname, chat_id, m.user_id])?;
                }
            }
        }
        tx.commit()?;
        Ok(())
    }

    pub fn list_room_members(&self, chat_id: i64) -> Result<Vec<MemberInfo>> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT user_id, nickname, profile_image_url FROM room_members WHERE chat_id = ?1",
        )?;
        let rows = stmt.query_map(params![chat_id], |row| {
            Ok(MemberInfo {
                user_id: row.get(0)?,
                nickname: row.get(1)?,
                profile_image_url: row.get(2)?,
            })
        })?;
        Ok(rows.filter_map(Result::ok).collect())
    }

    pub fn lookup_member_name(&self, chat_id: i64, user_id: i64) -> Option<String> {
        let conn = self.conn.lock().unwrap();
        let from_room: Option<String> = conn
            .query_row(
                "SELECT nickname FROM room_members WHERE chat_id = ?1 AND user_id = ?2",
                params![chat_id, user_id],
                |r| r.get(0),
            )
            .optional()
            .ok()
            .flatten();
        if from_room.as_ref().is_some_and(|s| !s.is_empty()) {
            return from_room;
        }
        conn.query_row(
            "SELECT nickname FROM friends WHERE user_id = ?1",
            params![user_id],
            |r| r.get(0),
        )
        .optional()
        .ok()
        .flatten()
    }

    pub fn mark_message_deleted(&self, chat_id: i64, target_log_id: i64) -> Result<()> {
        if chat_id <= 0 || target_log_id <= 0 {
            return Ok(());
        }
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        tx.execute(
            "INSERT OR IGNORE INTO deleted_logs (chat_id, log_id) VALUES (?1, ?2)",
            params![chat_id, target_log_id],
        )?;
        tx.execute(
            "UPDATE messages
             SET msg_type = msg_type | ?3,
                 text = '삭제된 메시지입니다.',
                 attachment = '',
                 local_media_path = ''
             WHERE chat_id = ?1 AND log_id = ?2",
            params![chat_id, target_log_id, CHAT_TYPE_DELETED_MASK],
        )?;
        tx.commit()?;
        Ok(())
    }

    pub fn upsert_messages(&self, msgs: &[ChatMessage]) -> Result<()> {
        if msgs.is_empty() {
            return Ok(());
        }
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        {
            let mut del_check = tx.prepare(
                "SELECT EXISTS(SELECT 1 FROM deleted_logs WHERE chat_id = ?1 AND log_id = ?2)",
            )?;
            let mut stmt = tx.prepare(
                "INSERT INTO messages (
                    chat_id, log_id, author_id, author_name, msg_type, text,
                    attachment, local_media_path, send_at, unread_count, is_mine
                 ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
                 ON CONFLICT(chat_id, log_id) DO UPDATE SET
                    author_name = CASE WHEN excluded.author_name != '' AND excluded.author_name != '???' THEN excluded.author_name ELSE messages.author_name END,
                    msg_type = CASE WHEN (excluded.msg_type & 16384) != 0 OR (messages.msg_type & 16384) != 0 THEN (messages.msg_type | 16384) ELSE excluded.msg_type END,
                    text = CASE WHEN (excluded.msg_type & 16384) != 0 OR (messages.msg_type & 16384) != 0 THEN '삭제된 메시지입니다.' ELSE excluded.text END,
                    attachment = CASE WHEN (excluded.msg_type & 16384) != 0 OR (messages.msg_type & 16384) != 0 THEN '' ELSE excluded.attachment END,
                    local_media_path = CASE WHEN (excluded.msg_type & 16384) != 0 OR (messages.msg_type & 16384) != 0 THEN '' WHEN excluded.local_media_path != '' THEN excluded.local_media_path ELSE messages.local_media_path END,
                    unread_count = CASE WHEN excluded.unread_count >= 0 THEN excluded.unread_count ELSE messages.unread_count END",
            )?;
            for m in msgs {
                let recorded_deleted: i64 = del_check
                    .query_row(params![m.chat_id, m.log_id], |r| r.get(0))
                    .unwrap_or(0);
                let deleted = recorded_deleted != 0 || is_deleted_type(m.msg_type);
                let msg_type = if deleted {
                    base_msg_type(m.msg_type) | CHAT_TYPE_DELETED_MASK
                } else {
                    m.msg_type
                };
                let text = if deleted {
                    "삭제된 메시지입니다."
                } else {
                    m.text.as_str()
                };
                let attachment = if deleted { "" } else { m.attachment.as_str() };
                let local_media_path = if deleted {
                    ""
                } else {
                    m.local_media_path.as_str()
                };
                stmt.execute(params![
                    m.chat_id,
                    m.log_id,
                    m.author_id,
                    m.author_name,
                    msg_type,
                    text,
                    attachment,
                    local_media_path,
                    m.send_at,
                    m.unread_count,
                    if m.is_mine { 1 } else { 0 },
                ])?;
            }
        }
        tx.execute("UPDATE messages SET unread_count = 0 WHERE unread_count < 0", [])?;
        tx.commit()?;
        Ok(())
    }

    pub fn get_recent_messages(&self, chat_id: i64, limit: usize) -> Result<Vec<ChatMessage>> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT chat_id, log_id, author_id, author_name, msg_type, text,
                    attachment, local_media_path, send_at, unread_count, is_mine
             FROM messages
             WHERE chat_id = ?1
             ORDER BY log_id DESC
             LIMIT ?2",
        )?;
        let rows = stmt.query_map(params![chat_id, limit as i64], row_to_message)?;
        let mut out: Vec<ChatMessage> = rows.filter_map(Result::ok).collect();
        out.reverse();
        Ok(out)
    }

    pub fn get_older_messages(
        &self,
        chat_id: i64,
        before_log_id: i64,
        limit: usize,
    ) -> Result<(Vec<ChatMessage>, bool)> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT chat_id, log_id, author_id, author_name, msg_type, text,
                    attachment, local_media_path, send_at, unread_count, is_mine
             FROM messages
             WHERE chat_id = ?1 AND log_id < ?2
             ORDER BY log_id DESC
             LIMIT ?3",
        )?;
        let rows = stmt.query_map(params![chat_id, before_log_id, (limit + 1) as i64], row_to_message)?;
        let mut out: Vec<ChatMessage> = rows.filter_map(Result::ok).collect();
        let has_more = out.len() > limit;
        if has_more {
            out.truncate(limit);
        }
        out.reverse();
        Ok((out, has_more))
    }

    pub fn max_log_id(&self, chat_id: i64) -> i64 {
        let conn = self.conn.lock().unwrap();
        conn.query_row(
            "SELECT COALESCE(MAX(log_id), 0) FROM messages WHERE chat_id = ?1",
            params![chat_id],
            |r| r.get(0),
        )
        .unwrap_or(0)
    }

    pub fn min_log_id(&self, chat_id: i64) -> i64 {
        let conn = self.conn.lock().unwrap();
        conn.query_row(
            "SELECT COALESCE(MIN(log_id), 0) FROM messages WHERE chat_id = ?1",
            params![chat_id],
            |r| r.get(0),
        )
        .unwrap_or(0)
    }

    pub fn count_older_than(&self, chat_id: i64, log_id: i64) -> bool {
        let conn = self.conn.lock().unwrap();
        let cnt: i64 = conn
            .query_row(
                "SELECT EXISTS(SELECT 1 FROM messages WHERE chat_id = ?1 AND log_id < ?2)",
                params![chat_id, log_id],
                |r| r.get(0),
            )
            .unwrap_or(0);
        cnt != 0
    }

    pub fn update_message_media_path(
        &self,
        chat_id: i64,
        log_id: i64,
        local_path: &str,
    ) -> Result<()> {
        let conn = self.conn.lock().unwrap();
        conn.execute(
            "UPDATE messages SET local_media_path = ?3 WHERE chat_id = ?1 AND log_id = ?2",
            params![chat_id, log_id, local_path],
        )?;
        Ok(())
    }

    pub fn replace_room_watermarks(&self, chat_id: i64, watermarks: &[WatermarkInfo]) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        let mut existing: HashMap<i64, i64> = HashMap::new();
        {
            let mut sel = tx.prepare(
                "SELECT user_id, watermark FROM room_watermarks WHERE chat_id = ?1",
            )?;
            let rows = sel.query_map(params![chat_id], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, i64>(1)?)))?;
            for row in rows.flatten() {
                existing.insert(row.0, row.1);
            }
        }
        tx.execute("DELETE FROM room_watermarks WHERE chat_id = ?1", params![chat_id])?;
        {
            let mut ins = tx.prepare(
                "INSERT INTO room_watermarks (chat_id, user_id, watermark) VALUES (?1, ?2, ?3)
                 ON CONFLICT(chat_id, user_id) DO UPDATE SET watermark = MAX(room_watermarks.watermark, excluded.watermark)",
            )?;
            for wm in watermarks {
                if wm.user_id <= 0 {
                    continue;
                }
                let merged = wm.watermark.max(*existing.get(&wm.user_id).unwrap_or(&0));
                ins.execute(params![chat_id, wm.user_id, merged])?;
            }
        }
        tx.commit()?;
        Ok(())
    }

    pub fn upsert_room_watermark(&self, chat_id: i64, user_id: i64, watermark: i64) -> Result<()> {
        if chat_id <= 0 || user_id <= 0 || watermark <= 0 {
            return Ok(());
        }
        let conn = self.conn.lock().unwrap();
        conn.execute(
            "INSERT INTO room_watermarks (chat_id, user_id, watermark) VALUES (?1, ?2, ?3)
             ON CONFLICT(chat_id, user_id) DO UPDATE SET watermark = MAX(room_watermarks.watermark, excluded.watermark)",
            params![chat_id, user_id, watermark],
        )?;
        Ok(())
    }

    pub fn list_room_watermarks(&self, chat_id: i64) -> Result<Vec<WatermarkInfo>> {
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT user_id, watermark FROM room_watermarks WHERE chat_id = ?1 ORDER BY user_id ASC",
        )?;
        let rows = stmt.query_map(params![chat_id], |r| {
            Ok(WatermarkInfo {
                user_id: r.get(0)?,
                watermark: r.get(1)?,
            })
        })?;
        Ok(rows.filter_map(Result::ok).collect())
    }

    pub fn room_watermark_map(&self, chat_id: i64) -> HashMap<i64, i64> {
        let mut map = HashMap::new();
        if let Ok(list) = self.list_room_watermarks(chat_id) {
            for w in list {
                map.insert(w.user_id, w.watermark);
            }
        }
        map
    }

    pub fn remove_room_member(&self, chat_id: i64, user_id: i64) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        tx.execute(
            "DELETE FROM room_members WHERE chat_id = ?1 AND user_id = ?2",
            params![chat_id, user_id],
        )?;
        tx.execute(
            "DELETE FROM room_watermarks WHERE chat_id = ?1 AND user_id = ?2",
            params![chat_id, user_id],
        )?;
        tx.commit()?;
        Ok(())
    }

    pub fn delete_room(&self, chat_id: i64) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM messages WHERE chat_id = ?1", params![chat_id])?;
        tx.execute("DELETE FROM deleted_logs WHERE chat_id = ?1", params![chat_id])?;
        tx.execute("DELETE FROM room_watermarks WHERE chat_id = ?1", params![chat_id])?;
        tx.execute("DELETE FROM room_members WHERE chat_id = ?1", params![chat_id])?;
        tx.execute("DELETE FROM rooms WHERE chat_id = ?1", params![chat_id])?;
        tx.commit()?;
        Ok(())
    }

    pub fn search_messages(&self, chat_id: i64, query: &str, limit: usize) -> Result<Vec<ChatMessage>> {
        let trimmed = query.trim();
        if trimmed.is_empty() {
            return Ok(Vec::new());
        }
        let escaped: String = trimmed
            .chars()
            .flat_map(|c| match c {
                '\\' | '%' | '_' => vec!['\\', c],
                other => vec![other],
            })
            .collect();
        let pattern = format!("%{escaped}%");
        let conn = self.conn.lock().unwrap();
        let mut stmt = conn.prepare(
            "SELECT chat_id, log_id, author_id, author_name, msg_type, text,
                    attachment, local_media_path, send_at, unread_count, is_mine
             FROM messages
             WHERE chat_id = ?1
               AND (msg_type & 16383) != 0
               AND (msg_type & 16384) = 0
               AND (text LIKE ?2 ESCAPE '\\' OR author_name LIKE ?2 ESCAPE '\\')
             ORDER BY log_id DESC
             LIMIT ?3",
        )?;
        let rows = stmt.query_map(params![chat_id, pattern, limit as i64], row_to_message)?;
        let mut out: Vec<ChatMessage> = rows.filter_map(Result::ok).collect();
        out.reverse();
        Ok(out)
    }

    pub fn recompute_room_unread_counts(
        &self,
        chat_id: i64,
        my_user_id: i64,
        limit: usize,
    ) -> Result<(Vec<ChatMessage>, Vec<WatermarkInfo>)> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;

        let (kind, member_count, last_seen_log_id): (String, i32, i64) = tx
            .query_row(
                "SELECT kind, member_count, last_seen_log_id FROM rooms WHERE chat_id = ?1",
                params![chat_id],
                |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)),
            )
            .optional()?
            .unwrap_or_else(|| ("DirectChat".to_string(), 2, 0));

        let watermarks: Vec<WatermarkInfo> = {
            let mut stmt = tx.prepare(
                "SELECT user_id, watermark FROM room_watermarks WHERE chat_id = ?1 ORDER BY user_id ASC",
            )?;
            let rows = stmt.query_map(params![chat_id], |r| {
                Ok(WatermarkInfo {
                    user_id: r.get(0)?,
                    watermark: r.get(1)?,
                })
            })?;
            rows.filter_map(Result::ok).collect()
        };

        let mut msgs: Vec<ChatMessage> = {
            let mut stmt = tx.prepare(
                "SELECT chat_id, log_id, author_id, author_name, msg_type, text,
                        attachment, local_media_path, send_at, unread_count, is_mine
                 FROM messages
                 WHERE chat_id = ?1
                 ORDER BY log_id DESC
                 LIMIT ?2",
            )?;
            let rows = stmt.query_map(params![chat_id, limit as i64], row_to_message)?;
            rows.filter_map(Result::ok).collect()
        };
        msgs.reverse();

        let no_unread_room = kind == "MemoChat" || member_count <= 1 || member_count >= 100;
        if watermarks.is_empty() && !no_unread_room {
            tx.commit()?;
            return Ok((msgs, watermarks));
        }

        let wm_map: HashMap<i64, i64> = watermarks
            .iter()
            .map(|w| (w.user_id, w.watermark))
            .collect();

        {
            let mut upd = tx.prepare(
                "UPDATE messages SET unread_count = ?3 WHERE chat_id = ?1 AND log_id = ?2",
            )?;
            for m in &mut msgs {
                let computed = if base_msg_type(m.msg_type) == 0 || no_unread_room {
                    0
                } else {
                    compute_unread_for_message(
                        m.log_id,
                        m.author_id,
                        my_user_id,
                        member_count,
                        &kind,
                        last_seen_log_id,
                        &wm_map,
                    )
                };
                if m.unread_count != computed {
                    m.unread_count = computed;
                    upd.execute(params![chat_id, m.log_id, computed])?;
                }
            }
        }

        tx.commit()?;
        Ok((msgs, watermarks))
    }

    pub fn decrease_unread_up_to(&self, chat_id: i64, watermark: i64) -> Result<()> {
        let conn = self.conn.lock().unwrap();
        conn.execute(
            "UPDATE messages SET unread_count = MAX(0, unread_count - 1)
             WHERE chat_id = ?1 AND log_id <= ?2 AND unread_count > 0",
            params![chat_id, watermark],
        )?;
        Ok(())
    }

    pub fn mark_room_read(&self, chat_id: i64, last_seen_log_id: i64) -> Result<()> {
        let conn = self.conn.lock().unwrap();
        conn.execute(
            "UPDATE rooms
             SET unread_count = 0,
                 last_seen_log_id = MAX(last_seen_log_id, ?2)
             WHERE chat_id = ?1",
            params![chat_id, last_seen_log_id],
        )?;
        Ok(())
    }

    pub fn total_unread(&self) -> i64 {
        let conn = self.conn.lock().unwrap();
        conn.query_row(
            "SELECT COALESCE(SUM(unread_count), 0) FROM rooms",
            [],
            |r| r.get(0),
        )
        .unwrap_or(0)
    }

    pub fn clear_all(&self) -> Result<()> {
        let mut conn = self.conn.lock().unwrap();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM messages", [])?;
        tx.execute("DELETE FROM deleted_logs", [])?;
        tx.execute("DELETE FROM room_watermarks", [])?;
        tx.execute("DELETE FROM room_members", [])?;
        tx.execute("DELETE FROM rooms", [])?;
        tx.execute("DELETE FROM friends", [])?;
        tx.commit()?;
        Ok(())
    }
}

pub fn compute_unread_for_message(
    log_id: i64,
    author_id: i64,
    my_user_id: i64,
    member_count: i32,
    kind: &str,
    last_seen_log_id: i64,
    watermarks: &HashMap<i64, i64>,
) -> i32 {
    if kind == "MemoChat" || member_count <= 1 || member_count >= 100 || watermarks.is_empty() {
        return 0;
    }
    let total = member_count.max(watermarks.len() as i32);
    let mut readers = 0_i32;
    for (&uid, &wm) in watermarks {
        if wm >= log_id
            || (author_id > 0 && uid == author_id)
            || (my_user_id > 0 && uid == my_user_id && last_seen_log_id >= log_id)
        {
            readers += 1;
        }
    }
    if author_id > 0 && !watermarks.contains_key(&author_id) {
        readers += 1;
    }
    if my_user_id > 0
        && my_user_id != author_id
        && !watermarks.contains_key(&my_user_id)
        && last_seen_log_id >= log_id
    {
        readers += 1;
    }
    (total - readers).clamp(0, (total - 1).max(0))
}

fn row_to_message(row: &rusqlite::Row<'_>) -> rusqlite::Result<ChatMessage> {
    Ok(ChatMessage {
        chat_id: row.get(0)?,
        log_id: row.get(1)?,
        author_id: row.get(2)?,
        author_name: row.get(3)?,
        msg_type: row.get(4)?,
        text: row.get(5)?,
        attachment: row.get(6)?,
        local_media_path: row.get(7)?,
        send_at: row.get(8)?,
        unread_count: row.get::<_, i32>(9)?.max(0),
        is_mine: row.get::<_, i32>(10)? != 0,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sqlite_store_roundtrips_64bit_messages_and_unread() {
        let tmp = std::env::temp_dir().join(format!(
            "cutefish_kakao_test_{}.db",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&tmp);
        let store = Store::open(&tmp).unwrap();

        let chat_id: i64 = 9_007_199_254_740_999;
        let room = RoomSummary {
            chat_id,
            title: "테스트 채팅방".into(),
            kind: "MultiChat".into(),
            member_count: 3,
            unread_count: 2,
            last_message: "안녕".into(),
            last_log_id: 200,
            last_seen_log_id: 100,
            last_send_at: 1_760_000_000,
        };
        store.upsert_rooms(&[room]).unwrap();

        let msgs = vec![
            ChatMessage {
                chat_id,
                log_id: 100,
                author_id: 42,
                author_name: "김철수".into(),
                msg_type: 1,
                text: "첫 메시지 🎉".into(),
                attachment: String::new(),
                local_media_path: String::new(),
                send_at: 1_759_999_900,
                unread_count: 1,
                is_mine: false,
            },
            ChatMessage {
                chat_id,
                log_id: 200,
                author_id: 1,
                author_name: "나".into(),
                msg_type: 1,
                text: "둘째 메시지".into(),
                attachment: String::new(),
                local_media_path: String::new(),
                send_at: 1_760_000_000,
                unread_count: 2,
                is_mine: true,
            },
        ];
        store.upsert_messages(&msgs).unwrap();
        assert_eq!(store.max_log_id(chat_id), 200);
        let fetched = store.get_recent_messages(chat_id, 50).unwrap();
        assert_eq!(fetched.len(), 2);
        assert_eq!(fetched[0].log_id, 100);
        assert_eq!(fetched[1].text, "둘째 메시지");

        store.decrease_unread_up_to(chat_id, 200).unwrap();
        let after = store.get_recent_messages(chat_id, 50).unwrap();
        assert_eq!(after[0].unread_count, 0);
        assert_eq!(after[1].unread_count, 1);

        let _ = std::fs::remove_file(&tmp);
    }

    #[test]
    fn migrations_and_mark_deleted_heal_corrupt_titles_and_feeds() {
        let tmp = std::env::temp_dir().join(format!(
            "cutefish_kakao_mig_{}.db",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&tmp);

        {
            let store = Store::open(&tmp).unwrap();
            let bad_room = RoomSummary {
                chat_id: 500,
                title: r#"{"imageUrl":"bad"}"#.into(),
                kind: "MultiChat".into(),
                member_count: 3,
                unread_count: 0,
                last_message: r#"{"feedType":14,"logId":101,"hidden":true}"#.into(),
                last_log_id: 102,
                last_seen_log_id: 102,
                last_send_at: 1_760_000_000,
            };
            let good_room = RoomSummary {
                chat_id: 501,
                title: "진짜 방제목".into(),
                kind: "DirectChat".into(),
                member_count: 2,
                unread_count: 0,
                last_message: "ok".into(),
                last_log_id: 1,
                last_seen_log_id: 1,
                last_send_at: 1_760_000_000,
            };
            store.upsert_rooms(&[bad_room, good_room]).unwrap();

            // Try to overwrite good_room title with placeholder -> must stay "진짜 방제목"
            store
                .upsert_rooms(&[RoomSummary {
                    chat_id: 501,
                    title: "채팅방 501".into(),
                    kind: "DirectChat".into(),
                    member_count: 2,
                    unread_count: 0,
                    last_message: "ok".into(),
                    last_log_id: 2,
                    last_seen_log_id: 2,
                    last_send_at: 1_760_000_001,
                }])
                .unwrap();
            assert_eq!(store.get_room(501).unwrap().unwrap().title, "진짜 방제목");

            // Insert target message + raw feedType=14 log manually to test migration
            store
                .upsert_messages(&[
                    ChatMessage {
                        chat_id: 500,
                        log_id: 101,
                        author_id: 2,
                        author_name: "상대".into(),
                        msg_type: 1,
                        text: "삭제될 말".into(),
                        attachment: String::new(),
                        local_media_path: String::new(),
                        send_at: 100,
                        unread_count: 0,
                        is_mine: false,
                    },
                    ChatMessage {
                        chat_id: 500,
                        log_id: 102,
                        author_id: 2,
                        author_name: "상대".into(),
                        msg_type: 0,
                        text: r#"{"byHost":false,"feedType":14,"hidden":true,"logId":101}"#.into(),
                        attachment: String::new(),
                        local_media_path: String::new(),
                        send_at: 101,
                        unread_count: 0,
                        is_mine: false,
                    },
                ])
                .unwrap();
        }

        // Reopen triggers run_migrations
        let reopened = Store::open(&tmp).unwrap();
        let healed_room = reopened.get_room(500).unwrap().unwrap();
        assert_eq!(healed_room.title, "");
        assert_eq!(healed_room.last_message, "삭제된 메시지입니다.");

        let msgs = reopened.get_recent_messages(500, 20).unwrap();
        assert_eq!(msgs.len(), 1);
        assert_eq!(msgs[0].log_id, 101);
        assert!(is_deleted_type(msgs[0].msg_type));
        assert_eq!(msgs[0].text, "삭제된 메시지입니다.");

        // Re-upserting deleted logId 101 from server cache keeps it deleted!
        reopened
            .upsert_messages(&[ChatMessage {
                chat_id: 500,
                log_id: 101,
                author_id: 2,
                author_name: "상대".into(),
                msg_type: 1,
                text: "삭제될 말".into(),
                attachment: String::new(),
                local_media_path: String::new(),
                send_at: 100,
                unread_count: 0,
                is_mine: false,
            }])
            .unwrap();
        let after = reopened.get_recent_messages(500, 20).unwrap();
        assert!(is_deleted_type(after[0].msg_type));
        assert_eq!(after[0].text, "삭제된 메시지입니다.");

        // Numeric author_name backfill on upsert_room_members
        reopened
            .upsert_messages(&[ChatMessage {
                chat_id: 501,
                log_id: 201,
                author_id: 154554282,
                author_name: "154554282".into(),
                msg_type: 1,
                text: "안녕".into(),
                attachment: String::new(),
                local_media_path: String::new(),
                send_at: 200,
                unread_count: 0,
                is_mine: false,
            }])
            .unwrap();
        reopened
            .upsert_room_members(
                501,
                &[MemberInfo {
                    user_id: 154554282,
                    nickname: "팀원A".into(),
                    profile_image_url: String::new(),
                }],
            )
            .unwrap();
        let backfilled = reopened.get_recent_messages(501, 20).unwrap();
        assert_eq!(backfilled[0].author_name, "팀원A");

        let _ = std::fs::remove_file(&tmp);
    }

    #[test]
    fn watermarks_compute_exact_unread_and_ignore_duplicate_decunread() {
        let tmp = std::env::temp_dir().join(format!(
            "cutefish_kakao_wm_{}.db",
            std::process::id()
        ));
        let _ = std::fs::remove_file(&tmp);
        let store = Store::open(&tmp).unwrap();

        let chat_id = 777_i64;
        let my_id = 100_i64;
        store
            .upsert_rooms(&[RoomSummary {
                chat_id,
                title: "7인방".into(),
                kind: "MultiChat".into(),
                member_count: 7,
                unread_count: 0,
                last_message: "hi".into(),
                last_log_id: 30,
                last_seen_log_id: 30,
                last_send_at: 1_760_000_000,
            }])
            .unwrap();

        store
            .upsert_messages(&[
                ChatMessage {
                    chat_id,
                    log_id: 10,
                    author_id: 200,
                    author_name: "유저2".into(),
                    msg_type: 1,
                    text: "첫 인사 안녕하세요".into(),
                    attachment: String::new(),
                    local_media_path: String::new(),
                    send_at: 100,
                    unread_count: 5,
                    is_mine: false,
                },
                ChatMessage {
                    chat_id,
                    log_id: 20,
                    author_id: my_id,
                    author_name: "나".into(),
                    msg_type: 1,
                    text: "반가워요 100% 화이팅".into(),
                    attachment: String::new(),
                    local_media_path: String::new(),
                    send_at: 200,
                    unread_count: 6,
                    is_mine: true,
                },
                ChatMessage {
                    chat_id,
                    log_id: 30,
                    author_id: 300,
                    author_name: "유저3".into(),
                    msg_type: 1,
                    text: "확인했습니다".into(),
                    attachment: String::new(),
                    local_media_path: String::new(),
                    send_at: 300,
                    unread_count: 6,
                    is_mine: false,
                },
            ])
            .unwrap();

        // LOGINLIST preview with sentinel unread_count = -1 must preserve existing unread_count!
        store
            .upsert_messages(&[ChatMessage {
                chat_id,
                log_id: 30,
                author_id: 300,
                author_name: "유저3".into(),
                msg_type: 1,
                text: "확인했습니다".into(),
                attachment: String::new(),
                local_media_path: String::new(),
                send_at: 300,
                unread_count: -1,
                is_mine: false,
            }])
            .unwrap();
        assert_eq!(store.get_recent_messages(chat_id, 10).unwrap()[2].unread_count, 6);

        // CHATONROOM watermarks: me(100)=30, u200=25, u300=30, u400=15, u500=5, u600=5, u700=0
        store
            .replace_room_watermarks(
                chat_id,
                &[
                    WatermarkInfo { user_id: 100, watermark: 30 },
                    WatermarkInfo { user_id: 200, watermark: 25 },
                    WatermarkInfo { user_id: 300, watermark: 30 },
                    WatermarkInfo { user_id: 400, watermark: 15 },
                    WatermarkInfo { user_id: 500, watermark: 5 },
                    WatermarkInfo { user_id: 600, watermark: 5 },
                    WatermarkInfo { user_id: 700, watermark: 0 },
                ],
            )
            .unwrap();

        let (msgs, _) = store.recompute_room_unread_counts(chat_id, my_id, 50).unwrap();
        // log 10 (author 200): read by 100(30),200(25),300(30),400(15) => 4 readers => 7-4 = 3 unread
        assert_eq!(msgs[0].unread_count, 3);
        // log 20 (author 100): read by 100(30),200(25),300(30) => 3 readers => 7-3 = 4 unread
        assert_eq!(msgs[1].unread_count, 4);
        // log 30 (author 300): read by 100(30),300(30) => 2 readers => 7-2 = 5 unread
        assert_eq!(msgs[2].unread_count, 5);

        // Repeated DECUNREAD from u200 up to watermark 25 must NOT drop log 10 or log 20 further!
        store.upsert_room_watermark(chat_id, 200, 25).unwrap();
        let (msgs_dup, _) = store.recompute_room_unread_counts(chat_id, my_id, 50).unwrap();
        assert_eq!(msgs_dup[0].unread_count, 3);
        assert_eq!(msgs_dup[1].unread_count, 4);

        // u500 reads up to 30 => all 3 messages drop unread by 1
        store.upsert_room_watermark(chat_id, 500, 30).unwrap();
        let (msgs_after, _) = store.recompute_room_unread_counts(chat_id, my_id, 50).unwrap();
        assert_eq!(msgs_after[0].unread_count, 2);
        assert_eq!(msgs_after[1].unread_count, 3);
        assert_eq!(msgs_after[2].unread_count, 4);

        // Search messages escapes '%' properly
        let found = store.search_messages(chat_id, "100%", 20).unwrap();
        assert_eq!(found.len(), 1);
        assert_eq!(found[0].log_id, 20);

        let _ = std::fs::remove_file(&tmp);
    }
}
