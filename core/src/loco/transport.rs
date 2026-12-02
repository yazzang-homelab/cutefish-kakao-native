use std::net::IpAddr;
use std::sync::{Arc, Once};

use anyhow::{anyhow, Context, Result};
use rustls::pki_types::ServerName;
use rustls::{ClientConfig, RootCertStore};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio_rustls::client::TlsStream;
use tokio_rustls::TlsConnector;

use crate::loco::packet::{LocoPacket, HEADER_SIZE, MAX_FRAME_SIZE};

static INIT_CRYPTO: Once = Once::new();

pub fn ensure_rustls_provider() {
    INIT_CRYPTO.call_once(|| {
        let _ = rustls::crypto::ring::default_provider().install_default();
    });
}

/// Determines the TLS service name to verify for a LOCO host.
/// Kakao chat & checkin servers can be IP-addressed while presenting a certificate
/// valid for DNS `kakao.com` / `*.kakao.com` with no IP SAN.
pub fn loco_tls_server_name(host: &str, default_service: &str) -> String {
    if host.parse::<IpAddr>().is_ok() {
        default_service.to_string()
    } else {
        host.to_string()
    }
}

pub async fn tls_connect(
    tcp_host: &str,
    port: u16,
    tls_server_name: &str,
) -> Result<TlsStream<TcpStream>> {
    ensure_rustls_provider();

    let mut root_store = RootCertStore::empty();
    root_store.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());

    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let config = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .with_root_certificates(root_store)
        .with_no_client_auth();

    let connector = TlsConnector::from(Arc::new(config));
    let server_name = ServerName::try_from(tls_server_name.to_string())
        .map_err(|_| anyhow!("invalid TLS server name: {tls_server_name}"))?;

    let tcp = tokio::time::timeout(
        std::time::Duration::from_secs(10),
        TcpStream::connect((tcp_host, port)),
    )
    .await
    .with_context(|| format!("TCP connect timeout to {tcp_host}:{port}"))?
    .with_context(|| format!("TCP connect failed to {tcp_host}:{port}"))?;

    let _ = tcp.set_nodelay(true);

    let tls = tokio::time::timeout(
        std::time::Duration::from_secs(10),
        connector.connect(server_name, tcp),
    )
    .await
    .with_context(|| format!("TLS handshake timeout for {tcp_host}:{port} ({tls_server_name})"))?
    .with_context(|| format!("TLS handshake failed for {tcp_host}:{port} ({tls_server_name})"))?;

    Ok(tls)
}

pub async fn read_loco_packet<R: AsyncReadExt + Unpin>(reader: &mut R) -> Result<LocoPacket> {
    let mut header = [0u8; HEADER_SIZE];
    reader.read_exact(&mut header).await?;
    let (_, _, _, _, body_len) = LocoPacket::decode_header(&header)?;
    let len = body_len as usize;
    if len > MAX_FRAME_SIZE {
        return Err(anyhow!("LOCO frame body {len} exceeds MAX_FRAME_SIZE"));
    }
    let mut body = vec![0u8; len];
    if len > 0 {
        reader.read_exact(&mut body).await?;
    }
    LocoPacket::decode_with_body(&header, &body)
}

pub async fn write_loco_packet<W: AsyncWriteExt + Unpin>(
    writer: &mut W,
    pkt: &LocoPacket,
) -> Result<()> {
    let bytes = pkt.encode()?;
    writer.write_all(&bytes).await?;
    writer.flush().await?;
    Ok(())
}

pub async fn oneshot_tls(
    tcp_host: &str,
    port: u16,
    tls_server_name: &str,
    packet: &LocoPacket,
) -> Result<LocoPacket> {
    let mut tls = tls_connect(tcp_host, port, tls_server_name).await?;
    write_loco_packet(&mut tls, packet).await?;
    let resp = tokio::time::timeout(std::time::Duration::from_secs(15), read_loco_packet(&mut tls))
        .await
        .context("LOCO oneshot response timeout")??;
    let _ = tls.shutdown().await;
    Ok(resp)
}
