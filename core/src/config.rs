use std::fmt;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};

use anyhow::{Context, Result};
use rand::RngCore;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha512};

pub const AGENT: &str = "android";
pub const APP_VERSION: &str = "26.8.2";
pub const LOCO_APP_VERSION: &str = "25.9.2";
pub const OS_VERSION: &str = "13";
pub const API_LEVEL: &str = "33";
pub const LANGUAGE: &str = "ko";
pub const PROTOCOL_VERSION: &str = "1";
pub const NETWORK_TYPE: i32 = 0;
pub const MCCMNC: &str = "45006";
pub const DEFAULT_DEVICE_MODEL: &str = "SM-X700";

pub const USER_AGENT: &str = "KT/26.8.2 An/13 ko";
pub const A_HEADER: &str = "android/26.8.2/ko";

/// Computes Android 26.8.2 X-VC header value:
/// SHA-512("ALBUS|KT/26.8.2 An/13 ko|IAN|{email}|SEOGI"), first 16 lowercase hex chars.
pub fn calculate_xvc(email: &str) -> String {
    let input = format!("ALBUS|{USER_AGENT}|IAN|{email}|SEOGI");
    let digest = Sha512::digest(input.as_bytes());
    let hex_str = hex::encode(digest);
    hex_str[..16].to_string()
}

pub fn default_config_dir() -> PathBuf {
    dirs::config_dir()
        .unwrap_or_else(|| PathBuf::from("."))
        .join("cutefish-kakao")
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DeviceIdentity {
    pub device_uuid: String,
    pub device_name: String,
}

impl DeviceIdentity {
    pub fn generate(device_name: &str) -> Self {
        let mut bytes = [0u8; 32];
        rand::thread_rng().fill_bytes(&mut bytes);
        Self {
            device_uuid: hex::encode(bytes),
            device_name: if device_name.trim().is_empty() {
                DEFAULT_DEVICE_MODEL.to_string()
            } else {
                device_name.trim().to_string()
            },
        }
    }

    pub fn load_or_create(config_dir: &Path) -> Result<Self> {
        let path = config_dir.join("device.json");
        if path.exists() {
            let text = fs::read_to_string(&path)
                .with_context(|| format!("failed reading {}", path.display()))?;
            if let Ok(parsed) = serde_json::from_str::<Self>(&text) {
                if parsed.device_uuid.len() == 64 {
                    return Ok(parsed);
                }
            }
        }
        let created = Self::generate(DEFAULT_DEVICE_MODEL);
        created.save(config_dir)?;
        Ok(created)
    }

    pub fn save(&self, config_dir: &Path) -> Result<()> {
        let path = config_dir.join("device.json");
        let bytes = serde_json::to_vec_pretty(self)?;
        write_secret_file(&path, &bytes)
    }
}

#[derive(Clone, Serialize, Deserialize)]
pub struct SessionData {
    pub user_id: i64,
    pub account_id: i64,
    pub email: String,
    pub nickname: String,
    pub access_token: String,
    pub refresh_token: String,
    pub device_uuid: String,
    pub device_name: String,
    pub last_token_id: i64,
    pub lbk: i64,
}

impl fmt::Debug for SessionData {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("SessionData")
            .field("user_id", &self.user_id)
            .field("account_id", &self.account_id)
            .field("email", &"<redacted>")
            .field("access_token", &"<redacted>")
            .field("refresh_token", &"<redacted>")
            .field("device_name", &self.device_name)
            .field("last_token_id", &self.last_token_id)
            .field("lbk", &self.lbk)
            .finish()
    }
}

impl SessionData {
    pub fn auth_header(&self) -> String {
        format!("{}-{}", self.access_token, self.device_uuid)
    }

    pub fn load(config_dir: &Path) -> Result<Option<Self>> {
        let path = config_dir.join("session.json");
        if !path.exists() {
            return Ok(None);
        }
        let text = fs::read_to_string(&path)
            .with_context(|| format!("failed reading {}", path.display()))?;
        let parsed = serde_json::from_str::<Self>(&text)
            .with_context(|| format!("invalid session json in {}", path.display()))?;
        Ok(Some(parsed))
    }

    pub fn save(&self, config_dir: &Path) -> Result<()> {
        let path = config_dir.join("session.json");
        let bytes = serde_json::to_vec_pretty(self)?;
        write_secret_file(&path, &bytes)
    }

    pub fn delete(config_dir: &Path) -> Result<()> {
        let path = config_dir.join("session.json");
        if path.exists() {
            fs::remove_file(&path)?;
        }
        Ok(())
    }
}

pub fn write_secret_file(path: &Path, bytes: &[u8]) -> Result<()> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    let tmp = path.with_extension("tmp");
    {
        let mut f = OpenOptions::new()
            .create(true)
            .write(true)
            .truncate(true)
            .mode(0o600)
            .open(&tmp)?;
        f.set_permissions(fs::Permissions::from_mode(0o600))?;
        f.write_all(bytes)?;
        f.sync_all()?;
    }
    fs::rename(&tmp, path)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn xvc_matches_verified_26_8_2_formula() {
        let xvc = calculate_xvc("user@example.com");
        assert_eq!(xvc.len(), 16);
        assert!(xvc.chars().all(|c| c.is_ascii_hexdigit() && !c.is_uppercase()));

        // Independent recomputation check
        let expected_input = "ALBUS|KT/26.8.2 An/13 ko|IAN|user@example.com|SEOGI";
        let full = hex::encode(Sha512::digest(expected_input.as_bytes()));
        assert_eq!(xvc, &full[..16]);
        assert_ne!(xvc, calculate_xvc("other@example.com"));
    }

    #[test]
    fn session_debug_redacts_tokens() {
        let s = SessionData {
            user_id: 123,
            account_id: 456,
            email: "secret@example.com".into(),
            nickname: "Tester".into(),
            access_token: "top_secret_access_token".into(),
            refresh_token: "top_secret_refresh_token".into(),
            device_uuid: "a".repeat(64),
            device_name: "SM-X700".into(),
            last_token_id: 0,
            lbk: 0,
        };
        let dbg = format!("{s:?}");
        assert!(!dbg.contains("top_secret_access_token"));
        assert!(!dbg.contains("top_secret_refresh_token"));
        assert!(!dbg.contains("secret@example.com"));
    }
}
