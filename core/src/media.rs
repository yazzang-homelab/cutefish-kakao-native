use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use anyhow::{anyhow, Context, Result};
use rand::RngCore;
use reqwest::header::{ACCEPT_LANGUAGE, AUTHORIZATION, CONTENT_TYPE, USER_AGENT as HDR_UA};
use reqwest::Client;
use serde_json::Value;
use sha1::{Digest, Sha1};

use crate::config::{SessionData, A_HEADER, LANGUAGE, USER_AGENT};
use crate::models::base_msg_type;

static TMP_FILE_COUNTER: AtomicU64 = AtomicU64::new(1);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HttpUploadResult {
    pub key: String,
    pub url: String,
    pub raw_path: String,
    pub mime: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MediaItem {
    pub url: String,
    pub thumbnail_url: String,
    pub ext: String,
    pub width: i32,
    pub height: i32,
    pub file_name: String,
    pub size: i64,
    pub duration: i32,
}

const B64_TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

pub fn base64_encode(input: &[u8]) -> String {
    if input.is_empty() {
        return String::new();
    }
    let mut out = String::with_capacity(((input.len() + 2) / 3) * 4);
    for chunk in input.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
        let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
        let triple = (b0 << 16) | (b1 << 8) | b2;
        out.push(B64_TABLE[((triple >> 18) & 0x3F) as usize] as char);
        out.push(B64_TABLE[((triple >> 12) & 0x3F) as usize] as char);
        if chunk.len() > 1 {
            out.push(B64_TABLE[((triple >> 6) & 0x3F) as usize] as char);
        } else {
            out.push('=');
        }
        if chunk.len() > 2 {
            out.push(B64_TABLE[(triple & 0x3F) as usize] as char);
        } else {
            out.push('=');
        }
    }
    out
}

pub fn base64_decode(input: &str) -> Result<Vec<u8>> {
    let mut clean: Vec<u8> = Vec::with_capacity(input.len());
    for b in input.bytes() {
        if !b.is_ascii_whitespace() {
            clean.push(b);
        }
    }
    if clean.is_empty() {
        return Ok(Vec::new());
    }
    if clean.len() % 4 != 0 {
        return Err(anyhow!("invalid base64 length"));
    }

    let mut out = Vec::with_capacity((clean.len() / 4) * 3);
    let chunks = clean.chunks_exact(4);
    let total_chunks = chunks.len();
    for (idx, chunk) in chunks.enumerate() {
        let mut vals = [0u8; 4];
        let mut pad = 0usize;
        for i in 0..4 {
            let b = chunk[i];
            if b == b'=' {
                if idx + 1 != total_chunks || i < 2 {
                    return Err(anyhow!("invalid base64 padding"));
                }
                pad += 1;
                vals[i] = 0;
            } else if pad > 0 {
                return Err(anyhow!("invalid base64 data after padding"));
            } else {
                vals[i] = match b {
                    b'A'..=b'Z' => b - b'A',
                    b'a'..=b'z' => b - b'a' + 26,
                    b'0'..=b'9' => b - b'0' + 52,
                    b'+' => 62,
                    b'/' => 63,
                    _ => return Err(anyhow!("invalid base64 character: {b}")),
                };
            }
        }
        let triple = ((vals[0] as u32) << 18)
            | ((vals[1] as u32) << 12)
            | ((vals[2] as u32) << 6)
            | (vals[3] as u32);
        out.push(((triple >> 16) & 0xFF) as u8);
        if pad < 2 {
            out.push(((triple >> 8) & 0xFF) as u8);
        }
        if pad == 0 {
            out.push((triple & 0xFF) as u8);
        }
    }
    Ok(out)
}

