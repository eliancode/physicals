# Install the physical-tools server

Runs `physical-server` as a systemd user service on `127.0.0.1:7878`, with the MCP endpoint at `/mcp`.

## What `deploy/install.sh` does

a. Builds `physical-server` and `physical-cad` with `make` (release, for this machine's processor) and installs both
   to `~/.local/bin`. The server finds `physical-cad` next to itself (`[cad] program` in `server.toml` overrides that).
b. Writes `~/.config/physical-tools/server.toml` only if it does not exist. It takes the printer host and serial from
   `~/.config/physical-tools/printer.env` (see below) and copies the access code into `cc2.access_code` (mode 600).
   The code is never printed.
c. Installs the unit to `~/.config/systemd/user/`, opens the config's `roots` to it and runs `daemon-reload`. `--enable` also enables and starts it.
d. Installs `~/.claude/hooks/physical-ask-print.sh` and adds it to `~/.claude/settings.json` as a `PreToolUse` hook on
   `mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse)` that answers "ask". It also removes our two old `permissions.ask` rules.
   It backs the file up to `settings.json.bak-<date>` first and replaces it atomically.
e. Prints the registration command (it does not run it). f. Checks `/health` if the service is running.

## What it needs

- To build: `make`, a C and C++ compiler (Clang 19+ or GCC 15+), and the development files of OpenSSL and
  OpenCASCADE 7.9.
- To run: `cc` (Clang or GCC), because parts are written in C and compiled when they are built, and OrcaSlicer.
- To install and update: systemd, `jq`, `git`, `curl`, `flock` and Python 3.11+.

## Simulation engines

Simulation engines are not installed by `deploy/install.sh`. They install on demand, into the store under the data
directory (`<data_dir>/sims`, by default `~/.local/share/physical-tools/sims`, set with `[sims] dir`). Install one with:

    physical-server sim list                  # what is available and what is installed
    physical-server sim install calculix      # asks first; --yes skips the question

An agent can install one too, with `install_simulator`. A run on an engine that is not installed fails and names that
call. Nothing is downloaded by a run. The store is one per user, so every agent and the CLI share the installs. A
package cache of downloads sits beside the installs; `physical-server sim gc` empties it, and
`physical-server doctor` reports the store's size. See [../../docs/simulation.md](../../docs/simulation.md).

## Describe your printer

Create `~/.config/physical-tools/printer.env` before the first install (or edit `server.toml` by hand afterwards):

    PHYSICAL_PRINTER_HOST=192.168.1.50
    PHYSICAL_PRINTER_ACCESS_CODE=12345678
    PHYSICAL_PRINTER_SN=optional, discovered over UDP when absent

For the Elegoo Centauri Carbon 2 the host is on the printer's network screen and the access code is shown when LAN-only
mode is on. The file is parsed, not sourced, and the code is copied into its own mode-600 file.

## Run it

    deploy/install.sh --dry-run    # shows every step, changes nothing
    deploy/install.sh --enable     # installs, enables and starts the service

Logs: `journalctl --user -u physical-server -f`. Remove with `deploy/uninstall.sh` (keeps config, data and settings).

## Project folders

Agents may use the folders that `roots` lists in `server.toml` (default `~/Repos`, and `~/.t3/scratch` for T3 Code's
threads without a project, if it exists). The service can write only where its unit allows, so after changing `roots` run:

    physical-server allow-roots                  # opens the configured roots (and the print log's folder) to the service
    systemctl --user restart physical-server

`physical-server doctor` warns when a root is still closed, and tools that write files say so.

## Keep a record of your prints (optional)

Off by default. The [print log](../../docs/print-log.md) keeps a record of each print, and photos if you want them, in a
folder on your own computer. Nobody collects it: physicals has no telemetry and no upload. In `server.toml`:

    [print_log]
    enabled = true
    folder = "~/Documents/prints"     # default: print-log in the data directory
    photos = true                     # a photo every 10 s and after each print (photo_every_s)
    agent_summary = true              # optional: your agent's cheapest model (summary_model, default "haiku") writes a data summary of each print

Run `physical-server allow-roots` after choosing a folder, then restart the service.

## Updates

The installer copies `physical-update` to `~/.local/bin`. It needs Python 3.11+, Git, the build
tools and systemd with cgroup v2. Run it as your normal user, from any directory:

    physical-update --check          # compare installed and upstream commits
    physical-update                  # install the latest on the remembered track
    physical-update --track dev      # follow the latest commit on main
    physical-update --track release  # return to numbered releases (default)
    physical-update --auto on        # check after login and hourly, even without a terminal
    physical-update --auto off       # manual updates only (default)

The track lives in `~/.config/physical-tools/update-track`. Releases use the highest numeric `vX.Y.Z`
Git tag, ignoring prereleases. The first release is `v0.0.1` (`678b578`), before the updater existed;
switching back to it keeps the updater. Switching tracks can downgrade the installed server.
The updater only installs versions written in C (those with `server/Makefile`). For an older one it says so and changes
nothing; check it out and run its `deploy/install.sh` instead.
`dev` trusts every commit on upstream `main` to run code as your user.

Only a changed commit triggers a build, in a temporary checkout under `~/.cache/physical-tools`. The updater checks the service before building and again before stopping it.

A running print does not block an update: it runs on the printer, and the restart takes seconds. The
printer must report `printing` with at least 5 minutes left, so that the print cannot end during the
restart. These defer the update:

- a print that is preparing, paused, close to its end or of unknown remaining time
- a printer that is busy or in error, or unreachable during a print the server is following
- a file being sent to a printer, including a queued one on its way to a free printer
- a scheduled start
- worker processes (CAD, slicer)

Stored queue entries and offline printers without a print do not block it. A stopped or unreachable
server is not updated. A failed health check restores the previous files and restarts the service.
Updates leave printer configuration, Claude settings and your checkout alone. See
`journalctl --user -u physical-update.service`.

Optional on Omarchy: run `omarchy hook install post-update deploy/physical-tools.hook` from `server/`
to trigger the same background check after a system update. It only runs when auto updates are enabled.

## Connect Claude Code and T3 Code

In T3 Code: Settings → MCP servers, add `physical` with the URL `http://127.0.0.1:7878/mcp` for the whole environment.
In plain Claude Code:

    claude mcp add --transport http --scope user physical http://127.0.0.1:7878/mcp

The server is attached everywhere, but a thread only uses it when the person asks for physical work: its MCP
`instructions` are one short paragraph that says so, and the full briefing comes from the `physical_briefing` tool.

## Why a hook and not ask rules

The hook makes T3 Code show its own approval prompt for the print-control tools, also in Full access, so a start or
cancel of a print is never silent. By approving `start_print` the person also confirms the bed is clear and the
filament is loaded.

It is a hook and not a `permissions.ask` rule on purpose . T3 Code only trusts a tool's `readOnlyHint` for
MCP App calls when no `ask` or `deny` rule for an `mcp__` tool exists in Claude Code's settings (it cannot tell which
tool such a rule covers). With the rules, the viewer's read-only `preview_data` raised "Allow physical to run
preview_data?" on every page of a model or G-code. A hook's "ask" is enforced the same way, also in bypass mode, and
is not in the rule list T3 reads.

## Allow starting prints

No permission mode grants `start_print` (which covers `cancel_print`), or `camera` (the printer's camera: `printer_snapshot`, `export_time_lapse` and time-lapse recording). `install.sh` writes a config that allows them, because
the ask hook above gates every call; to turn them off, remove the line and restart:

    [permissions]
    mode = "plan"
    extra = ["start_print", "camera"]

Then `systemctl --user restart physical-server`. Check with `physical-server doctor`.

## The print queue

When a print ends and another is queued for that printer, the server shows a desktop notification with a "Bed is
clear, print it" button (`notify-send`, from libnotify). Switch it off or point it elsewhere in `server.toml`:

    [notify]
    desktop = false                 # no notification
    notify_send = "/path/to/notify-send"

The queue card in the chat keeps its secret in `viewer-token` in the data directory.

## Known weakness

The agent runs as the same OS user that owns `settings.json` and `server.toml`. The rules guard against mistakes, not
against an agent that edits those files. The stronger option is Claude Code's managed settings,
`/etc/claude-code/managed-settings.json`: root-owned, so it needs `sudo` to write, and the agent cannot change it.
