use std::collections::HashMap;
use std::path::Path;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::Arc;
use std::time::Duration;

use anyhow::{anyhow, Context, Result};
use bson::{doc, Binary, Bson, Document};
use rand::Rng;
use sha1::{Digest as Sha1Digest, Sha1};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio::sync::{mpsc, oneshot, Mutex};
use tokio::task::JoinHandle;
use tokio::time::{timeout_at, Instant};

use crate::config::{
    SessionData, AGENT, LANGUAGE, LOCO_APP_VERSION, MCCMNC, NETWORK_TYPE, PROTOCOL_VERSION,
};
use crate::loco::packet::{bson_i32, bson_i64, bson_str, LocoPacket, HEADER_SIZE, MAX_FRAME_SIZE};
use crate::loco::transport::{
    loco_tls_server_name, oneshot_tls, read_loco_packet, tls_connect, write_loco_packet,
};
use crate::loco::v2sl::V2slCipher;
use crate::media::{detect_media_type, image_dimensions, upload_media_http};

pub const BOOKING_HOST: &str = "booking-loco.kakao.com";
pub const BOOKING_PORT: u16 = 443;
const DEFAULT_CHECKIN_PORT: u16 = 9282;

#[derive(Debug, Clone)]
pub struct BookingResult {
    pub status: i32,
    pub checkin_hosts: Vec<String>,
    pub ports: Vec<u16>,
}

#[derive(Debug, Clone)]
pub struct CheckinResult {
    pub status: i32,
    pub host: String,
    pub port: u16,
}

#[derive(Debug, Clone)]
pub struct PushPacket {
    pub method: String,
    pub body: Document,
}

pub async fn booking(user_id: i64) -> Result<BookingResult> {
    let body = doc! {
        "MCCMNC": MCCMNC,
        "os": AGENT,
        "userId": user_id,
    };
    let pkt = LocoPacket::new(1000, "GETCONF", body);
    let resp = oneshot_tls(BOOKING_HOST, BOOKING_PORT, BOOKING_HOST, &pkt).await?;
    let status = resp.status();
    if status != 0 {
        return Err(anyhow!("GETCONF failed with status={status}"));
    }

    let checkin_hosts = resp
        .body
        .get_document("ticket")
        .ok()
        .and_then(|t| t.get_array("lsl").ok())
        .map(|arr| {
            arr.iter()
                .filter_map(|v| v.as_str().map(String::from))
                .collect::<Vec<_>>()
        })
        .unwrap_or_default();

    let ports = resp
        .body
        .get_document("wifi")
        .ok()
        .and_then(|w| w.get_array("ports").ok())
        .map(|arr| {
            arr.iter()
                .filter_map(|v| match v {
                    Bson::Int32(p) if *p > 0 && *p <= 65535 => Some(*p as u16),
                    Bson::Int64(p) if *p > 0 && *p <= 65535 => Some(*p as u16),
                    _ => None,
                })
                .collect::<Vec<_>>()
        })
        .unwrap_or_default();

    if checkin_hosts.is_empty() {
        return Err(anyhow!("GETCONF returned empty ticket.lsl hosts"));
    }

    Ok(BookingResult {
        status,
        checkin_hosts,
        ports,
    })
}

