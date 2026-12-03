use std::ffi::{CStr, CString};
use std::os::raw::{c_char, c_int};
use std::path::PathBuf;
use std::sync::OnceLock;

use crate::auth::build_http_client;
use crate::engine::EngineHandle;
use crate::loco::transport::ensure_rustls_provider;
use crate::media::download_public_media_cached;

static MEDIA_RT: OnceLock<Option<tokio::runtime::Runtime>> = OnceLock::new();
static MEDIA_HTTP: OnceLock<Option<reqwest::Client>> = OnceLock::new();

fn media_runtime() -> Option<&'static tokio::runtime::Runtime> {
    MEDIA_RT
        .get_or_init(|| {
            tokio::runtime::Builder::new_multi_thread()
                .worker_threads(2)
                .enable_all()
                .build()
                .ok()
        })
        .as_ref()
}

fn media_client() -> Option<&'static reqwest::Client> {
    MEDIA_HTTP
        .get_or_init(|| {
            ensure_rustls_provider();
            build_http_client().ok()
        })
        .as_ref()
}

pub struct KakaoCore {
    engine: Option<EngineHandle>,
}

#[no_mangle]
pub extern "C" fn kakao_core_create(config_dir: *const c_char, demo_mode: c_int) -> *mut KakaoCore {
    let dir = if config_dir.is_null() {
        None
    } else {
        unsafe { CStr::from_ptr(config_dir) }
            .to_str()
            .ok()
            .filter(|s| !s.is_empty())
            .map(PathBuf::from)
    };

    match EngineHandle::start(dir, demo_mode != 0) {
        Ok(engine) => Box::into_raw(Box::new(KakaoCore {
            engine: Some(engine),
        })),
        Err(e) => {
            eprintln!("[kakao_core] failed to start engine: {e}");
            std::ptr::null_mut()
        }
    }
}

#[no_mangle]
pub extern "C" fn kakao_core_destroy(core: *mut KakaoCore) {
    if core.is_null() {
        return;
    }
    let mut boxed = unsafe { Box::from_raw(core) };
    if let Some(engine) = boxed.engine.take() {
        engine.shutdown();
    }
}

#[no_mangle]
pub extern "C" fn kakao_core_event_fd(core: *const KakaoCore) -> c_int {
    if core.is_null() {
        return -1;
    }
    let core_ref = unsafe { &*core };
    core_ref
        .engine
        .as_ref()
        .map(|e| e.queue.fd())
        .unwrap_or(-1)
}

#[no_mangle]
pub extern "C" fn kakao_core_send_command(core: *mut KakaoCore, json_utf8: *const c_char) -> c_int {
    if core.is_null() || json_utf8.is_null() {
        return -1;
    }
    let core_ref = unsafe { &*core };
    let Some(engine) = core_ref.engine.as_ref() else {
        return -1;
    };
    let Ok(cmd_str) = unsafe { CStr::from_ptr(json_utf8) }.to_str() else {
        return -2;
    };
    match engine.send_command_json(cmd_str) {
        Ok(()) => 0,
        Err(_) => -3,
    }
}

#[no_mangle]
pub extern "C" fn kakao_core_poll_event(core: *mut KakaoCore) -> *mut c_char {
    if core.is_null() {
        return std::ptr::null_mut();
    }
    let core_ref = unsafe { &*core };
    let Some(engine) = core_ref.engine.as_ref() else {
        return std::ptr::null_mut();
    };
    let Some(ev) = engine.queue.pop() else {
        return std::ptr::null_mut();
    };
    match CString::new(ev) {
        Ok(cs) => cs.into_raw(),
        Err(_) => std::ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn kakao_core_free_string(ptr: *mut c_char) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(CString::from_raw(ptr));
    }
}

#[no_mangle]
pub extern "C" fn kakao_core_download_public_media(
    url: *const c_char,
    cache_dir: *const c_char,
    ext: *const c_char,
    out_http_status: *mut c_int,
) -> *mut c_char {
    if !out_http_status.is_null() {
        unsafe { *out_http_status = 0 };
    }
    if url.is_null() || cache_dir.is_null() {
        return std::ptr::null_mut();
    }
    let Ok(url_str) = unsafe { CStr::from_ptr(url) }.to_str() else {
        return std::ptr::null_mut();
    };
    let Ok(dir_str) = unsafe { CStr::from_ptr(cache_dir) }.to_str() else {
        return std::ptr::null_mut();
    };
    let ext_str = if ext.is_null() {
        ""
    } else {
        unsafe { CStr::from_ptr(ext) }.to_str().unwrap_or("")
    };

    let (Some(rt), Some(client)) = (media_runtime(), media_client()) else {
        return std::ptr::null_mut();
    };

    match rt.block_on(download_public_media_cached(
        client,
        std::path::Path::new(dir_str),
        url_str,
        ext_str,
    )) {
        Ok(path) => {
            if !out_http_status.is_null() {
                unsafe { *out_http_status = 200 };
            }
            match CString::new(path.to_string_lossy().as_ref()) {
                Ok(cs) => cs.into_raw(),
                Err(_) => std::ptr::null_mut(),
            }
        }
        Err((status, _err)) => {
            if !out_http_status.is_null() {
                unsafe { *out_http_status = status as c_int };
            }
            std::ptr::null_mut()
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ffi_demo_roundtrip_signals_eventfd() {
        let tmp = std::env::temp_dir().join(format!(
            "cutefish_kakao_ffi_{}",
            std::process::id()
        ));
        let c_dir = CString::new(tmp.to_string_lossy().as_ref()).unwrap();
        let core = kakao_core_create(c_dir.as_ptr(), 1);
        assert!(!core.is_null());

        let efd = kakao_core_event_fd(core);
        assert!(efd >= 0);

        let cmd = CString::new(r#"{"cmd":"init"}"#).unwrap();
        assert_eq!(kakao_core_send_command(core, cmd.as_ptr()), 0);

        // Poll up to ~1s for initial events
        let mut collected = Vec::new();
        for _ in 0..40 {
            while let Some(ev) = {
                let p = kakao_core_poll_event(core);
                if p.is_null() {
                    None
                } else {
                    let s = unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned();
                    kakao_core_free_string(p);
                    Some(s)
                }
            } {
                collected.push(ev);
            }
            if collected.len() >= 4 {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(25));
        }

        assert!(collected.iter().any(|s| s.contains("logged_in")));
        assert!(collected.iter().any(|s| s.contains("rooms_updated")));

        kakao_core_destroy(core);
        let _ = std::fs::remove_dir_all(&tmp);
    }
}
