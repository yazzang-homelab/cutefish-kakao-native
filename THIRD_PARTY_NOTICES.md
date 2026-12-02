# Third-Party Notices and Acknowledgements

This project is an independent implementation and is not affiliated with, endorsed by, or supported by Kakao Corp.

## Protocol Research & Ecosystem References

Protocol documentation and edge-case understanding for unofficial LOCO and Android/Tablet endpoints benefited from prior public open-source research:

- **KiwiTalk** (Storycraft / KiwiTalk contributors) — LOCO packet framing, V2SL TLS wrapping, and channel/chatlog semantics.
- **NetRiceCake/loco-wrapper** — `ChannelMetaType` (`type == 3` title metadata), `ChatType` bitmasks (`bit 14` / `16384` deleted message flag), `FeedType` payloads, and `SYNCDLMSG` behavior.
- **openkakao-cli** & **kabot** — Android `26.8.2` header conventions and REST endpoint behaviors (`/android/friends/diff.json`, `/android/profile3/me.json`).

## Direct Dependencies

### Rust Core (`core/Cargo.toml`)

- `aes-gcm` (0.10) — AES-256-GCM symmetric encryption for LOCO V2SL packets
- `anyhow` (1) — Error handling
- `bson` (2) — LOCO binary body serialization/deserialization
- `dirs` (5) — XDG configuration directory discovery
- `hex` (0.4) — Hexadecimal encoding/decoding
- `libc` (0.2) — Linux `eventfd` C ABI interop
- `rand` (0.8) — Cryptographically secure random generation
- `reqwest` (0.12) — HTTPS REST client backed by `rustls` and `webpki-roots`
- `rsa` (0.9) — RSA-OAEP handshake key wrapping
- `rusqlite` (0.32, `bundled` feature) — Embedded SQLite local cache
- `rustls` (0.23, `ring` crypto provider) — TLS 1.2/1.3 transport
- `serde` (1), `serde_json` (1) — JSON serialization for REST and C ABI IPC
- `sha1` (0.10), `sha2` (0.10) — Hash computation (`X-VC` header & verification)
- `tokio` (1) — Asynchronous runtime
- `tokio-rustls` (0.26) — Async TLS wrapper over Tokio streams
- `webpki-roots` (0.26) — Mozilla CA root certificates for strict server verification

### C++20 UI (`ui/CMakeLists.txt`)

- **Cutefish Toolkit** (`Cutefish::Toolkit`, `Cutefish::ToolkitBase`) — Native Wayland + Skia windowing, font/text layout, IME, and rendering primitives
- POSIX threads (`pthread`) and standard C++20 STL