pub fn guess_mime(ext: &str, msg_type: i32) -> &'static str {
    let clean = ext.trim_start_matches('.').to_lowercase();
    match clean.as_str() {
        "jpg" | "jpeg" => "image/jpeg",
        "png" => "image/png",
        "gif" => "image/gif",
        "webp" => "image/webp",
        "mp4" => "video/mp4",
        "mov" => "video/quicktime",
        "webm" => "video/webm",
        "m4a" | "aac" => "audio/m4a",
        "mp3" => "audio/mpeg",
        "wav" => "audio/wav",
        "ogg" => "audio/ogg",
        "pdf" => "application/pdf",
        "txt" | "log" | "md" => "text/plain",
        "csv" => "text/csv",
        "json" => "application/json",
        "zip" => "application/zip",
        "doc" => "application/msword",
        "docx" => "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
        "xls" => "application/vnd.ms-excel",
        "xlsx" => "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
        "ppt" => "application/vnd.ms-powerpoint",
        "pptx" => "application/vnd.openxmlformats-officedocument.presentationml.presentation",
        _ => match msg_type {
            2 | 27 => "image/jpeg",
            3 => "video/mp4",
            5 | 12 => "audio/m4a",
            _ => "application/octet-stream",
        },
    }
}

pub fn build_multipart_upload_body(
    boundary: &str,
    attachment_type: &str,
    file_name: &str,
    file_mime: &str,
    data: &[u8],
) -> Vec<u8> {
    let clean_name: String = file_name
        .chars()
        .filter(|&c| c != '"' && c != '\r' && c != '\n')
        .collect();
    let safe_name = if clean_name.is_empty() {
        "file".to_string()
    } else {
        clean_name
    };

    let mut body = Vec::with_capacity(data.len() + 512);
    body.extend_from_slice(
        format!(
            "--{boundary}\r\nContent-Disposition: form-data; name=\"user_id\"\r\n\r\n0\r\n"
        )
        .as_bytes(),
    );
    body.extend_from_slice(
        format!(
            "--{boundary}\r\nContent-Disposition: form-data; name=\"attachment_type\"\r\n\r\n{attachment_type}\r\n"
        )
        .as_bytes(),
    );
    body.extend_from_slice(
        format!(
            "--{boundary}\r\nContent-Disposition: form-data; name=\"attachment\"; filename=\"{safe_name}\"\r\nContent-Type: {file_mime}\r\n\r\n"
        )
        .as_bytes(),
    );
    body.extend_from_slice(data);
    body.extend_from_slice(format!("\r\n--{boundary}--\r\n").as_bytes());
    body
}

pub fn parse_http_upload_path(raw_path: &str, dn_host: &str) -> Result<(String, String)> {
    let trimmed = raw_path.trim();
    if trimmed.is_empty() {
        return Err(anyhow!("empty upload response path"));
    }
    let clean_path = if trimmed.starts_with('/') {
        trimmed.to_string()
    } else {
        format!("/{trimmed}")
    };
    let stripped = clean_path
        .strip_prefix("/talkm/")
        .or_else(|| clean_path.strip_prefix("/talkv/"))
        .or_else(|| clean_path.strip_prefix("/talka/"))
        .or_else(|| clean_path.strip_prefix('/'))
        .unwrap_or(&clean_path);
    if stripped.is_empty() {
        return Err(anyhow!("missing media key in upload path: {clean_path}"));
    }
    let full_url = format!("{}{}", dn_host.trim_end_matches('/'), clean_path);
    Ok((stripped.to_string(), full_url))
}

pub async fn upload_media_http(
    client: &Client,
    session: &SessionData,
    msg_type: i32,
    file_name: &str,
    ext: &str,
    data: &[u8],
) -> Result<HttpUploadResult> {
    let (up_url, dn_host, attach_type) = match msg_type {
        3 => ("https://up-v.talk.kakao.com/upload", "https://dn-v.talk.kakao.com", "video/mp4"),
        5 => ("https://up-a.talk.kakao.com/upload", "https://dn-a.talk.kakao.com", "audio/m4a"),
        _ => ("https://up-m.talk.kakao.com/upload", "https://dn-m.talk.kakao.com", "image/jpeg"),
    };
    let file_mime = guess_mime(ext, msg_type);

    let mut rand_bytes = [0u8; 8];
    rand::thread_rng().fill_bytes(&mut rand_bytes);
    let boundary = format!("----CutefishKakao{}", hex::encode(rand_bytes));
    let body = build_multipart_upload_body(&boundary, attach_type, file_name, file_mime, data);

    let resp = client
        .post(up_url)
        .header(CONTENT_TYPE, format!("multipart/form-data; boundary={boundary}"))
        .header(AUTHORIZATION, session.auth_header())
        .header("A", A_HEADER)
        .header(HDR_UA, USER_AGENT)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .body(body)
        .send()
        .await
        .with_context(|| format!("HTTP upload POST failed ({up_url})"))?;

    let status = resp.status();
    let resp_text = resp.text().await.unwrap_or_default();
    if !status.is_success() {
        return Err(anyhow!("HTTP upload failed status={status}: {resp_text}"));
    }

    let raw_trimmed = resp_text.trim().to_string();
    let (key, url) = parse_http_upload_path(&raw_trimmed, dn_host)?;
    Ok(HttpUploadResult {
        key,
        url,
        raw_path: raw_trimmed,
        mime: file_mime.to_string(),
    })
}

