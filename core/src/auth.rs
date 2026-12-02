use std::time::Duration;

use anyhow::{anyhow, Context, Result};
use reqwest::header::{ACCEPT, ACCEPT_LANGUAGE, AUTHORIZATION, CONTENT_TYPE, USER_AGENT as HDR_UA};
use reqwest::Client;
use serde_json::{json, Value};
use tokio::sync::watch;

use crate::config::{
    calculate_xvc, API_LEVEL, A_HEADER, DEFAULT_DEVICE_MODEL, LANGUAGE, USER_AGENT,
};
use crate::config::{DeviceIdentity, SessionData};
use crate::models::FriendInfo;

const BASE_URL: &str = "https://katalk.kakao.com";

#[derive(Debug)]
pub enum LoginOutcome {
    Success(SessionData),
    NeedsPasscode,
    BadCredentials(i64),
    Error(i64, String),
}

#[derive(Debug, Clone)]
pub struct PasscodeInfo {
    pub passcode: String,
    pub remaining_seconds: u32,
}

#[derive(Debug, Clone)]
pub struct MyProfile {
    pub user_id: i64,
    pub nickname: String,
    pub status_message: String,
}

pub fn build_http_client() -> Result<Client> {
    Client::builder()
        .timeout(Duration::from_secs(20))
        .build()
        .context("failed to build HTTPS client")
}

/// Checks whether `model_name` is on Kakao's Android subdevice allowlist.
/// Note: Kakao returns HTTP 415 if Content-Type is omitted even on GET!
pub async fn check_allowlist(client: &Client, model_name: &str) -> Result<bool> {
    let encoded: String = model_name
        .bytes()
        .flat_map(|b| match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' => vec![b as char],
            _ => format!("%{:02X}", b).chars().collect(),
        })
        .collect();
    let url = format!("{BASE_URL}/android/account/allowlist.json?model_name={encoded}");
    let resp = client
        .get(&url)
        .header(CONTENT_TYPE, "application/x-www-form-urlencoded")
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .send()
        .await
        .context("allowlist request failed")?;
    let status = resp.status();
    let body: Value = resp
        .json()
        .await
        .with_context(|| format!("allowlist response parse failed (HTTP {status})"))?;
    Ok(body
        .get("allowlisted")
        .and_then(Value::as_bool)
        .unwrap_or(false))
}

pub async fn login(
    client: &Client,
    email: &str,
    password: &str,
    device: &DeviceIdentity,
) -> Result<LoginOutcome> {
    let model = if device.device_name.is_empty() {
        DEFAULT_DEVICE_MODEL
    } else {
        device.device_name.as_str()
    };

    if let Ok(allowed) = check_allowlist(client, model).await {
        if !allowed {
            return Ok(LoginOutcome::Error(
                -1,
                format!("허용되지 않은 기기 모델입니다: {model} (예: SM-X700 사용 권장)"),
            ));
        }
    }

    let xvc = calculate_xvc(email);
    let form = [
        ("password", password),
        ("device_name", model),
        ("forced", "false"),
        ("permanent", "true"),
        ("email", email),
        ("device_uuid", device.device_uuid.as_str()),
    ];

    let resp = client
        .post(format!("{BASE_URL}/android/account/login.json"))
        .header("X-VC", xvc)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .header(ACCEPT, "application/json")
        .form(&form)
        .send()
        .await
        .context("login.json request failed")?;

    let http_code = resp.status();
    let text = resp.text().await.context("failed reading login.json body")?;
    let val: Value = serde_json::from_str(&text)
        .with_context(|| format!("login.json invalid JSON (HTTP {http_code})"))?;

    let status = val.get("status").and_then(Value::as_i64).unwrap_or(-9999);
    match status {
        0 => {
            let user_id = val.get("userId").and_then(Value::as_i64).unwrap_or(0);
            let account_id = val.get("accountId").and_then(Value::as_i64).unwrap_or(0);
            let access_token = val
                .get("access_token")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let refresh_token = val
                .get("refresh_token")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let display_id = val
                .get("displayAccountId")
                .and_then(Value::as_str)
                .unwrap_or(email)
                .to_string();
            if user_id == 0 || access_token.is_empty() {
                return Err(anyhow!("login.json returned status 0 but missing userId or access_token"));
            }
            Ok(LoginOutcome::Success(SessionData {
                user_id,
                account_id,
                email: email.to_string(),
                nickname: display_id,
                access_token,
                refresh_token,
                device_uuid: device.device_uuid.clone(),
                device_name: model.to_string(),
                last_token_id: 0,
                lbk: 0,
            }))
        }
        -100 => Ok(LoginOutcome::NeedsPasscode),
        12 | 30 => Ok(LoginOutcome::BadCredentials(status)),
        other => {
            let msg = val
                .get("message")
                .or_else(|| val.get("msg"))
                .and_then(Value::as_str)
                .unwrap_or("로그인에 실패했습니다")
                .to_string();
            Ok(LoginOutcome::Error(other, msg))
        }
    }
}