pub async fn checkin(user_id: i64, hosts: &[String], ports: &[u16]) -> Result<CheckinResult> {
    let req_body = doc! {
        "userId": user_id,
        "os": AGENT,
        "ntype": NETWORK_TYPE,
        "appVer": LOCO_APP_VERSION,
        "lang": LANGUAGE,
        "MCCMNC": MCCMNC,
        "useSub": true,
    };
    let pkt = LocoPacket::new(1001, "CHECKIN", req_body);

    let mut candidates = Vec::new();
    for host in hosts {
        for &p in ports {
            candidates.push((host.as_str(), p));
        }
        if !ports.contains(&DEFAULT_CHECKIN_PORT) {
            candidates.push((host.as_str(), DEFAULT_CHECKIN_PORT));
        }
        if !ports.contains(&443) {
            candidates.push((host.as_str(), 443));
        }
    }

    let mut last_err = anyhow!("no checkin hosts provided");
    for (host, port) in candidates {
        let sni = loco_tls_server_name(host, "kakao.com");
        match oneshot_tls(host, port, &sni, &pkt).await {
            Ok(resp) => {
                let status = resp.status();
                if status != 0 {
                    last_err = anyhow!("CHECKIN failed status={status}");
                    continue;
                }
                let chat_host = resp
                    .body
                    .get_str("host")
                    .or_else(|_| resp.body.get_str("host6"))
                    .unwrap_or("")
                    .to_string();
                let chat_port = bson_i32(&resp.body, &["port"]).unwrap_or(5223) as u16;
                if chat_host.is_empty() {
                    last_err = anyhow!("CHECKIN returned empty host");
                    continue;
                }
                return Ok(CheckinResult {
                    status,
                    host: chat_host,
                    port: chat_port,
                });
            }
            Err(e) => {
                last_err = e;
            }
        }
    }

    Err(last_err)
}

type PendingMap = Arc<Mutex<HashMap<u32, (String, oneshot::Sender<LocoPacket>)>>>;

pub struct LocoSession {
    writer: Arc<Mutex<tokio::io::WriteHalf<tokio_rustls::client::TlsStream<TcpStream>>>>,
    pending: PendingMap,
    next_id: AtomicU32,
    reader_task: JoinHandle<()>,
    ping_task: JoinHandle<()>,
}

impl LocoSession {
    pub async fn connect(
        host: &str,
        port: u16,
    ) -> Result<(Self, mpsc::Receiver<PushPacket>, oneshot::Receiver<String>)> {
        let sni = loco_tls_server_name(host, "kakao.com");
        let tls = tls_connect(host, port, &sni).await?;
        let (mut reader, writer) = tokio::io::split(tls);
        let writer = Arc::new(Mutex::new(writer));
        let pending: PendingMap = Arc::new(Mutex::new(HashMap::new()));
        let (push_tx, push_rx) = mpsc::channel(512);
        let (disc_tx, disc_rx) = oneshot::channel();

        let pending_reader = Arc::clone(&pending);
        let writer_reader = Arc::clone(&writer);
        let reader_task = tokio::spawn(async move {
            let reason = loop {
                match read_loco_packet(&mut reader).await {
                    Ok(pkt) => {
                        let waiter = {
                            let mut map = pending_reader.lock().await;
                            map.remove(&pkt.packet_id)
                        };
                        if let Some((expected_method, tx)) = waiter {
                            if pkt.method == expected_method {
                                let _ = tx.send(pkt);
                                continue;
                            } else {
                                break format!(
                                    "LOCO response method mismatch: expected {expected_method}, got {}",
                                    pkt.method
                                );
                            }
                        }

                        // Server push packet
                        if pkt.method == "MSG" {
                            let ack = LocoPacket::new(pkt.packet_id, "MSG", doc! {});
                            let mut w = writer_reader.lock().await;
                            if write_loco_packet(&mut *w, &ack).await.is_err() {
                                break "Failed sending MSG ack".to_string();
                            }
                        }
                        if push_tx
                            .send(PushPacket {
                                method: pkt.method,
                                body: pkt.body,
                            })
                            .await
                            .is_err()
                        {
                            break "Push receiver closed".to_string();
                        }
                    }
                    Err(e) => {
                        break format!("LOCO socket read ended: {e}");
                    }
                }
            };

            // Fail all inflight requests
            let mut map = pending_reader.lock().await;
            map.clear();
            let _ = disc_tx.send(reason);
        });

        let writer_ping = Arc::clone(&writer);
        let ping_task = tokio::spawn(async move {
            let mut ping_id: u32 = 900_000;
            loop {
                tokio::time::sleep(Duration::from_secs(60)).await;
                ping_id = ping_id.wrapping_add(1).max(900_000);
                let ping = LocoPacket::new(ping_id, "PING", doc! {});
                let mut w = writer_ping.lock().await;
                if write_loco_packet(&mut *w, &ping).await.is_err() {
                    break;
                }
            }
        });

        Ok((
            Self {
                writer,
                pending,
                next_id: AtomicU32::new(1),
                reader_task,
                ping_task,
            },
            push_rx,
            disc_rx,
        ))
    }

