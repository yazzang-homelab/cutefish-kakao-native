use std::path::{Path, PathBuf};

use anyhow::{anyhow, Context, Result};
use reqwest::header::{ACCEPT_LANGUAGE, AUTHORIZATION, USER_AGENT as HDR_UA};
use reqwest::Client;
use sha1::{Digest, Sha1};

use crate::config::{SessionData, A_HEADER, LANGUAGE, USER_AGENT};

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

pub fn parse_attachment_media(attachment: &str, msg_type: i32) -> Option<(String, String)> {
    if attachment.trim().is_empty() {
        return None;
    }
    let v: serde_json::Value = serde_json::from_str(attachment).ok()?;
    let default_ext = match msg_type {
        2 | 27 => "jpg",
        3 => "mp4",
        12 => "m4a",
        14 => "gif",
        _ => "dat",
    };

    if let Some(url) = v.get("url").and_then(|u| u.as_str()).filter(|s| !s.is_empty()) {
        let ext = v
            .get("name")
            .and_then(|n| n.as_str())
            .and_then(|n| Path::new(n).extension().and_then(|e| e.to_str()))
            .filter(|e| !e.is_empty())
            .unwrap_or(default_ext)
            .to_lowercase();
        return Some((url.to_string(), ext));
    }

    if let Some(k) = v.get("k").and_then(|k| k.as_str()).filter(|s| !s.is_empty()) {
        let url = format!("https://dn-m.talk.kakao.com/talkm/{k}");
        let ext = k
            .rsplit('/')
            .next()
            .and_then(|name| Path::new(name).extension().and_then(|e| e.to_str()))
            .filter(|e| !e.is_empty())
            .unwrap_or(default_ext)
            .to_lowercase();
        return Some((url, ext));
    }
    None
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

pub async fn download_media_cached(
    client: &Client,
    session: &SessionData,
    cache_dir: &Path,
    url: &str,
    ext: &str,
) -> Result<PathBuf> {
    let target = cached_media_path(cache_dir, url, ext);
    if target.exists() {
        return Ok(target);
    }

    let parsed = reqwest::Url::parse(url).context("invalid media URL")?;
    let host = parsed.host_str().unwrap_or("");
    if host != "kakao.com"
        && !host.ends_with(".kakao.com")
        && !host.ends_with(".kakaocdn.net")
    {
        return Err(anyhow!("blocked non-Kakao media host: {host}"));
    }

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
    let tmp = target.with_extension("part");
    tokio::fs::write(&tmp, &bytes).await?;
    tokio::fs::rename(&tmp, &target).await?;
    Ok(target)
}