pub fn detect_media_type(data: &[u8], file_ext: &str) -> (i32, String) {
    let ext = file_ext.trim_start_matches('.').to_lowercase();
    if data.len() >= 2 && data[0] == 0xFF && data[1] == 0xD8 {
        return (2, "jpg".into());
    }
    if data.len() >= 8 && &data[..8] == b"\x89PNG\r\n\x1a\n" {
        return (2, "png".into());
    }
    if data.len() >= 4 && &data[..4] == b"GIF8" {
        return (2, "gif".into());
    }
    if data.len() >= 12 && &data[..4] == b"RIFF" && &data[8..12] == b"WEBP" {
        return (2, "webp".into());
    }
    if data.len() >= 8 && &data[4..8] == b"ftyp" {
        return (3, if ext == "mov" { "mov" } else { "mp4" }.into());
    }
    if data.len() >= 4 && &data[..4] == b"\x1a\x45\xdf\xa3" {
        return (3, "webm".into());
    }
    match ext.as_str() {
        "jpg" | "jpeg" => (2, "jpg".into()),
        "png" => (2, "png".into()),
        "gif" => (2, "gif".into()),
        "webp" => (2, "webp".into()),
        "mp4" | "mov" | "avi" | "mkv" | "webm" => (3, ext),
        "m4a" | "aac" | "mp3" | "wav" | "ogg" => (5, ext),
        "" => (18, "bin".into()),
        _ => (18, ext),
    }
}

pub fn image_dimensions(data: &[u8]) -> Option<(i32, i32)> {
    if data.len() >= 24 && &data[..8] == b"\x89PNG\r\n\x1a\n" {
        let w = i32::from_be_bytes([data[16], data[17], data[18], data[19]]);
        let h = i32::from_be_bytes([data[20], data[21], data[22], data[23]]);
        return Some((w, h));
    }
    if data.len() >= 10 && (&data[..6] == b"GIF87a" || &data[..6] == b"GIF89a") {
        let w = u16::from_le_bytes([data[6], data[7]]) as i32;
        let h = u16::from_le_bytes([data[8], data[9]]) as i32;
        return Some((w, h));
    }
    if data.len() >= 25 && &data[..4] == b"RIFF" && &data[8..12] == b"WEBP" {
        let chunk = &data[12..16];
        if chunk == b"VP8X" && data.len() >= 30 {
            let w = 1 + ((data[24] as i32) | ((data[25] as i32) << 8) | ((data[26] as i32) << 16));
            let h = 1 + ((data[27] as i32) | ((data[28] as i32) << 8) | ((data[29] as i32) << 16));
            return Some((w, h));
        }
        if chunk == b"VP8 " && data.len() >= 30 && data[23] == 0x9D && data[24] == 0x01 && data[25] == 0x2A {
            let w = (u16::from_le_bytes([data[26], data[27]]) & 0x3FFF) as i32;
            let h = (u16::from_le_bytes([data[28], data[29]]) & 0x3FFF) as i32;
            return Some((w, h));
        }
        if chunk == b"VP8L" && data.len() >= 25 && data[20] == 0x2F {
            let bits = u32::from_le_bytes([data[21], data[22], data[23], data[24]]);
            let w = ((bits & 0x3FFF) + 1) as i32;
            let h = (((bits >> 14) & 0x3FFF) + 1) as i32;
            return Some((w, h));
        }
    }
    if data.len() >= 4 && data[0] == 0xFF && data[1] == 0xD8 {
        let mut i = 2;
        while i + 1 < data.len() {
            if data[i] != 0xFF {
                i += 1;
                continue;
            }
            let marker = data[i + 1];
            i += 2;
            if i + 2 > data.len() {
                return None;
            }
            if (0xC0..=0xCF).contains(&marker) && marker != 0xC4 && marker != 0xC8 && marker != 0xCC {
                if i + 7 > data.len() {
                    return None;
                }
                let h = ((data[i + 3] as i32) << 8) | (data[i + 4] as i32);
                let w = ((data[i + 5] as i32) << 8) | (data[i + 6] as i32);
                return Some((w, h));
            }
            let len = ((data[i] as usize) << 8) | (data[i + 1] as usize);
            if len < 2 {
                return None;
            }
            i += len;
        }
    }
    None
}