pub async fn generate_passcode(
    client: &Client,
    email: &str,
    password: &str,
    device: &DeviceIdentity,
) -> Result<PasscodeInfo> {
    let xvc = calculate_xvc(email);
    let body = json!({
        "email": email,
        "password": password,
        "permanent": true,
        "device": {
            "name": device.device_name,
            "uuid": device.device_uuid,
            "model": device.device_name,
            "osVersion": API_LEVEL,
        }
    });

    let resp = client
        .post(format!("{BASE_URL}/android/account/passcodeLogin/generate"))
        .header("X-VC", xvc)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .json(&body)
        .send()
        .await
        .context("passcodeLogin/generate failed")?;

    let val: Value = resp.json().await.context("passcodeLogin/generate parse failed")?;
    let status = val.get("status").and_then(Value::as_i64).unwrap_or(0);
    if status != 0 {
        let msg = val
            .get("message")
            .and_then(Value::as_str)
            .unwrap_or("인증번호 생성 실패");
        return Err(anyhow!("passcode generate failed (status={status}): {msg}"));
    }

    let passcode = val
        .get("passcode")
        .and_then(Value::as_str)
        .ok_or_else(|| anyhow!("missing passcode in generate response"))?
        .to_string();
    let remaining_seconds = val
        .get("remainingSeconds")
        .and_then(Value::as_u64)
        .unwrap_or(180) as u32;

    Ok(PasscodeInfo {
        passcode,
        remaining_seconds,
    })
}

pub async fn cancel_register_device(
    client: &Client,
    email: &str,
    password: &str,
    device_uuid: &str,
) {
    let xvc = calculate_xvc(email);
    let body = json!({
        "email": email,
        "password": password,
        "device": {
            "uuid": device_uuid,
        }
    });
    let _ = client
        .post(format!("{BASE_URL}/android/account/passcodeLogin/cancel"))
        .header("X-VC", xvc)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .json(&body)
        .send()
        .await;
}

/// Polls `passcodeLogin/registerDevice` until approved (`Ok(true)`), rejected (`Ok(false)`),
/// or cancelled via `cancel_rx`.
pub async fn poll_register_device(
    client: &Client,
    email: &str,
    password: &str,
    device_uuid: &str,
    mut cancel_rx: watch::Receiver<bool>,
) -> Result<bool> {
    let xvc = calculate_xvc(email);
    let body = json!({
        "email": email,
        "password": password,
        "device": {
            "uuid": device_uuid,
        }
    });

    loop {
        if *cancel_rx.borrow() {
            cancel_register_device(client, email, password, device_uuid).await;
            return Ok(false);
        }

        let resp = client
            .post(format!("{BASE_URL}/android/account/passcodeLogin/registerDevice"))
            .header("X-VC", xvc.as_str())
            .header(HDR_UA, USER_AGENT)
            .header("A", A_HEADER)
            .header(ACCEPT_LANGUAGE, LANGUAGE)
            .json(&body)
            .send()
            .await
            .context("passcodeLogin/registerDevice request failed")?;

        let val: Value = resp
            .json()
            .await
            .context("passcodeLogin/registerDevice parse failed")?;
        let status = val.get("status").and_then(Value::as_i64).unwrap_or(-9999);
        if status == 0 {
            return Ok(true);
        }
        if status != -100 {
            let msg = val
                .get("message")
                .and_then(Value::as_str)
                .unwrap_or("기기 등록이 거부되었거나 만료되었습니다");
            return Err(anyhow!("기기 등록 실패 (status={status}): {msg}"));
        }

        let remain = val.get("remainingSeconds").and_then(Value::as_i64).unwrap_or(0);
        let interval = val
            .get("nextRequestIntervalInSeconds")
            .and_then(Value::as_i64)
            .unwrap_or(3)
            .clamp(1, 15);
        if remain <= 0 {
            cancel_register_device(client, email, password, device_uuid).await;
            return Ok(false);
        }

        tokio::select! {
            _ = tokio::time::sleep(Duration::from_secs(interval as u64)) => {},
            _ = cancel_rx.changed() => {
                if *cancel_rx.borrow() {
                    cancel_register_device(client, email, password, device_uuid).await;
                    return Ok(false);
                }
            }
        }
    }
}

pub async fn refresh_oauth_token(client: &Client, session: &mut SessionData) -> Result<bool> {
    if session.refresh_token.is_empty() {
        return Ok(false);
    }
    let body = json!({
        "access_token": session.access_token,
        "refresh_token": session.refresh_token,
        "grant_type": "refresh_token",
    });

    let resp = client
        .post(format!("{BASE_URL}/android/account/oauth2_token.json"))
        .header(AUTHORIZATION, session.auth_header())
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .json(&body)
        .send()
        .await
        .context("oauth2_token.json request failed")?;

    if !resp.status().is_success() {
        return Ok(false);
    }
    let val: Value = resp.json().await.context("oauth2_token.json parse failed")?;
    if let Some(status) = val.get("status").and_then(Value::as_i64) {
        if status != 0 {
            return Ok(false);
        }
    }
    let Some(new_access) = val.get("access_token").and_then(Value::as_str) else {
        return Ok(false);
    };
    if new_access.is_empty() {
        return Ok(false);
    }
    session.access_token = new_access.to_string();
    if let Some(new_refresh) = val.get("refresh_token").and_then(Value::as_str) {
        if !new_refresh.is_empty() {
            session.refresh_token = new_refresh.to_string();
        }
    }
    Ok(true)
}

