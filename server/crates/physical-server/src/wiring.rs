//! The one place where concrete implementations meet the API. Everything the server runs is chosen here.
//!
//! Order matters: the stores first, then devices (which need no store), then the print manager (replays the log),
//! then the tool layer (which needs the print manager), and last the API state.

use crate::config::Config;
use crate::desktop::{BedPrompts, NotifySend};
use crate::memory::PrintLogger;
use crate::notify::{Notifier, SummaryNote, T3Cli};
use crate::photos::PrintPhotos;
use physical_api::state::AppState;
use physical_device::{DeviceConfig, DeviceRegistry, PluginConfig};
use physical_device_cc2::Cc2Driver;
use physical_printing::{PrintConfig, PrintManager, StockAnalyzer};
use physical_sims::{Catalog, RunManager, Store as SimStore};
use physical_store::Store;
use physical_tools::{
    InstallJobs, PrintLog, SimsDeps, ToolContext, ToolDeps, ViewerApp, WorldLog, card_router,
    mcp_router, standard_registry,
};
use physical_types::StreamId;
use physical_types::event::Event;
use physical_types::permissions::{Capability, Decision};
use physical_workers::{OrcaConfig, OrcaSlicer};
use std::io::{Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::sync::Arc;
use tracing::info;

pub const VERSION: &str = env!("CARGO_PKG_VERSION");

/// The briefing agents get in the MCP `initialize` result.
pub const INSTRUCTIONS: &str = include_str!("../../../instructions.md");

/// What `run` serves: the API, and the MCP endpoint (`/mcp`) T3 Code connects to.
pub struct App {
    pub state: AppState,
    pub mcp: axum::Router,
}

/// What the tools may do and where they may reach, from `config`.
pub fn tool_context(config: &Config) -> ToolContext {
    ToolContext {
        permissions: config.permissions(),
        roots: config.roots(),
    }
}

/// Build the services for a real run from `config`.
pub async fn build_app(config: &Config) -> anyhow::Result<App> {
    // ---- stores ----
    let data_dir = config.data_dir.clone();
    let store = {
        let dir = data_dir.clone();
        tokio::task::spawn_blocking(move || Store::open(dir)).await??
    };
    store
        .events
        .append(
            &StreamId::Server,
            vec![Event::ServerStarted {
                version: VERSION.to_string(),
            }],
        )
        .await?;

    // ---- devices ----
    let registry = Arc::new(DeviceRegistry::new());
    registry.register_driver(Arc::new(Cc2Driver::new()));
    for p in &config.plugins {
        registry.register_plugin(PluginConfig {
            id: p.id.clone(),
            command: p.command.clone(),
            env: p.env.clone(),
            working_dir: p.working_dir.clone(),
            call_timeout_ms: p.call_timeout_ms,
            upload_timeout_ms: p.upload_timeout_ms,
            restart_backoff_ms: p.restart_backoff_ms,
            restart_backoff_max_ms: p.restart_backoff_max_ms,
            inline_upload_max_bytes: p.inline_upload_max_bytes,
        })?;
    }
    let device_configs: Vec<DeviceConfig> = config
        .devices
        .iter()
        .map(|d| DeviceConfig {
            id: d.id.as_str().into(),
            name: d.name.clone(),
            driver: d.driver.clone(),
            config: d.config.clone(),
        })
        .collect();
    let report = registry.load(&device_configs).await;
    info!(?report, "devices loaded");

    // ---- printing: requests, queue, filament ----
    let may_start = config.permissions().decide(Capability::StartPrint) == Decision::Allow;
    let printing = PrintManager::open_with(
        store.events.clone(),
        store.blobs.clone(),
        registry.clone(),
        Arc::new(StockAnalyzer),
        PrintConfig {
            queue_automation: may_start,
            ..PrintConfig::default()
        },
    )
    .await?;
    // Runs until the process exits: the watchers log printer state changes and run the queue.
    std::mem::forget(printing.spawn_watchers());

    // ---- the opt-in print log: each print's metadata, how it turned out and its photos, on this computer's disk.
    // Off unless `[print_log]` says so ----
    let print_log = config.print_log.enabled.then(|| {
        Arc::new(PrintLog::new(config.print_log_file()).with_folder(config.print_log_folder()))
    });
    let photos = print_log
        .clone()
        .filter(|_| config.print_log.takes_photos())
        .map(|log| {
            PrintPhotos::new(
                log,
                printing.clone(),
                registry.clone(),
                config.print_log.photo_interval(),
            )
        });

    // ---- calling the agent back when a print ends ----
    let t3_cli = config.t3_cli();
    let notifier = Notifier::open(
        data_dir.join("print-callbacks.json"),
        Some(t3_cli.clone()),
        Arc::new(T3Cli { path: t3_cli }),
        printing.clone(),
        print_log
            .clone()
            .filter(|_| config.print_log.shows_photos_to_agent()),
        print_log
            .as_ref()
            .and_then(|log| {
                Some((
                    log.folder()?.to_path_buf(),
                    config.print_log.summary_model()?,
                ))
            })
            .map(|(folder, model)| SummaryNote {
                model: model.to_string(),
                folder,
            }),
    );
    notifier.spawn(store.events.clone());

    // ---- the memory of the physical world: every print that ends ----
    let world = Arc::new(WorldLog::new(data_dir.join("observations.jsonl")));
    PrintLogger::new(
        world.clone(),
        printing.clone(),
        registry.clone(),
        print_log.clone(),
        photos,
    )
    .spawn(store.events.clone());

    // ---- asking the person for a clear bed (only where this server may start prints at all) ----
    if may_start && let Some(path) = config.notify_send() {
        BedPrompts::new(Arc::new(NotifySend { path }), printing.clone())
            .spawn(store.events.clone());
    }

    // ---- simulation: installed engines and their runs ----
    let sims_store = SimStore::new(config.sims_dir());
    sims_store.ensure_dirs()?;
    let catalog = Catalog::builtin()?;
    let runs = RunManager::new(
        sims_store.clone(),
        catalog.clone(),
        config.sims.max_parallel_runs,
    );

    // ---- tools and slicer ----
    let slicer = Arc::new(OrcaSlicer::new(
        store.blobs.clone(),
        OrcaConfig {
            binary: config.slicer.orca_path.clone(),
            work_root: data_dir.join("slicer-work"),
            ..OrcaConfig::default()
        },
    ));
    let tools = Arc::new(standard_registry(ToolDeps {
        blobs: store.blobs.clone(),
        printing: printing.clone(),
        slicer,
        devices: registry.clone(),
        cad: config.cad_worker(),
        callbacks: Some(notifier.clone()),
        feedback_file: data_dir.join("feedback.jsonl"),
        pictures_dir: data_dir.join("pictures"),
        world,
        sims: SimsDeps {
            store: sims_store,
            catalog,
            runs,
            installs: InstallJobs::default(),
        },
        print_log,
        agent_summary_model: config.print_log.summary_model().map(String::from),
    }));
    let card_token = if may_start {
        card_token(&data_dir)?
    } else {
        String::new()
    };
    let viewer = ViewerApp::new(&format!("http://{}", config.listen));
    let mut mcp = mcp_router(
        tools,
        tool_context(config),
        INSTRUCTIONS.to_string(),
        vec![viewer.resource(&card_token)],
    )
    .merge(viewer.router());
    if may_start {
        mcp = mcp.merge(card_router(printing.clone(), registry.clone(), &card_token));
    }

    let state = AppState::new(
        store.events.clone(),
        store.blobs.clone(),
        registry,
        printing,
        data_dir,
        VERSION,
    );
    let warnings = crate::checks::health_warnings(config);
    Ok(App {
        state: state.with_health_warnings(Arc::new(move || warnings.clone())),
        mcp,
    })
}

/// The secret the queue card sends with a click. Kept in the data directory, so cards already in a thread still work
/// after a restart.
fn card_token(data_dir: &Path) -> anyhow::Result<String> {
    let path = data_dir.join("viewer-token");
    if let Ok(token) = std::fs::read_to_string(&path)
        && token.trim().len() == 64
        && token.trim().bytes().all(|b| b.is_ascii_hexdigit())
    {
        return Ok(token.trim().to_string());
    }
    let mut bytes = [0u8; 32];
    std::fs::File::open("/dev/urandom")?.read_exact(&mut bytes)?;
    let token: String = bytes.iter().map(|b| format!("{b:02x}")).collect();
    std::fs::OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(true)
        .mode(0o600)
        .open(&path)?
        .write_all(token.as_bytes())?;
    Ok(token)
}