    pub async fn request(&self, method: &str, body: Document) -> Result<LocoPacket> {
        let packet_id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let pkt = LocoPacket::new(packet_id, method, body);
        let (tx, rx) = oneshot::channel();
        {
            let mut map = self.pending.lock().await;
            map.insert(packet_id, (method.to_string(), tx));
        }

        let send_res = {
            let mut w = self.writer.lock().await;
            write_loco_packet(&mut *w, &pkt).await
        };
        if let Err(e) = send_res {
            let mut map = self.pending.lock().await;
            map.remove(&packet_id);
            return Err(e.context(format!("LOCO {method} write failed")));
        }

        match tokio::time::timeout(Duration::from_secs(15), rx).await {
            Ok(Ok(resp)) => Ok(resp),
            Ok(Err(_)) => Err(anyhow!("LOCO {method} cancelled (disconnected)")),
            Err(_) => {
                let mut map = self.pending.lock().await;
                map.remove(&packet_id);
                Err(anyhow!("LOCO {method} response timeout"))
            }
        }
    }

    pub async fn login_list(&self, session: &SessionData) -> Result<Document> {
        let rp = if session.last_token_id != 0 {
            vec![0x01, 0x00, 0xFF, 0xFF, 0x01, 0x00]
        } else {
            vec![0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00]
        };

        let body = doc! {
            "appVer": LOCO_APP_VERSION,
            "prtVer": PROTOCOL_VERSION,
            "os": AGENT,
            "lang": LANGUAGE,
            "dtype": 2_i32,
            "duuid": &session.device_uuid,
            "ntype": NETWORK_TYPE,
            "MCCMNC": MCCMNC,
            "revision": 0_i32,
            "chatIds": bson::Bson::Array(vec![]),
            "maxIds": bson::Bson::Array(vec![]),
            "lastTokenId": session.last_token_id,
            "lbk": session.lbk,
            "rp": Binary {
                subtype: bson::spec::BinarySubtype::Generic,
                bytes: rp,
            },
            "isSw": false,
            "bg": false,
            "oauthToken": &session.access_token,
        };
        let resp = self.request("LOGINLIST", body).await?;
        let status = resp.status();
        if status != 0 {
            return Err(anyhow!("LOGINLIST failed status={status}"));
        }
        Ok(resp.body)
    }

    pub async fn lchat_list(&self, last_token_id: i64, last_chat_id: i64) -> Result<Document> {
        let body = doc! {
            "chatIds": bson::Bson::Array(vec![]),
            "maxIds": bson::Bson::Array(vec![]),
            "lastTokenId": last_token_id,
            "lastChatId": last_chat_id,
        };
        let resp = self.request("LCHATLIST", body).await?;
        let status = resp.status();
        if status != 0 {
            return Err(anyhow!("LCHATLIST failed status={status}"));
        }
        Ok(resp.body)
    }