fn ext_from_mime(mt: &str) -> Option<&'static str> {
    let lower = mt.trim().to_lowercase();
    let base = lower.split(';').next().unwrap_or("").trim();
    match base {
        "image/jpeg" | "image/jpg" => Some("jpg"),
        "image/png" => Some("png"),
        "image/gif" => Some("gif"),
        "image/webp" => Some("webp"),
        "video/mp4" => Some("mp4"),
        "video/quicktime" => Some("mov"),
        "video/webm" => Some("webm"),
        "audio/m4a" | "audio/mp4" => Some("m4a"),
        "audio/mpeg" => Some("mp3"),
        "application/pdf" => Some("pdf"),
        _ => None,
    }
}

fn ext_from_path_or_url(s: &str) -> Option<String> {
    let clean = s.split(['?', '#']).next().unwrap_or(s).trim();
    let last = clean.rsplit('/').next().unwrap_or(clean);
    let ext = Path::new(last).extension().and_then(|e| e.to_str())?.trim();
    if ext.is_empty() || ext.len() > 10 || !ext.chars().all(|c| c.is_ascii_alphanumeric()) {
        return None;
    }
    Some(ext.to_lowercase())
}

fn json_i32(v: Option<&Value>) -> i32 {
    v.and_then(|x| x.as_i64())
        .and_then(|n| i32::try_from(n).ok())
        .unwrap_or(0)
}

fn json_i64(v: Option<&Value>) -> i64 {
    v.and_then(|x| x.as_i64()).unwrap_or(0)
}

fn json_str(v: Option<&Value>) -> &str {
    v.and_then(Value::as_str).unwrap_or("").trim()
}

