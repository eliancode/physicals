//! Plugin drivers: rare printers are added by running an external executable that speaks the JSON-lines
//! protocol in `physical-tools/server/docs/device-plugin-protocol.md`, with no change to the server.

mod process;
mod protocol;

pub use protocol::PROTOCOL_VERSION;

use self::process::{Conn, EventSink};
use self::protocol::{WireInfo, WireStatus};
use crate::util::{AbortOnDrop, lock};
use crate::{DeviceDriver, DeviceError, PrinterDevice, Result, StartOptions};
use async_trait::async_trait;
use base64::Engine;
use bytes::Bytes;
use physical_types::DeviceId;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile};
use serde::Deserialize;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use tokio::sync::broadcast;

fn default_call_timeout_ms() -> u64 {
    15_000
}
fn default_upload_timeout_ms() -> u64 {
    300_000
}
fn default_backoff_ms() -> u64 {
    1_000
}
fn default_backoff_max_ms() -> u64 {
    30_000
}
fn default_inline_max() -> usize {
    256 * 1024
}

/// How to run one plugin. Deserializable so the server's TOML config can list plugins:
///
/// ```toml
/// [[plugins]]
/// id = "acme-x1"
/// command = ["/opt/physical/plugins/acme-x1", "--verbose"]
/// ```
#[derive(Clone, Debug, Deserialize)]
pub struct PluginConfig {
    /// The driver id devices name in their `driver` field.
    pub id: String,
    /// Program and arguments. Run directly (no shell).
    pub command: Vec<String>,
    #[serde(default)]
    pub env: BTreeMap<String, String>,
    #[serde(default)]
    pub working_dir: Option<PathBuf>,
    /// Limit for `info`, `profile`, `status`, `start`, `pause`, `resume` and `stop`.
    #[serde(default = "default_call_timeout_ms")]
    pub call_timeout_ms: u64,
    /// Limit for `upload` (files can be large and printers slow).
    #[serde(default = "default_upload_timeout_ms")]
    pub upload_timeout_ms: u64,
    /// First wait before restarting a crashed plugin; doubles per failed restart up to the maximum.
    #[serde(default = "default_backoff_ms")]
    pub restart_backoff_ms: u64,
    #[serde(default = "default_backoff_max_ms")]
    pub restart_backoff_max_ms: u64,
    /// Uploads up to this size travel base64 in the request; larger ones go through a temp file.
    #[serde(default = "default_inline_max")]
    pub inline_upload_max_bytes: usize,
}

impl PluginConfig {
    pub fn new(id: impl Into<String>, command: Vec<String>) -> Self {
        Self {
            id: id.into(),
            command,
            env: BTreeMap::new(),
            working_dir: None,
            call_timeout_ms: default_call_timeout_ms(),
            upload_timeout_ms: default_upload_timeout_ms(),
            restart_backoff_ms: default_backoff_ms(),
            restart_backoff_max_ms: default_backoff_max_ms(),
            inline_upload_max_bytes: default_inline_max(),
        }
    }

    fn call_timeout(&self) -> Duration {
        Duration::from_millis(self.call_timeout_ms)
    }
}

/// A running plugin is "stable" once it has stayed up this long; only then is the restart backoff reset.
const STABLE_AFTER: Duration = Duration::from_secs(30);

/// A [`DeviceDriver`] whose devices are served by an external plugin process.
pub struct PluginDriver {
    config: Arc<PluginConfig>,
}

impl PluginDriver {
    pub fn new(config: PluginConfig) -> Result<Self> {
        if config.id.trim().is_empty() {
            return Err(DeviceError::Other("plugin id is empty".into()));
        }
        if config.command.first().is_none_or(|c| c.trim().is_empty()) {
            return Err(DeviceError::Other(format!(
                "plugin {}: command is empty",
                config.id
            )));
        }
        Ok(Self {
            config: Arc::new(config),
        })
    }
}

#[async_trait]
impl DeviceDriver for PluginDriver {
    fn id(&self) -> &str {
        &self.config.id
    }

