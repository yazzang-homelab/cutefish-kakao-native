use anyhow::Result;

use kakao_core::auth::{build_http_client, check_allowlist};
use kakao_core::config::DEFAULT_DEVICE_MODEL;
use kakao_core::loco::session::{booking, BOOKING_HOST, BOOKING_PORT};
use kakao_core::loco::transport::{ensure_rustls_provider, loco_tls_server_name, tls_connect};
use tokio::io::AsyncWriteExt;

#[tokio::main]
async fn main() -> Result<()> {
    ensure_rustls_provider();
    println!("=== Cutefish-Kakao Live Protocol Probe (read-only, no credentials) ===");

    let http = build_http_client()?;
    let allowed = check_allowlist(&http, DEFAULT_DEVICE_MODEL).await?;
    println!(
        "[1/3] allowlist.json ({}): allowlisted={}",
        DEFAULT_DEVICE_MODEL, allowed
    );
    if !allowed {
        anyhow::bail!("allowlist check returned false for {}", DEFAULT_DEVICE_MODEL);
    }

    let book = booking(0).await?;
    println!(
        "[2/3] {}:{} GETCONF -> status={}, checkin_hosts={:?}, ports={:?}",
        BOOKING_HOST, BOOKING_PORT, book.status, book.checkin_hosts, book.ports
    );

    let first_host = book
        .checkin_hosts
        .first()
        .ok_or_else(|| anyhow::anyhow!("missing checkin host"))?;
    let first_port = book.ports.first().copied().unwrap_or(9282);
    let sni = loco_tls_server_name(first_host, "kakao.com");

    let mut tls = tls_connect(first_host, first_port, &sni).await?;
    let (_, conn) = tls.get_ref();
    let proto = conn
        .protocol_version()
        .map(|v| format!("{v:?}"))
        .unwrap_or_else(|| "unknown".into());
    println!(
        "[3/3] Strict TLS handshake to {}:{} (SNI={}) -> VERIFIED ({})",
        first_host, first_port, sni, proto
    );
    let _ = tls.shutdown().await;

    println!("ALL LIVE PROTOCOL PROBES PASSED");
    Ok(())
}