pub async fn fetch_my_profile(client: &Client, session: &SessionData) -> Result<MyProfile> {
    let req_get = client
        .get(format!("{BASE_URL}/android/profile3/me.json"))
        .header(AUTHORIZATION, session.auth_header())
        .header(ACCEPT, "application/json")
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .send()
        .await;

    let resp = match req_get {
        Ok(r) if r.status().is_success() => r,
        _ => client
            .post(format!("{BASE_URL}/android/profile3/me.json"))
            .header(AUTHORIZATION, session.auth_header())
            .header(CONTENT_TYPE, "application/x-www-form-urlencoded")
            .header(ACCEPT, "application/json")
            .header(ACCEPT_LANGUAGE, LANGUAGE)
            .header(HDR_UA, USER_AGENT)
            .header("A", A_HEADER)
            .body("since=0")
            .send()
            .await
            .context("profile3/me.json request failed")?,
    };

    let val: Value = resp.json().await.context("profile3/me.json parse failed")?;
    let p = val.get("profile").unwrap_or(&val);
    let user_id = p
        .get("userId")
        .and_then(Value::as_i64)
        .unwrap_or(session.user_id);
    let nickname = p
        .get("nickname")
        .or_else(|| p.get("nickName"))
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty())
        .unwrap_or(&session.nickname)
        .to_string();
    let status_message = p
        .get("statusMessage")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();

    Ok(MyProfile {
        user_id,
        nickname,
        status_message,
    })
}

fn parse_friends_array(arr: &[Value]) -> Vec<FriendInfo> {
    let mut out = Vec::with_capacity(arr.len());
    for item in arr {
        let user_id = item.get("userId").and_then(Value::as_i64).unwrap_or(0);
        if user_id <= 0 {
            continue;
        }
        let hidden = item.get("hidden").and_then(Value::as_bool).unwrap_or(false);
        if hidden {
            continue;
        }
        let nickname = item
            .get("friendNickName")
            .and_then(Value::as_str)
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .or_else(|| {
                item.get("nickName")
                    .or_else(|| item.get("nickname"))
                    .and_then(Value::as_str)
                    .map(str::trim)
            })
            .unwrap_or("")
            .to_string();
        if nickname.is_empty() {
            continue;
        }
        let status_message = item
            .get("statusMessage")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let profile_image_url = item
            .get("profileImageUrl")
            .or_else(|| item.get("fullProfileImageUrl"))
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let favorite = item
            .get("favorite")
            .and_then(Value::as_bool)
            .unwrap_or(false);
        out.push(FriendInfo {
            user_id,
            nickname,
            status_message,
            profile_image_url,
            favorite,
        });
    }
    out.sort_by(|a, b| {
        b.favorite
            .cmp(&a.favorite)
            .then_with(|| a.nickname.cmp(&b.nickname))
    });
    out
}

pub async fn fetch_friends(client: &Client, session: &SessionData) -> Result<Vec<FriendInfo>> {
    // Primary: Android 26.8.2 friends/diff.json
    if let Ok(resp) = client
        .post(format!("{BASE_URL}/android/friends/diff.json"))
        .header(AUTHORIZATION, session.auth_header())
        .header(CONTENT_TYPE, "application/x-www-form-urlencoded")
        .header(ACCEPT, "application/json")
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .form(&[("friend_ids", "[]"), ("type", "a")])
        .send()
        .await
    {
        if resp.status().is_success() {
            if let Ok(val) = resp.json::<Value>().await {
                let status = val.get("status").and_then(Value::as_i64).unwrap_or(0);
                if status == 0 {
                    if let Some(arr) = val
                        .get("added_friends")
                        .or_else(|| val.get("added"))
                        .or_else(|| val.get("friends"))
                        .and_then(Value::as_array)
                    {
                        let parsed = parse_friends_array(arr);
                        if !parsed.is_empty() {
                            return Ok(parsed);
                        }
                    }
                }
            }
        }
    }

    // Fallback: friends/update.json
    let resp = client
        .post(format!("{BASE_URL}/android/friends/update.json"))
        .header(AUTHORIZATION, session.auth_header())
        .header(CONTENT_TYPE, "application/x-www-form-urlencoded")
        .header(ACCEPT, "application/json")
        .header(ACCEPT_LANGUAGE, LANGUAGE)
        .header(HDR_UA, USER_AGENT)
        .header("A", A_HEADER)
        .body("since=0")
        .send()
        .await
        .context("friends/update.json request failed")?;

    let val: Value = resp
        .json()
        .await
        .context("friends/update.json parse failed")?;
    let arr = val
        .get("friends")
        .or_else(|| val.get("added_friends"))
        .or_else(|| val.get("added"))
        .and_then(Value::as_array)
        .cloned()
        .unwrap_or_default();

    Ok(parse_friends_array(&arr))
}