pub fn parse_attachment_media_items(attachment: &str, msg_type: i32) -> Vec<MediaItem> {
    if attachment.trim().is_empty() {
        return Vec::new();
    }
    let Ok(v) = serde_json::from_str::<Value>(attachment) else {
        return Vec::new();
    };
    let btype = base_msg_type(msg_type);
    match btype {
        2 => {
            let k = json_str(v.get("k"));
            let thumb = json_str(v.get("thumbnailUrl")).to_string();
            let raw_url = json_str(v.get("url"));
            let url = if !raw_url.is_empty() {
                raw_url.to_string()
            } else if !k.is_empty() {
                format!("https://dn-m.talk.kakao.com/talkm/{k}")
            } else if !thumb.is_empty() {
                thumb.clone()
            } else {
                return Vec::new();
            };
            let ext = ext_from_mime(json_str(v.get("mt")))
                .map(String::from)
                .or_else(|| ext_from_path_or_url(json_str(v.get("name"))))
                .or_else(|| ext_from_path_or_url(k))
                .or_else(|| ext_from_path_or_url(&url))
                .unwrap_or_else(|| "jpg".to_string());
            vec![MediaItem {
                url,
                thumbnail_url: thumb,
                ext,
                width: json_i32(v.get("w")),
                height: json_i32(v.get("h")),
                file_name: json_str(v.get("name")).to_string(),
                size: json_i64(v.get("s").or_else(|| v.get("size"))),
                duration: 0,
            }]
        }
        27 => {
            let image_urls = v.get("imageUrls").and_then(Value::as_array);
            let thumb_urls = v.get("thumbnailUrls").and_then(Value::as_array);
            let kl = v.get("kl").and_then(Value::as_array);
            let wl = v.get("wl").and_then(Value::as_array);
            let hl = v.get("hl").and_then(Value::as_array);
            let sl = v.get("sl").and_then(Value::as_array);
            let mtl = v.get("mtl").and_then(Value::as_array);

            let count = [
                image_urls.map(|a| a.len()).unwrap_or(0),
                kl.map(|a| a.len()).unwrap_or(0),
                thumb_urls.map(|a| a.len()).unwrap_or(0),
            ]
            .into_iter()
            .max()
            .unwrap_or(0);

            let mut items = Vec::with_capacity(count);
            for i in 0..count {
                let k = kl.and_then(|a| a.get(i)).and_then(Value::as_str).unwrap_or("").trim();
                let img = image_urls
                    .and_then(|a| a.get(i))
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .trim();
                let thumb = thumb_urls
                    .and_then(|a| a.get(i))
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .trim()
                    .to_string();
                let url = if !img.is_empty() {
                    img.to_string()
                } else if !k.is_empty() {
                    format!("https://dn-m.talk.kakao.com/talkm/{k}")
                } else if !thumb.is_empty() {
                    thumb.clone()
                } else {
                    continue;
                };
                let mt = mtl.and_then(|a| a.get(i)).and_then(Value::as_str).unwrap_or("");
                let ext = ext_from_mime(mt)
                    .map(String::from)
                    .or_else(|| ext_from_path_or_url(k))
                    .or_else(|| ext_from_path_or_url(&url))
                    .unwrap_or_else(|| "jpg".to_string());
                items.push(MediaItem {
                    url,
                    thumbnail_url: thumb,
                    ext,
                    width: json_i32(wl.and_then(|a| a.get(i))),
                    height: json_i32(hl.and_then(|a| a.get(i))),
                    file_name: String::new(),
                    size: json_i64(sl.and_then(|a| a.get(i))),
                    duration: 0,
                });
            }
            items
        }
        6 | 12 | 20 | 22 | 25 => {
            let raw_url = json_str(v.get("url"));
            let path = json_str(v.get("path").or_else(|| v.get("emoticonItemPath")));
            let url = if !raw_url.is_empty() {
                raw_url.to_string()
            } else if !path.is_empty() {
                if path.starts_with("http://") || path.starts_with("https://") {
                    path.to_string()
                } else {
                    format!("https://item.kakaocdn.net/dw/{}", path.trim_start_matches('/'))
                }
            } else {
                return Vec::new();
            };
            let ext = ext_from_path_or_url(path)
                .or_else(|| ext_from_path_or_url(&url))
                .unwrap_or_else(|| if btype == 12 { "png" } else { "webp" }.to_string());
            let label = json_str(v.get("alt").or_else(|| v.get("name"))).to_string();
            vec![MediaItem {
                url,
                thumbnail_url: String::new(),
                ext,
                width: json_i32(v.get("w").or_else(|| v.get("width"))),
                height: json_i32(v.get("h").or_else(|| v.get("height"))),
                file_name: label,
                size: 0,
                duration: 0,
            }]
        }
        3 => {
            let tk = json_str(v.get("tk").or_else(|| v.get("tkh")));
            let raw_url = json_str(v.get("url").or_else(|| v.get("urlh")));
            let url = if !raw_url.is_empty() {
                raw_url.to_string()
            } else if !tk.is_empty() {
                format!("https://dn-v.talk.kakao.com/talkv/{tk}")
            } else {
                return Vec::new();
            };
            let ext = ext_from_path_or_url(tk)
                .or_else(|| ext_from_path_or_url(&url))
                .unwrap_or_else(|| "mp4".to_string());
            vec![MediaItem {
                url,
                thumbnail_url: json_str(v.get("thumbnailUrl")).to_string(),
                ext,
                width: json_i32(v.get("w").or_else(|| v.get("wh"))),
                height: json_i32(v.get("h").or_else(|| v.get("hh"))),
                file_name: json_str(v.get("name")).to_string(),
                size: json_i64(v.get("s").or_else(|| v.get("sh"))),
                duration: json_i32(v.get("d").or_else(|| v.get("dh"))),
            }]
        }
        5 => {
            let k = json_str(v.get("k"));
            let raw_url = json_str(v.get("url"));
            let url = if !raw_url.is_empty() {
                raw_url.to_string()
            } else if !k.is_empty() {
                format!("https://dn-a.talk.kakao.com/talka/{k}")
            } else {
                return Vec::new();
            };
            let ext = ext_from_path_or_url(k)
                .or_else(|| ext_from_path_or_url(&url))
                .unwrap_or_else(|| "m4a".to_string());
            vec![MediaItem {
                url,
                thumbnail_url: String::new(),
                ext,
                width: 0,
                height: 0,
                file_name: String::new(),
                size: json_i64(v.get("s").or_else(|| v.get("size"))),
                duration: json_i32(v.get("d")),
            }]
        }
        18 => {
            let k = json_str(v.get("k"));
            let raw_url = json_str(v.get("url"));
            let url = if !raw_url.is_empty() {
                raw_url.to_string()
            } else if !k.is_empty() {
                format!("https://dn-m.talk.kakao.com/talkm/{k}")
            } else {
                return Vec::new();
            };
            let file_name = json_str(v.get("name")).to_string();
            let ext = ext_from_path_or_url(&file_name)
                .or_else(|| ext_from_path_or_url(k))
                .or_else(|| ext_from_path_or_url(&url))
                .unwrap_or_else(|| "bin".to_string());
            vec![MediaItem {
                url,
                thumbnail_url: String::new(),
                ext,
                width: 0,
                height: 0,
                file_name,
                size: json_i64(v.get("size").or_else(|| v.get("s"))),
                duration: 0,
            }]
        }
        _ => Vec::new(),
    }
}

