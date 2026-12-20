//! The short commands: `health`, `doctor` and `print-schema`. Each prints for a person and returns whether it
//! succeeded, which becomes the exit code.

use crate::checks::{self, Level};
use crate::config::{self, DEFAULT_LISTEN};
use anyhow::Context;
use physical_tools::{JoinedPrint, PrintLog};
use physical_types::api::Health;
use std::io::{IsTerminal, stdout};
use std::path::Path;
use std::time::Duration;

// Keep reports legible when redirected or read without colour.
fn styled(text: &str, style: &str) -> String {
    if stdout().is_terminal()
        && std::env::var_os("NO_COLOR").is_none()
        && !std::env::var("TERM").is_ok_and(|t| t == "dumb")
    {
        format!("\x1b[{style}m{text}\x1b[0m")
    } else {
        text.to_string()
    }
}

fn line(level: Level, name: &str, detail: &str) {
    let badge = match level {
        Level::Ok => styled(" OK ", "1;32"),
        Level::Warn => styled("WARN", "1;33"),
        Level::Fail => styled("FAIL", "1;31"),
    };
    println!("  {badge}  {name:<13}  {detail}");
}

/// Ask a running server for `GET /health` and print a short summary. `true` when it is healthy.
pub async fn health(url: Option<String>, config_path: Option<&Path>) -> anyhow::Result<bool> {
    let url = match url {
        Some(u) => u,
        None => {
            // The listen address of the configured server, so `physical-server health` needs no arguments.
            let listen = config::load(config_path)
                .map(|l| l.config.listen.to_string())
                .unwrap_or_else(|_| DEFAULT_LISTEN.to_string());
            format!("http://{listen}/health")
        }
    };
    println!("{}  {url}", styled("Physical tools / Health", "1"));
    let client = reqwest::Client::builder()
        .timeout(Duration::from_secs(5))
        .build()
        .context("cannot create an HTTP client")?;
    let resp = match client.get(&url).send().await {
        Ok(r) => r,
        Err(e) => {
            line(Level::Fail, "Server", short_reason(&e));
            return Ok(false);
        }
    };
    let status = resp.status();
    let h: Health = match resp.json().await {
        Ok(h) => h,
        Err(_) => {
            line(
                Level::Fail,
                "Server",
                &format!("{status} is not a health report. Check the endpoint."),
            );
            return Ok(false);
        }
    };
    let ok = h.ok && status.is_success();
    print_health(ok, &h);
    Ok(ok)
}

fn short_reason(e: &reqwest::Error) -> &'static str {
    if e.is_connect() {
        "Connection refused. Check: systemctl --user status physical-server"
    } else if e.is_timeout() {
        "No response within 5 seconds."
    } else {
        "Health request failed."
    }
}

fn print_health(ok: bool, h: &Health) {
    line(
        if ok { Level::Ok } else { Level::Fail },
        "Server",
        &format!("v{}  /  up {}", h.server_version, uptime(h.uptime_s)),
    );
    println!("        Event log      sequence {}", h.event_seq);
    println!(
        "        Disk free      {}",
        h.disk_free_bytes
            .map(gib)
            .unwrap_or_else(|| "unknown".into())
    );
    println!(
        "        Print queue    {} waiting",
        h.print_requests_waiting
    );
    if h.devices.is_empty() {
        println!("        Printers       None configured");
    }
    for d in &h.devices {
        let (level, state) = if d.reachable {
            (Level::Ok, "reachable")
        } else {
            (Level::Warn, "unreachable")
        };
        line(level, "Printer", &format!("{}  /  {state}", d.name));
    }
    for w in &h.warnings {
        line(Level::Warn, "Setup", w);
    }
}

fn uptime(s: u64) -> String {
    let (d, h, m) = (s / 86_400, (s % 86_400) / 3600, (s % 3600) / 60);
    if d > 0 {
        format!("{d}d {h}h")
    } else if h > 0 {
        format!("{h}h {m:02}m")
    } else {
        format!("{m}m {:02}s", s % 60)
    }
}

fn gib(bytes: u64) -> String {
    format!("{:.1} GiB", bytes as f64 / (1024.0 * 1024.0 * 1024.0))
}

/// Check the config, the data directory and the tools the server shells out to. `true` when nothing is FAIL.
pub fn doctor(config_path: Option<&Path>) -> anyhow::Result<bool> {
    println!("{}", styled("Physical tools / Setup", "1"));
    let loaded = match config::load(config_path) {
        Ok(l) => l,
        Err(e) => {
            line(Level::Fail, "Config", &format!("{e:#}"));
            return Ok(false);
        }
    };
    let cfg = &loaded.config;
    let mut failures = 0;
    let mut warnings = 0;
    if loaded.from_file {
        line(Level::Ok, "Config", &loaded.path.display().to_string());
    } else {
        line(
            Level::Ok,
            "Config",
            &format!("Using defaults (no file at {})", loaded.path.display()),
        );
    }
    line(Level::Ok, "Listen", &format!("{} (loopback)", cfg.listen));
    match checks::data_dir_writable(&cfg.data_dir) {
        Ok(()) => line(
            Level::Ok,
            "Data",
            &format!("{} is writable", cfg.data_dir.display()),
        ),
        Err(e) => {
            failures += 1;
            line(Level::Fail, "Data", &e);
        }
    }
    line(
        Level::Ok,
        "Devices",
        &format!(
            "{} configured, {} plugin drivers",
            cfg.devices.len(),
            cfg.plugins.len()
        ),
    );
    line(Level::Ok, "Permissions", &format_permissions(cfg));
    println!("\n{}", styled("Tools and paths", "1"));
    for c in checks::tools(cfg) {
        match c.level {
            Level::Ok => {}
            Level::Warn => warnings += 1,
            Level::Fail => failures += 1,
        }
        line(c.level, c.name, &c.detail);
    }
    println!("\n{}", styled("Simulation", "1"));
    for c in checks::sims(cfg) {
        match c.level {
            Level::Ok => {}
            Level::Warn => warnings += 1,
            Level::Fail => failures += 1,
        }
        line(c.level, c.name, &c.detail);
    }
    let summary = if failures > 0 {
        styled("Setup needs attention", "1;31")
    } else if warnings > 0 {
        styled("Ready with warnings", "1;33")
    } else {
        styled("All checks passed", "1;32")
    };
    let warning_label = if warnings == 1 { "warning" } else { "warnings" };
    println!("\n{summary}  /  {failures} failed, {warnings} {warning_label}");
    Ok(failures == 0)
}

