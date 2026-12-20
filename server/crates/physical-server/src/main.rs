//! `physical-server`: the physical-tools server. One binary; see `deploy/` for the systemd user unit.

mod checks;
mod commands;
mod config;
mod demo;
mod desktop;
mod memory;
mod notify;
mod photos;
mod serve;
mod sim;
mod unit;
mod wiring;

use clap::{Parser, Subcommand};
use std::path::PathBuf;
use std::process::ExitCode;
use tracing_subscriber::EnvFilter;

#[derive(Parser)]
#[command(name = "physical-server", version, about = "The physical-tools server")]
struct Cli {
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Serve the API until SIGINT or SIGTERM.
    Run {
        /// Config file. Defaults to $PHYSICAL_CONFIG, then ~/.config/physical-tools/server.toml.
        #[arg(long)]
        config: Option<PathBuf>,
        /// Serve in-memory fakes instead of the real services (nothing is stored).
        #[arg(long)]
        demo: bool,
    },
    /// Ask a running server for its health and print a summary. Exits 0 when it is healthy.
    Health {
        /// Full URL of the health endpoint. Defaults to the configured listen address.
        #[arg(long)]
        url: Option<String>,
        #[arg(long)]
        config: Option<PathBuf>,
    },
    /// Check the config, the data directory and the tools the server uses. Exits 1 on any FAIL.
    Doctor {
        #[arg(long)]
        config: Option<PathBuf>,
    },
    /// Let the systemd service write in the folders `roots` lists and in the print log's folder. Run it after changing
    /// either, then restart.
    AllowRoots {
        #[arg(long)]
        config: Option<PathBuf>,
    },
    /// Print the JSON Schema of the client-facing API and event types.
    PrintSchema,
    /// Simulation engines: list, install, uninstall, verify and clean the store.
    #[command(subcommand)]
    Sim(sim::SimCommand),
    /// The print log: each print's metadata and how it turned out, newest first. Off unless `[print_log]` enables it.
    PrintLog {
        /// Print the joined log as JSON instead of a table.
        #[arg(long)]
        json: bool,
        /// Config file. Defaults to $PHYSICAL_CONFIG, then ~/.config/physical-tools/server.toml.
        #[arg(long)]
        config: Option<PathBuf>,
    },
}

fn init_logging() {
    let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info"));
    let json = std::env::var("PHYSICAL_LOG_JSON").is_ok_and(|v| v == "1");
    if json {
        tracing_subscriber::fmt()
            .json()
            .with_env_filter(filter)
            .init();
    } else {
        tracing_subscriber::fmt().with_env_filter(filter).init();
    }
}

#[tokio::main]
async fn main() -> ExitCode {
    let cli = Cli::parse();
    let outcome = match cli.command {
        Command::Run { config, demo } => {
            init_logging();
            serve::run(config.as_deref(), demo).await.map(|()| true)
        }
        Command::Health { url, config } => commands::health(url, config.as_deref()).await,
        Command::Doctor { config } => commands::doctor(config.as_deref()),
        Command::AllowRoots { config } => unit::allow_roots(config.as_deref()),
        Command::PrintSchema => commands::print_schema().map(|()| true),
        Command::Sim(command) => Ok(sim::run(command).await),
        Command::PrintLog { json, config } => commands::print_log(json, config.as_deref()).await,
    };
    match outcome {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::FAILURE,
        Err(e) => {
            eprintln!("physical-server: {e:#}");
            ExitCode::FAILURE
        }
    }
}