pub fn parse_attachment_media(attachment: &str, msg_type: i32) -> Option<(String, String)> {
    parse_attachment_media_items(attachment, msg_type)
        .into_iter()
        .next()
        .map(|item| (item.url, item.ext))
}

pub fn cached_media_path(cache_dir: &Path, url: &str, ext: &str) -> PathBuf {
    let mut h = Sha1::new();
    h.update(url.as_bytes());
    let hex_key = hex::encode(h.finalize());
    let clean_ext: String = ext
        .chars()
        .filter(|c| c.is_ascii_alphanumeric())
        .take(10)
        .collect();
    let suffix = if clean_ext.is_empty() { "dat" } else { &clean_ext };
    cache_dir.join("media").join(format!("{hex_key}.{suffix}"))
}

fn validate_kakao_media_host(url: &str) -> Result<()> {
    let parsed = reqwest::Url::parse(url).context("invalid media URL")?;
    let host = parsed.host_str().unwrap_or("");
    if host != "kakao.com"
        && !host.ends_with(".kakao.com")
        && !host.ends_with(".kakaocdn.net")
    {
        return Err(anyhow!("blocked non-Kakao media host: {host}"));
    }
    Ok(())
}

async fn write_atomic_file(target: &Path, bytes: &[u8]) -> Result<()> {
    let uniq = TMP_FILE_COUNTER.fetch_add(1, Ordering::Relaxed);
    let tmp = target.with_extension(format!("part.{}.{}", std::process::id(), uniq));
    if let Err(e) = tokio::fs::write(&tmp, bytes).await {
        let _ = tokio::fs::remove_file(&tmp).await;
        return Err(e.into());
    }
    if let Err(e) = tokio::fs::rename(&tmp, target).await {
        let _ = tokio::fs::remove_file(&tmp).await;
        return Err(e.into());
    }
    Ok(())
}