    async fn connect(
        &self,
        id: DeviceId,
        name: String,
        config: Value,
    ) -> Result<Arc<dyn PrinterDevice>> {
        let (tx, _) = broadcast::channel(64);
        let sink = event_sink(id.clone(), tx.clone());
        let (conn, wire_info) = handshake(&self.config, &id, &name, &config, sink).await?;
        let profile = conn
            .call("profile", json!({}), self.config.call_timeout())
            .await?;
        let mut profile: PrinterProfile = serde_json::from_value(profile)
            .map_err(|e| DeviceError::Other(format!("plugin sent a bad profile: {e}")))?;
        // The protocol has no call to fetch one.
        profile.time_lapse = false;

        let info = DeviceInfo {
            id,
            kind: DeviceKind::Printer,
            driver: self.config.id.clone(),
            name,
            model: wire_info.model,
        };
        let shared = Arc::new(Shared {
            plugin: self.config.clone(),
            info,
            profile,
            device_config: config,
            tx,
            conn: Mutex::new(Some(conn)),
        });
        let supervisor = tokio::spawn(supervise(shared.clone()));
        Ok(Arc::new(PluginDevice {
            shared,
            _supervisor: AbortOnDrop(supervisor),
        }))
    }
}

fn event_sink(id: DeviceId, tx: broadcast::Sender<DeviceStatus>) -> EventSink {
    Arc::new(move |status: WireStatus| {
        let _ = tx.send(status.into_status(id.clone()));
    })
}

/// Starts a process and performs the `info` handshake (which hands the plugin its device config).
async fn handshake(
    plugin: &PluginConfig,
    id: &DeviceId,
    name: &str,
    device_config: &Value,
    sink: EventSink,
) -> Result<(Arc<Conn>, WireInfo)> {
    let conn = Conn::spawn(plugin, sink)?;
    let result = conn
        .call(
            "info",
            json!({
                "protocol": PROTOCOL_VERSION,
                "device_id": id,
                "name": name,
                "config": device_config,
            }),
            plugin.call_timeout(),
        )
        .await?;
    let info: WireInfo = serde_json::from_value(result)
        .map_err(|e| DeviceError::Other(format!("plugin sent a bad `info` result: {e}")))?;
    if info.protocol.unwrap_or(PROTOCOL_VERSION) > PROTOCOL_VERSION {
        return Err(DeviceError::Refused(format!(
            "plugin speaks protocol {} but this server speaks {PROTOCOL_VERSION}",
            info.protocol.unwrap_or(0)
        )));
    }
    Ok((conn, info))
}

struct Shared {
    plugin: Arc<PluginConfig>,
    info: DeviceInfo,
    profile: PrinterProfile,
    device_config: Value,
    tx: broadcast::Sender<DeviceStatus>,
    /// The live process, if any. `None` while the supervisor waits to restart it.
    conn: Mutex<Option<Arc<Conn>>>,
}

impl Shared {
    fn conn(&self) -> Option<Arc<Conn>> {
        lock(&self.conn).clone().filter(|c| !c.is_closed())
    }

    fn offline(&self, why: &str) -> DeviceStatus {
        let mut status = DeviceStatus::offline(self.info.id.clone());
        status.message = Some(why.to_string());
        status
    }
}

/// Keeps the plugin running: when it dies, report the device offline and restart it with backoff.
async fn supervise(shared: Arc<Shared>) {
    let initial = Duration::from_millis(shared.plugin.restart_backoff_ms.max(1));
    let max = Duration::from_millis(shared.plugin.restart_backoff_max_ms).max(initial);
    let mut backoff = initial;
    let mut up_since = Instant::now();
    loop {
        let current = lock(&shared.conn).clone();
        if let Some(conn) = current {
            conn.wait_closed().await;
            *lock(&shared.conn) = None;
            if up_since.elapsed() >= STABLE_AFTER {
                backoff = initial;
            }
            tracing::warn!(device = %shared.info.id, plugin = %shared.plugin.id, "plugin died; restarting");
            let _ = shared.tx.send(shared.offline("plugin process exited"));
        }
        tokio::time::sleep(backoff).await;
        backoff = (backoff * 2).min(max);

        let sink = event_sink(shared.info.id.clone(), shared.tx.clone());
        match handshake(
            &shared.plugin,
            &shared.info.id,
            &shared.info.name,
            &shared.device_config,
            sink,
        )
        .await
        {
            Ok((conn, _)) => {
                up_since = Instant::now();
                *lock(&shared.conn) = Some(conn.clone());
                tracing::info!(device = %shared.info.id, plugin = %shared.plugin.id, "plugin restarted");
                // Tell listeners where the printer stands now (best effort).
                if let Ok(status) = fetch_status(&shared, &conn).await {
                    let _ = shared.tx.send(status);
                }
            }
            Err(e) => {
                tracing::warn!(device = %shared.info.id, plugin = %shared.plugin.id, error = %e, "plugin restart failed");
            }
        }
    }
}

