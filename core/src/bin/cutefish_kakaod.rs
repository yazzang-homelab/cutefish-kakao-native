use std::path::PathBuf;
use std::sync::Arc;

use anyhow::Result;
use tokio::sync::watch;

use kakao_core::config::default_config_dir;
use kakao_core::engine::{CoreCommand, EngineHandle};
use kakao_core::ipc::{acquire_config_lock, bind_unix_socket, default_socket_path, serve, ServerContext};

fn print_help() {
    println!(
        "Usage: cutefish-kakaod [--socket PATH] [--config-dir PATH] [--demo] [--help]"
    );
}

#[tokio::main]
async fn main() -> Result<()> {
    let mut socket_path: Option<PathBuf> = None;
    let mut config_dir: Option<PathBuf> = None;
    let mut demo_mode = false;

    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--socket" => {
                let Some(val) = args.next() else {
                    anyhow::bail!("--socket requires a path");
                };
                socket_path = Some(PathBuf::from(val));
            }
            "--config-dir" => {
                let Some(val) = args.next() else {
                    anyhow::bail!("--config-dir requires a path");
                };
                config_dir = Some(PathBuf::from(val));
            }
            "--demo" => {
                demo_mode = true;
            }
            "--help" | "-h" => {
                print_help();
                return Ok(());
            }
            other => {
                anyhow::bail!("unknown argument: {other}");
            }
        }
    }

    let resolved_socket = socket_path.unwrap_or_else(default_socket_path);
    let resolved_config_dir = match config_dir {
        Some(dir) => dir,
        None if demo_mode => std::env::temp_dir().join(format!("cutefish-kakaod-demo-{}", std::process::id())),
        None => default_config_dir(),
    };

    let _config_lock = if !demo_mode {
        Some(acquire_config_lock(&resolved_config_dir)?)
    } else {
        None
    };

    let (listener, _socket_guard) = bind_unix_socket(&resolved_socket).await?;

    let engine = Arc::new(EngineHandle::start_on_runtime(
        Some(resolved_config_dir),
        demo_mode,
        tokio::runtime::Handle::current(),
    )?);

    let ctx = ServerContext::new(Arc::clone(&engine), true);
    engine.send_command(CoreCommand::Init)?;

    eprintln!(
        "[cutefish-kakaod] listening on {} (demo_mode={demo_mode})",
        resolved_socket.display()
    );

    let (shutdown_tx, shutdown_rx) = watch::channel(false);
    tokio::spawn(async move {
        let mut sigterm =
            tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate()).ok();
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {}
            _ = async {
                if let Some(ref mut s) = sigterm {
                    s.recv().await;
                } else {
                    std::future::pending::<()>().await;
                }
            } => {}
        }
        eprintln!("[cutefish-kakaod] shutting down...");
        let _ = shutdown_tx.send(true);
    });

    serve(listener, ctx, shutdown_rx).await?;
    Ok(())
}