pub async fn download_public_media_cached(
    client: &Client,
    cache_dir: &Path,
    url: &str,
    ext: &str,
) -> std::result::Result<PathBuf, (u16, anyhow::Error)> {
    let target = cached_media_path(cache_dir, url, ext);
    if tokio::fs::metadata(&target)
        .await
        .map(|m| m.len() > 0)
        .unwrap_or(false)
    {
        return Ok(target);
    }

    if let Err(e) = validate_kakao_media_host(url) {
        return Err((0, e));
    }

    if let Some(parent) = target.parent() {
        if let Err(e) = tokio::fs::create_dir_all(parent).await {
            return Err((0, e.into()));
        }
    }

    let resp = client
        .get(url)
        .header(HDR_UA, USER_AGENT)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .send()
        .await
        .map_err(|e| (0, anyhow!("media HTTP GET failed: {e}")))?;

    let status = resp.status();
    if !status.is_success() {
        return Err((
            status.as_u16(),
            anyhow!("media download HTTP {}", status),
        ));
    }

    let bytes = resp
        .bytes()
        .await
        .map_err(|e| (0, anyhow!("media body read failed: {e}")))?;
    if bytes.is_empty() {
        return Err((0, anyhow!("empty media body")));
    }

    write_atomic_file(&target, &bytes)
        .await
        .map_err(|e| (0, e))?;
    Ok(target)
}