async fn fetch_status(shared: &Shared, conn: &Conn) -> Result<DeviceStatus> {
    let value = conn
        .call("status", json!({}), shared.plugin.call_timeout())
        .await?;
    let wire: WireStatus = serde_json::from_value(value)
        .map_err(|e| DeviceError::Other(format!("plugin sent a bad status: {e}")))?;
    Ok(wire.into_status(shared.info.id.clone()))
}

/// A printer served by a plugin process.
pub struct PluginDevice {
    shared: Arc<Shared>,
    _supervisor: AbortOnDrop,
}

impl PluginDevice {
    async fn call(&self, method: &str, params: Value, timeout: Duration) -> Result<Value> {
        let conn = self
            .shared
            .conn()
            .ok_or_else(|| DeviceError::Unreachable("plugin is not running (restarting)".into()))?;
        conn.call(method, params, timeout).await
    }

    fn timeout(&self) -> Duration {
        self.shared.plugin.call_timeout()
    }
}

fn check_file_name(name: &str) -> Result<()> {
    let bad = name.is_empty()
        || name == ".."
        || name.contains(['/', '\\', '\0'])
        || name.chars().any(char::is_control);
    if bad {
        return Err(DeviceError::Refused(format!(
            "file name {name:?} is not a plain file name"
        )));
    }
    Ok(())
}

#[async_trait]
impl PrinterDevice for PluginDevice {
    fn info(&self) -> &DeviceInfo {
        &self.shared.info
    }

    fn profile(&self) -> &PrinterProfile {
        &self.shared.profile
    }

    async fn status(&self) -> Result<DeviceStatus> {
        let Some(conn) = self.shared.conn() else {
            return Ok(self.shared.offline("plugin is not running"));
        };
        match fetch_status(&self.shared, &conn).await {
            Ok(status) => Ok(status),
            Err(DeviceError::Unreachable(why)) => Ok(self.shared.offline(&why)),
            Err(e) => Err(e),
        }
    }

    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.shared.tx.subscribe()
    }

    async fn upload(&self, file_name: &str, data: Bytes) -> Result<()> {
        check_file_name(file_name)?;
        let size = data.len();
        let mut temp = None;
        let params = if size <= self.shared.plugin.inline_upload_max_bytes {
            json!({
                "file_name": file_name,
                "size": size,
                "data_b64": base64::engine::general_purpose::STANDARD.encode(&data),
            })
        } else {
            let path = tokio::task::spawn_blocking(|| {
                tempfile::Builder::new()
                    .prefix("physical-upload-")
                    .tempfile()
                    .map(|f| f.into_temp_path())
            })
            .await
            .map_err(|e| DeviceError::Other(format!("temp file task failed: {e}")))?
            .map_err(|e| DeviceError::Other(format!("cannot create temp file: {e}")))?;
            tokio::fs::write(&path, &data)
                .await
                .map_err(|e| DeviceError::Other(format!("cannot write temp file: {e}")))?;
            let shown = path
                .to_str()
                .ok_or_else(|| DeviceError::Other("temp path is not UTF-8".into()))?
                .to_string();
            temp = Some(path); // deleted when this function returns
            json!({"file_name": file_name, "size": size, "path": shown})
        };
        let timeout = Duration::from_millis(self.shared.plugin.upload_timeout_ms);
        let result = self.call("upload", params, timeout).await;
        drop(temp);
        result.map(|_| ())
    }

    async fn start(&self, file_name: &str, opts: StartOptions) -> Result<()> {
        check_file_name(file_name)?;
        self.call(
            "start",
            json!({"file_name": file_name, "level_bed": opts.level_bed}),
            self.timeout(),
        )
        .await
        .map(|_| ())
    }

    async fn pause(&self) -> Result<()> {
        self.call("pause", json!({}), self.timeout())
            .await
            .map(|_| ())
    }

    async fn resume(&self) -> Result<()> {
        self.call("resume", json!({}), self.timeout())
            .await
            .map(|_| ())
    }

    async fn stop(&self) -> Result<()> {
        self.call("stop", json!({}), self.timeout())
            .await
            .map(|_| ())
    }
}