    pub async fn chat_info(&self, chat_id: i64) -> Result<Document> {
        let resp = self.request("CHATINFO", doc! { "chatId": chat_id }).await?;
        if resp.status() != 0 {
            return Err(anyhow!("CHATINFO failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn info_link(&self, link_id: i64) -> Result<Document> {
        self.info_links(&[link_id]).await
    }

    pub async fn info_links(&self, link_ids: &[i64]) -> Result<Document> {
        let ids: Vec<Bson> = link_ids.iter().map(|&id| Bson::Int64(id)).collect();
        let resp = self
            .request("INFOLINK", doc! { "lis": ids })
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("INFOLINK failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn get_members(&self, chat_id: i64) -> Result<Document> {
        let resp = self.request("GETMEM", doc! { "chatId": chat_id }).await?;
        if resp.status() != 0 {
            return Err(anyhow!("GETMEM failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn get_member(&self, chat_id: i64, user_id: i64) -> Result<Document> {
        let resp = self
            .request(
                "MEMBER",
                doc! {
                    "chatId": chat_id,
                    "memberIds": [Bson::Int64(user_id)],
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("MEMBER failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn chat_on_room(&self, chat_id: i64) -> Result<Document> {
        let resp = self
            .request(
                "CHATONROOM",
                doc! {
                    "chatId": chat_id,
                    "token": 0_i64,
                    "opt": 0_i64,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("CHATONROOM failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn mchat_logs(&self, chat_id: i64, since_log_id: i64) -> Result<Document> {
        let resp = self
            .request(
                "MCHATLOGS",
                doc! {
                    "chatIds": [Bson::Int64(chat_id)],
                    "sinces": [Bson::Int64(since_log_id)],
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("MCHATLOGS failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn sync_messages(&self, chat_id: i64, cur: i64, max: i64) -> Result<Document> {
        let resp = self
            .request(
                "SYNCMSG",
                doc! {
                    "chatId": chat_id,
                    "cur": cur,
                    "cnt": 50_i32,
                    "max": max,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("SYNCMSG failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn write_message(
        &self,
        chat_id: i64,
        msg: &str,
        msg_type: i32,
        extra: &str,
    ) -> Result<Document> {
        let msg_id: i64 = rand::thread_rng().gen_range(1..=i64::MAX);
        let resp = self
            .request(
                "WRITE",
                doc! {
                    "chatId": chat_id,
                    "msgId": msg_id,
                    "msg": msg,
                    "type": msg_type,
                    "noSeen": false,
                    "extra": extra,
                    "scope": 1_i32,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("WRITE failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn delete_message(&self, chat_id: i64, log_id: i64) -> Result<()> {
        let resp = self
            .request(
                "DELETEMSG",
                doc! {
                    "chatId": chat_id,
                    "logId": log_id,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("DELETEMSG failed status={}", resp.status()));
        }
        Ok(())
    }

    pub async fn noti_read(&self, chat_id: i64, watermark: i64) -> Result<()> {
        let resp = self
            .request(
                "NOTIREAD",
                doc! {
                    "chatId": chat_id,
                    "watermark": watermark,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("NOTIREAD failed status={}", resp.status()));
        }
        Ok(())
    }

    pub async fn create_chat(&self, member_ids: &[i64]) -> Result<i64> {
        self.create_chat_with_name(member_ids, "").await
    }

    pub async fn create_chat_with_name(&self, member_ids: &[i64], name: &str) -> Result<i64> {
        let ids: Vec<Bson> = member_ids.iter().map(|&id| Bson::Int64(id)).collect();
        let mut body = doc! { "memberIds": ids };
        let trimmed = name.trim();
        if !trimmed.is_empty() {
            body.insert("nickName", trimmed);
        }
        let resp = self.request("CREATE", body).await?;
        let status = resp.status();
        // Kakao CREATE returns 0 (new) or -1001 / existing chatId depending on server
        if status != 0 && bson_i64(&resp.body, &["chatId"]).is_none() {
            return Err(anyhow!("CREATE failed status={status}"));
        }
        bson_i64(&resp.body, &["chatId"])
            .ok_or_else(|| anyhow!("CREATE response missing chatId"))
    }

    pub async fn add_members(&self, chat_id: i64, member_ids: &[i64]) -> Result<()> {
        let ids: Vec<Bson> = member_ids.iter().map(|&id| Bson::Int64(id)).collect();
        let resp = self
            .request(
                "ADDMEM",
                doc! {
                    "chatId": chat_id,
                    "memberIds": ids,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("ADDMEM failed status={}", resp.status()));
        }
        Ok(())
    }

    pub async fn set_meta(&self, chat_id: i64, meta_type: i32, content: &str) -> Result<Document> {
        let resp = self
            .request(
                "SETMETA",
                doc! {
                    "chatId": chat_id,
                    "type": meta_type,
                    "content": content,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("SETMETA failed status={}", resp.status()));
        }
        Ok(resp.body)
    }

    pub async fn leave_room(&self, chat_id: i64, block: bool) -> Result<i64> {
        let resp = self
            .request(
                "LEAVE",
                doc! {
                    "chatId": chat_id,
                    "block": block,
                },
            )
            .await?;
        if resp.status() != 0 {
            return Err(anyhow!("LEAVE failed status={}", resp.status()));
        }
        Ok(bson_i64(&resp.body, &["lastTokenId"]).unwrap_or(0))
    }

    pub async fn ship_media_raw(
        &self,
        chat_id: i64,
        size: i64,
        msg_type: i32,
        checksum_upper: &str,
        ext: Option<&str>,
    ) -> Result<LocoPacket> {
        let mut ship_body = doc! {
            "c": chat_id,
            "s": size,
            "t": msg_type,
            "cs": checksum_upper,
        };
        if let Some(e) = ext {
            if !e.is_empty() {
                ship_body.insert("e", e);
            }
        }
        self.request("SHIP", ship_body).await
    }

    /// Uploads a local file/image via SHIP + V2SL POST (or HTTP upload on `rd=true` + WRITE).
    pub async fn upload_media(
        &self,
        http: &reqwest::Client,
        session: &SessionData,
        chat_id: i64,
        path: &Path,
    ) -> Result<Option<Document>> {
        let meta = tokio::fs::metadata(path)
            .await
            .with_context(|| format!("failed reading metadata {}", path.display()))?;
        if meta.is_dir() {
            return Err(anyhow!("폴더는 전송할 수 없습니다"));
        }

        let data = tokio::fs::read(path)
            .await
            .with_context(|| format!("failed reading file {}", path.display()))?;
        let file_name = path
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("file");
        self.upload_media_bytes(http, session, chat_id, file_name, &data)
            .await
    }

    /// Uploads raw bytes via SHIP + V2SL POST (or HTTP upload on `rd=true` + WRITE).
    pub async fn upload_media_bytes(
        &self,
        http: &reqwest::Client,
        session: &SessionData,
        chat_id: i64,
        file_name: &str,
        data: &[u8],
    ) -> Result<Option<Document>> {
        if data.is_empty() {
            return Err(anyhow!("빈 파일은 전송할 수 없습니다"));
        }

        let clean_name = Path::new(file_name)
            .file_name()
            .and_then(|s| s.to_str())
            .filter(|s| !s.trim().is_empty())
            .unwrap_or("file");

        let raw_ext = Path::new(clean_name)
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_lowercase();
        let (msg_type, detected_ext) = detect_media_type(data, &raw_ext);
        let (width, height) = image_dimensions(data).unwrap_or((0, 0));

        let mut sha1_hasher = Sha1::new();
        sha1_hasher.update(data);
        let checksum = hex::encode(sha1_hasher.finalize()).to_uppercase();

        let ship_ext = if msg_type != 18 || !raw_ext.is_empty() {
            Some(detected_ext.as_str())
        } else {
            None
        };
        let ship_resp = self
            .ship_media_raw(chat_id, data.len() as i64, msg_type, &checksum, ship_ext)
            .await?;

        let keys: Vec<&str> = ship_resp.body.keys().map(|k| k.as_str()).collect();
        if ship_resp.status() != 0 {
            let msg = format!(
                "SHIP failed status={} hdr_status={} body_keys={:?} body={}",
                ship_resp.status(),
                ship_resp.status_code,
                keys,
                ship_resp.body
            );
            eprintln!("[cutefish-kakao] {msg}");
            return Err(anyhow!("SHIP failed status={} (keys={keys:?})", ship_resp.status()));
        }

        let key = bson_str(&ship_resp.body, &["k"]);
        let mut vhost = bson_str(&ship_resp.body, &["vh", "vh6", "v", "v6"]).to_string();
        let mut port = bson_i32(&ship_resp.body, &["p"])
            .filter(|&p| p > 0 && p <= 65535)
            .unwrap_or(0) as u16;
        let is_redirect = ship_resp.body.get_bool("rd").unwrap_or(false);

        if !key.is_empty() && (vhost.is_empty() || port == 0) {
            if let Ok(trailer_resp) = self
                .request("GETTRAILER", doc! { "k": key, "t": msg_type })
                .await
            {
                if trailer_resp.status() == 0 {
                    if vhost.is_empty() {
                        vhost = bson_str(&trailer_resp.body, &["vh", "vh6", "host", "v", "v6"])
                            .to_string();
                    }
                    if port == 0 {
                        port = bson_i32(&trailer_resp.body, &["p", "port"])
                            .filter(|&p| p > 0 && p <= 65535)
                            .unwrap_or(0) as u16;
                    }
                }
            }
        }

        if !key.is_empty() && !vhost.is_empty() && port > 0 {
            return upload_v2sl_post(
                &vhost,
                port,
                session.user_id,
                key,
                chat_id,
                data,
                msg_type,
                width,
                height,
                clean_name,
            )
            .await;
        }

        if is_redirect || key.is_empty() {
            eprintln!(
                "[cutefish-kakao] SHIP fallback chat_id={chat_id} type={msg_type} size={} rd={is_redirect} has_k={} keys={keys:?}",
                data.len(),
                !key.is_empty(),
            );
            let up = upload_media_http(http, session, msg_type, clean_name, &detected_ext, data).await?;
            let (write_msg, extra_val) = match msg_type {
                2 => {
                    let mut obj = serde_json::json!({
                        "url": up.url,
                        "k": up.key,
                        "cs": checksum,
                        "s": data.len(),
                        "mt": up.mime,
                    });
                    if width > 0 && height > 0 {
                        if let Some(m) = obj.as_object_mut() {
                            m.insert("w".into(), serde_json::json!(width));
                            m.insert("h".into(), serde_json::json!(height));
                        }
                    }
                    ("사진", obj)
                }
                18 => (
                    clean_name,
                    serde_json::json!({
                        "url": up.url,
                        "k": up.key,
                        "cs": checksum,
                        "name": clean_name,
                        "size": data.len(),
                        "s": data.len(),
                        "mime": up.mime,
                    }),
                ),
                _ => {
                    let fallback_msg = match msg_type {
                        3 => "동영상",
                        5 => "음성메시지",
                        _ => clean_name,
                    };
                    (
                        fallback_msg,
                        serde_json::json!({
                            "url": up.url,
                            "k": up.key,
                            "cs": checksum,
                            "s": data.len(),
                            "mt": up.mime,
                        }),
                    )
                }
            };
            let extra_str = extra_val.to_string();
            let write_resp = self
                .write_message(chat_id, write_msg, msg_type, &extra_str)
                .await
                .with_context(|| {
                    format!(
                        "fallback HTTP media WRITE failed (rd={is_redirect}, type={msg_type})"
                    )
                })?;
            if let Ok(cl) = write_resp.get_document("chatLog") {
                return Ok(Some(cl.clone()));
            }
            let log_id = bson_i64(&write_resp, &["logId"]).unwrap_or(0);
            if log_id > 0 {
                let send_at = bson_i64(&write_resp, &["sendAt"]).unwrap_or(0);
                return Ok(Some(doc! {
                    "chatId": chat_id,
                    "logId": log_id,
                    "authorId": session.user_id,
                    "type": msg_type,
                    "message": write_msg,
                    "attachment": extra_str,
                    "sendAt": send_at,
                }));
            }
            return Ok(None);
        }

        if vhost.is_empty() {
            eprintln!(
                "[cutefish-kakao] SHIP response missing vhost: keys={keys:?} body={}",
                ship_resp.body
            );
            return Err(anyhow!("SHIP response missing vhost (keys={keys:?})"));
        }
        Err(anyhow!("SHIP response missing port (keys={keys:?})"))
    }

    pub fn close(self) {
        self.ping_task.abort();
        self.reader_task.abort();
    }
}

#[derive(Default)]
struct V2slPacketReader {
    buf: Vec<u8>,
}

impl V2slPacketReader {
    fn push_bytes(&mut self, chunk: &[u8]) {
        self.buf.extend_from_slice(chunk);
    }

    fn try_pop_packet(&mut self) -> Result<Option<LocoPacket>> {
        if self.buf.len() < HEADER_SIZE {
            return Ok(None);
        }
        let (_, _, _, _, body_len) = LocoPacket::decode_header(&self.buf[..HEADER_SIZE])?;
        let body_len = body_len as usize;
        if body_len > MAX_FRAME_SIZE {
            return Err(anyhow!("V2SL LOCO body too large: {body_len}"));
        }
        let total = HEADER_SIZE + body_len;
        if self.buf.len() < total {
            return Ok(None);
        }
        let pkt = LocoPacket::decode_with_body(&self.buf[..HEADER_SIZE], &self.buf[HEADER_SIZE..total])?;
        self.buf.drain(..total);
        Ok(Some(pkt))
    }

    async fn read_packet(
        &mut self,
        tcp: &mut TcpStream,
        v2sl: &V2slCipher,
        deadline: Instant,
    ) -> Result<LocoPacket> {
        loop {
            if let Some(pkt) = self.try_pop_packet()? {
                return Ok(pkt);
            }
            let mut size_buf = [0u8; 4];
            timeout_at(deadline, tcp.read_exact(&mut size_buf))
                .await
                .context("V2SL read header timeout")??;
            let frame_len = u32::from_le_bytes(size_buf) as usize;
            if frame_len > MAX_FRAME_SIZE {
                return Err(anyhow!("V2SL frame too large: {frame_len}"));
            }
            let mut frame = vec![0u8; frame_len];
            timeout_at(deadline, tcp.read_exact(&mut frame))
                .await
                .context("V2SL read frame timeout")??;
            let plain = v2sl.decrypt_payload(&frame)?;
            self.push_bytes(&plain);
        }
    }
}

#[allow(clippy::too_many_arguments)]
async fn upload_v2sl_post(
    vhost: &str,
    port: u16,
    user_id: i64,
    key: &str,
    chat_id: i64,
    data: &[u8],
    msg_type: i32,
    width: i32,
    height: i32,
    file_name: &str,
) -> Result<Option<Document>> {
    eprintln!(
        "[cutefish-kakao] V2SL upload start chat_id={chat_id} type={msg_type} size={} host={vhost}:{port}",
        data.len()
    );
    let timeout_secs = (60_u64 + (data.len() as u64 / (100 * 1024))).min(300);
    let deadline = Instant::now() + Duration::from_secs(timeout_secs);

    let mut tcp = tokio::time::timeout(Duration::from_secs(10), TcpStream::connect((vhost, port)))
        .await
        .context("upload TCP connect timeout")?
        .with_context(|| format!("upload TCP connect failed to {vhost}:{port}"))?;

    let v2sl = V2slCipher::new();
    let handshake = v2sl.build_handshake_packet()?;
    timeout_at(deadline, tcp.write_all(&handshake))
        .await
        .context("upload handshake write timeout")??;
    timeout_at(deadline, tcp.flush())
        .await
        .context("upload handshake flush timeout")??;

    let mut post_body = doc! {
        "k": key,
        "s": data.len() as i64,
        "t": msg_type,
        "u": user_id,
        "os": AGENT,
        "av": LOCO_APP_VERSION,
        "nt": NETWORK_TYPE,
        "mm": MCCMNC,
        "dt": 2_i32,
        "f": file_name,
        "c": chat_id,
        "mid": 1_i64,
        "ns": true,
    };
    if msg_type == 2 && width > 0 && height > 0 {
        post_body.insert("w", width);
        post_body.insert("h", height);
    }

    let post_pkt = LocoPacket::new(1, "POST", post_body);
    let post_enc = v2sl.encrypt_frame(&post_pkt.encode()?)?;
    timeout_at(deadline, tcp.write_all(&post_enc))
        .await
        .context("upload POST write timeout")??;
    timeout_at(deadline, tcp.flush())
        .await
        .context("upload POST flush timeout")??;

    let mut reader = V2slPacketReader::default();

    let post_resp = reader.read_packet(&mut tcp, &v2sl, deadline).await?;
    if post_resp.status() != 0 {
        return Err(anyhow!("POST rejected status={}", post_resp.status()));
    }

    let offset = bson_i64(&post_resp.body, &["o"])
        .unwrap_or(0)
        .clamp(0, data.len() as i64) as usize;
    eprintln!(
        "[cutefish-kakao] V2SL POST ok chat_id={chat_id} offset={offset} streaming={} bytes",
        data.len().saturating_sub(offset)
    );

    // Stream remaining file payload in 64KB encrypted V2SL frames
    if offset < data.len() {
        for chunk in data[offset..].chunks(64 * 1024) {
            let enc_chunk = v2sl.encrypt_frame(chunk)?;
            timeout_at(deadline, tcp.write_all(&enc_chunk))
                .await
                .context("upload payload write timeout")??;
        }
        timeout_at(deadline, tcp.flush())
            .await
            .context("upload payload flush timeout")??;
    }

    let complete_pkt = loop {
        let pkt = reader.read_packet(&mut tcp, &v2sl, deadline).await?;
        if pkt.method == "COMPLETE" {
            break pkt;
        }
    };
    let chat_log = complete_pkt.body.get_document("chatLog").ok().cloned();
    eprintln!(
        "[cutefish-kakao] V2SL COMPLETE chat_id={chat_id} status={} has_chatlog={}",
        complete_pkt.status(),
        chat_log.is_some()
    );
    if complete_pkt.status() != 0 {
        return Err(anyhow!(
            "upload completion failed status={}",
            complete_pkt.status()
        ));
    }
    let _ = tcp.shutdown().await;
    Ok(chat_log)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn v2sl_reader_handles_coalesced_and_split_packets() {
        let post = LocoPacket::new(
            1,
            "POST",
            doc! { "status": 0_i32, "o": 0_i64 },
        )
        .encode()
        .unwrap();
        let complete = LocoPacket::new(
            2,
            "COMPLETE",
            doc! { "status": 0_i32, "chatLog": { "logId": 99_i64 } },
        )
        .encode()
        .unwrap();

        let mut reader = V2slPacketReader::default();
        let mut combined = post.clone();
        combined.extend_from_slice(&complete);
        reader.push_bytes(&combined);

        let first = reader.try_pop_packet().unwrap().expect("expected POST");
        assert_eq!(first.method, "POST");
        assert_eq!(first.status(), 0);

        let second = reader.try_pop_packet().unwrap().expect("expected COMPLETE");
        assert_eq!(second.method, "COMPLETE");
        assert_eq!(
            bson_i64(second.body.get_document("chatLog").unwrap(), &["logId"]),
            Some(99)
        );
        assert!(reader.try_pop_packet().unwrap().is_none());

        // Split packet across two chunks
        reader.push_bytes(&complete[..15]);
        assert!(reader.try_pop_packet().unwrap().is_none());
        reader.push_bytes(&complete[15..]);
        let resplit = reader.try_pop_packet().unwrap().expect("expected reassembled COMPLETE");
        assert_eq!(resplit.method, "COMPLETE");
        assert!(reader.try_pop_packet().unwrap().is_none());
    }
}