pub async fn download_media_cached(
    client: &Client,
    session: &SessionData,
    cache_dir: &Path,
    url: &str,
    ext: &str,
) -> Result<PathBuf> {
    let target = cached_media_path(cache_dir, url, ext);
    if tokio::fs::metadata(&target)
        .await
        .map(|m| m.len() > 0)
        .unwrap_or(false)
    {
        return Ok(target);
    }

    validate_kakao_media_host(url)?;

    if let Some(parent) = target.parent() {
        tokio::fs::create_dir_all(parent).await?;
    }

    let resp = client
        .get(url)
        .header(AUTHORIZATION, session.auth_header())
        .header("A", A_HEADER)
        .header(HDR_UA, USER_AGENT)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .send()
        .await
        .context("media HTTP GET failed")?;

    if !resp.status().is_success() {
        return Err(anyhow!("media download HTTP {}", resp.status()));
    }
    let bytes = resp.bytes().await?;
    if bytes.is_empty() {
        return Err(anyhow!("empty media body"));
    }
    write_atomic_file(&target, &bytes).await?;
    Ok(target)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_http_upload_path_extracts_key_and_url() {
        let (key, url) = parse_http_upload_path(
            "/talkm/abc/def/i_123.png\n",
            "https://dn-m.talk.kakao.com",
        )
        .unwrap();
        assert_eq!(key, "abc/def/i_123.png");
        assert_eq!(url, "https://dn-m.talk.kakao.com/talkm/abc/def/i_123.png");

        let (vkey, vurl) =
            parse_http_upload_path("talkv/xyz/v.mp4", "https://dn-v.talk.kakao.com").unwrap();
        assert_eq!(vkey, "xyz/v.mp4");
        assert_eq!(vurl, "https://dn-v.talk.kakao.com/talkv/xyz/v.mp4");

        assert!(parse_http_upload_path("   ", "https://dn-m.talk.kakao.com").is_err());
    }

    #[test]
    fn multipart_upload_body_formats_expected_fields() {
        let body = build_multipart_upload_body(
            "----TestBoundary",
            "image/jpeg",
            "shot\"1\n.png",
            "image/png",
            b"PNGDATA",
        );
        let text = String::from_utf8_lossy(&body);
        assert!(text.contains("name=\"user_id\"\r\n\r\n0\r\n"));
        assert!(text.contains("name=\"attachment_type\"\r\n\r\nimage/jpeg\r\n"));
        assert!(text.contains("filename=\"shot1.png\"\r\nContent-Type: image/png\r\n\r\nPNGDATA\r\n"));
        assert!(text.ends_with("------TestBoundary--\r\n"));
    }

    #[test]
    fn base64_roundtrip_handles_all_padding_cases() {
        for sample in [
            b"".as_slice(),
            b"a",
            b"ab",
            b"abc",
            b"hello world!\x00\xff\x80",
            b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR",
        ] {
            let enc = base64_encode(sample);
            let dec = base64_decode(&enc).unwrap();
            assert_eq!(dec, sample);
        }
        assert_eq!(base64_encode(b"Man"), "TWFu");
        assert_eq!(base64_encode(b"Ma"), "TWE=");
        assert_eq!(base64_encode(b"M"), "TQ==");
        assert!(base64_decode("A").is_err());
        assert!(base64_decode("A==B").is_err());
        assert!(base64_decode("TW*u").is_err());
    }

    #[test]
    fn image_dimensions_parses_gif_and_webp() {
        let mut gif = b"GIF89a".to_vec();
        gif.extend_from_slice(&320u16.to_le_bytes());
        gif.extend_from_slice(&240u16.to_le_bytes());
        assert_eq!(image_dimensions(&gif), Some((320, 240)));

        let mut vp8x = Vec::new();
        vp8x.extend_from_slice(b"RIFF\x00\x00\x00\x00WEBPVP8X");
        vp8x.extend_from_slice(&[0u8; 8]); // chunk size (4) + flags (4)
        // width-1 = 639 (0x27f), height-1 = 479 (0x1df)
        vp8x.extend_from_slice(&[0x7f, 0x02, 0x00, 0xdf, 0x01, 0x00]);
        assert_eq!(detect_media_type(&vp8x, ""), (2, "webp".into()));
        assert_eq!(image_dimensions(&vp8x), Some((640, 480)));
    }

    #[test]
    fn parse_attachment_media_items_supports_all_real_shapes() {
        let p2 = r#"{"k":"abc/i.png","w":220,"h":220,"s":52780,"mt":"image/png","thumbnailUrl":"https://talk.kakaocdn.net/dna/t","url":"https://talk.kakaocdn.net/dna/o"}"#;
        let items2 = parse_attachment_media_items(p2, 2);
        assert_eq!(items2.len(), 1);
        assert_eq!(items2[0].url, "https://talk.kakaocdn.net/dna/o");
        assert_eq!(items2[0].thumbnail_url, "https://talk.kakaocdn.net/dna/t");
        assert_eq!(items2[0].ext, "png");
        assert_eq!((items2[0].width, items2[0].height), (220, 220));

        let p27 = r#"{"kl":["k1","k2"],"wl":[800,1000],"hl":[600,750],"mtl":["image/jpeg","image/png"],"sl":[100,200],"imageUrls":["https://talk.kakaocdn.net/dna/1","https://talk.kakaocdn.net/dna/2"],"thumbnailUrls":["https://talk.kakaocdn.net/dna/t1","https://talk.kakaocdn.net/dna/t2"]}"#;
        let items27 = parse_attachment_media_items(p27, 27);
        assert_eq!(items27.len(), 2);
        assert_eq!(items27[0].ext, "jpg");
        assert_eq!(items27[1].ext, "png");
        assert_eq!(items27[1].width, 1000);

        let p20 = r#"{"path":"4407130.emot_011.webp","alt":"카카오 이모티콘"}"#;
        let items20 = parse_attachment_media_items(p20, 20);
        assert_eq!(items20.len(), 1);
        assert_eq!(items20[0].url, "https://item.kakaocdn.net/dw/4407130.emot_011.webp");
        assert_eq!(items20[0].ext, "webp");

        let p3 = r#"{"tk":"x/v.mp4","url":"https://talk.kakaocdn.net/dna/v","s":4238873,"d":35,"w":406,"h":720}"#;
        let items3 = parse_attachment_media_items(p3, 3);
        assert_eq!(items3.len(), 1);
        assert_eq!(items3[0].ext, "mp4");
        assert_eq!(items3[0].duration, 35);

        let p18 = r#"{"k":"x/doc.pptx","name":"AI_초안.pptx","size":674128,"url":"https://talk.kakaocdn.net/dna/doc"}"#;
        let items18 = parse_attachment_media_items(p18, 18);
        assert_eq!(items18.len(), 1);
        assert_eq!(items18[0].ext, "pptx");
        assert_eq!(items18[0].file_name, "AI_초안.pptx");
        assert_eq!(items18[0].size, 674128);
    }
}
