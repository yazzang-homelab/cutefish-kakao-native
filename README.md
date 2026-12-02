# cutefish-kakao-native

> [!CAUTION]
> **Unofficial Client & Account Suspension Risk (이용약관 및 계정 정지 위험 경고)**
>
> This is an **unofficial, experimental Linux desktop client** implementing the proprietary KakaoTalk HTTPS REST + TLS LOCO protocol (`Android 26.8.2` tablet subdevice profile, `SM-X700`).
>
> - Using any third-party/unofficial client violates Kakao's Terms of Service and can trigger automated anti-abuse enforcement (including permanent account suspension / login block code `-301`).
> - **Do NOT log in with your primary personal Kakao account.**
> - Use `--demo --open-demo-rooms` for UI/development testing, or test exclusively with a dedicated disposable test account at your own risk.

---

Native Linux Wayland KakaoTalk client built with a pure Rust async core (`kakao_core`) and a C++20 multi-window UI (`cutefish-kakao`) on **Cutefish Toolkit**.

## Key Features

- **Native Multi-Window Wayland UI** (Cutefish 2026 Toolkit / Skia)
  - Separate independent OS windows for Login, Main Dashboard (Friends / Chat Rooms tabs), and per-room Chat windows without stealing views across windows.
  - Proper Wayland IME commit/focus behavior and multi-monitor drag support via Cutefish Toolkit.
  - Distinct rendering for centered system/feed pills (`msg_type == 0`), reply quote previews (`msg_type == 26`), dimmed deleted messages (`bit 16384` / `SYNCDLMSG`), emoticons/stickers, files, and KakaoLink cards.
- **Rust Async LOCO + REST Core (`core/`)**
  - Strict TLS 1.2/1.3 certificate validation (`rustls` + `webpki-roots`), V2SL AES-256-GCM + RSA-OAEP session encryption.
  - Android `26.8.2` tablet subdevice login flow (X-VC SHA-512 header, passkey/device registration, session persistence in `session.json` / `device.json` with `0o600` permissions, redacted `Debug` output).
  - Embedded SQLite cache (`rusqlite` bundled) storing chat rooms, messages, friends, and `deleted_logs` tombstones with startup self-healing migrations.
  - Strict `CHATINFO` title extraction (`ChannelMetaType` `type == 3`), single batched `INFOLINK` lookup for OpenChat metadata, and conservative bounded `SYNCMSG` pagination to avoid aggressive background request bursts.
  - Zero-dependency Linux `eventfd` + JSON command/event C ABI bridge (`core/include/kakao_core.h`).
- **Offline Demo Mode (`--demo`)**
  - Fully functional offline simulation with Korean sample rooms, feed pills, reply messages, deleted message pills, media/file send simulation, and simulated replies—zero network calls or Kakao credentials required.

## Architecture

```
+-------------------------------------------------------------+
| ui/ (C++20 + Cutefish::Toolkit / Wayland + Skia)            |
|  - LoginWindow, MainWindow, ChatRoomWindow (per-room HWND)  |
|  - AppController (epolls eventfd from kakao_core)           |
+---------------------------+---------------------------------+
                            | C ABI JSON commands / events
                            | core/include/kakao_core.h
+---------------------------v---------------------------------+
| core/ (Rust cdylib+rlib: kakao_core)                        |
|  - ffi.rs: tokio runtime + mpsc/eventfd notification bridge |
|  - auth.rs: HTTPS REST auth, device register, friends diff  |
|  - loco/: V2SL AES-GCM/RSA, packet framing, booking/checkin |
|  - engine.rs: LOCO event loop, bounded sync, SYNCDLMSG/feed |
|  - store.rs: SQLite WAL cache + deleted_logs + migrations   |
|  - demo.rs: offline Korean demo backend                     |
+-------------------------------------------------------------+
```

## Prerequisites

- **Rust** toolchain (`cargo`, `rustc`, edition 2021)
- **C++20 compiler** (`g++` or `clang++`) & **CMake** >= 3.22
- **Cutefish Toolkit** (`Cutefish::Toolkit` & `Cutefish::ToolkitBase` discoverable via `find_package(CutefishToolkit REQUIRED)`)
- **Wayland compositor** (for launching the GUI; headless protocol checks work without a display)

## Building

```bash
# 1. Build the Rust core shared library (release mode) & run Rust unit tests
cd core
cargo test --lib
cargo build --release
cd ..

# 2. Configure & build the C++20 Cutefish UI + unit test
cmake -S ui -B ui/build
cmake --build ui/build
./ui/build/json_test
```

## Running Safely (Demo Mode Recommended)

Run the offline demo UI with an isolated temporary config directory (no network, no account risk):

```bash
./run.sh --demo --open-demo-rooms --config-dir /tmp/cutefish-kakao-demo
```

Run the read-only, credential-free live protocol connectivity probe (checks public `allowlist.json`, booking `GETCONF`, and strict TLS handshake):

```bash
./core/target/release/loco-probe
```

CLI flags supported by `cutefish-kakao`:
- `--demo`: Start in offline demo mode (no network connections)
- `--open-demo-rooms`: Automatically open sample chat windows on startup in demo mode
- `--config-dir PATH`: Override default config/cache directory (defaults to `~/.config/cutefish-kakao` via XDG `dirs::config_dir`)

## Local Data & Privacy

When run without `--demo`, local credentials (`session.json`, `device.json` with `0o600` mode) and message cache (`cache.db*`) are stored strictly on disk under the config directory (`~/.config/cutefish-kakao` by default, or `--config-dir`).

To completely wipe local session and cached data:

```bash
rm -rf ~/.config/cutefish-kakao
```

## License

MIT License — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