fn format_permissions(cfg: &config::Config) -> String {
    let p = cfg.permissions();
    let mode = serde_json::to_value(p.mode)
        .ok()
        .and_then(|v| v.as_str().map(String::from))
        .unwrap_or_else(|| format!("{:?}", p.mode));
    if p.extra.is_empty() {
        format!("mode = {mode}")
    } else {
        let extra: Vec<String> = p
            .extra
            .iter()
            .filter_map(|c| {
                serde_json::to_value(c)
                    .ok()
                    .and_then(|v| v.as_str().map(String::from))
            })
            .collect();
        format!("mode = {mode}, extra = {}", extra.join(", "))
    }
}

/// Print the JSON Schema of the client-facing types (for generating the Swift and TypeScript types).
pub fn print_schema() -> anyhow::Result<()> {
    let text = serde_json::to_string_pretty(&physical_api::schema::api_schema())?;
    println!("{text}");
    Ok(())
}

/// The print log, joined per print and newest first: a table, or JSON with `json`. Says how to turn the log on when it
/// is off or empty. `true` on success.
pub async fn print_log(json: bool, config_path: Option<&Path>) -> anyhow::Result<bool> {
    let loaded = config::load(config_path)?;
    let cfg = &loaded.config;
    let file = cfg.print_log_file();
    let prints = PrintLog::new(file.clone())
        .joined()
        .await
        .with_context(|| format!("cannot read the print log {}", file.display()))?;
    if json {
        println!("{}", serde_json::to_string_pretty(&prints)?);
        return Ok(true);
    }
    if prints.is_empty() {
        if cfg.print_log.enabled {
            println!("The print log is on, and no print has been recorded yet.");
        } else {
            println!(
                "The print log is off, so prints are not recorded. To keep a record on this computer, and \
                 nowhere else, add this to {} and restart the server:\n\n[print_log]\nenabled = true",
                loaded.path.display()
            );
        }
        return Ok(true);
    }
    if !cfg.print_log.enabled {
        println!("The print log is off: new prints are not recorded. What it kept earlier:\n");
    }
    print_table(&prints);
    let folder = cfg.print_log_folder();
    if folder.is_dir() {
        println!("\nA folder for each print: {}", folder.display());
    }
    Ok(true)
}

/// One row per print, with its outcome texts under it.
fn print_table(prints: &[JoinedPrint]) {
    println!(
        "{:<16}  {:<9}  {:<28}  {:<24}  {:<8}  {:>8}  {:>8}",
        "When", "Outcome", "Title", "Printer", "Material", "Weight", "Est. time"
    );
    for j in prints {
        match &j.print {
            Some(p) => {
                let printer = p.printer.name.as_deref().unwrap_or(&p.printer.device_id);
                println!(
                    "{:<16}  {:<9}  {:<28}  {:<24}  {:<8}  {:>8}  {:>8}",
                    short_time(&p.at),
                    outcome_label(p.outcome),
                    cut(&p.title, 28),
                    cut(printer, 24),
                    cut(&p.filament.material, 8),
                    format!("{:.1} g", p.weight_g),
                    format!("{} min", p.print_time_s.estimated.div_ceil(60)),
                );
                if let Some(reason) = &p.reason {
                    println!("    why: {reason}");
                }
            }
            None => println!(
                "{:<16}  {:<9}  {} (the print ended before the log was on)",
                "-", "unknown", j.request_id
            ),
        }
        for o in &j.outcomes {
            println!("    outcome  {}  {}", short_time(&o.at), o.text);
        }
        for m in &j.summaries {
            println!(
                "    summary  {}  {}: {}",
                short_time(&m.at),
                m.came_out.label(),
                m.text
            );
            for x in &m.measurements {
                match (x.designed_mm, x.difference_mm) {
                    (Some(d), Some(diff)) => println!(
                        "             {}: designed {d:.2} mm, measured {:.2} mm ({diff:+.2} mm)",
                        x.what, x.measured_mm
                    ),
                    _ => println!("             {}: measured {:.2} mm", x.what, x.measured_mm),
                }
            }
        }
    }
}

fn outcome_label(outcome: physical_tools::PrintOutcome) -> &'static str {
    use physical_tools::PrintOutcome::*;
    match outcome {
        Done => "done",
        Failed => "failed",
        Cancelled => "cancelled",
    }
}

/// `2026-12-15 10:04`, from an RFC 3339 time (the text as is when it does not parse).
fn short_time(at: &str) -> String {
    chrono::DateTime::parse_from_rfc3339(at)
        .map(|t| t.format("%Y-%m-%d %H:%M").to_string())
        .unwrap_or_else(|_| at.to_string())
}

/// `text` cut to `max` characters, the last one an ellipsis when it is cut.
fn cut(text: &str, max: usize) -> String {
    if text.chars().count() <= max {
        text.to_string()
    } else {
        text.chars().take(max - 1).collect::<String>() + "…"
    }
}
