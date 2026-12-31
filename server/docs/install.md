# Install the physical-tools server

Runs `physical-server` for you alone, on `127.0.0.1:7878`, with the MCP endpoint at `/mcp`. It starts when you log in and
again when it fails. Nothing needs administrator rights, except where you install OrcaSlicer or the build tools.

| | Linux | macOS | Windows |
|---|---|---|---|
| Needs | systemd | macOS 26 on Apple silicon | Windows 10 version 2004 or newer, x86-64 |
| Install | `deploy/install.sh --enable` | `build/release/physical-server install --enable` | the same as macOS |
| Runs as | a systemd user unit | a launch agent | a program started at login |
| Programs | `~/.local/bin` | `~/.local/bin` | `%LOCALAPPDATA%\Programs\physical-tools` |
| Start, stop, state | `systemctl --user … physical-server` | `physical-server start`, `stop`, `restart`, `status` | the same as macOS |
| Log | `journalctl --user -u physical-server -f` | `~/.local/share/physical-tools/server.log` | the same as macOS |
| Updates | `physical-update`, also by itself | [by hand](#updates) | [by hand](#updates) |
| Remove | `deploy/uninstall.sh` | `physical-server uninstall` | the same as macOS |

The config is `~/.config/physical-tools/server.toml` and the data is in `~/.local/share/physical-tools` on all three;
`~` is your home folder, on Windows `C:\Users\you`. What was tested on macOS and Windows, and how, is under
[Tested](#tested-on-macos-and-windows).

## Install on macOS

You need [Homebrew](https://brew.sh), which also brings Apple's command line tools: parts are compiled with them when
they are built.

    brew install make llvm openssl@3 opencascade
    brew install --cask orcaslicer

Open OrcaSlicer once, so that macOS asks about it now and not while the server slices. Then, in `server/`:

    gmake -j MODE=release
    build/release/physical-server install --dry-run    # shows every step, changes nothing
    build/release/physical-server install --enable     # installs and starts the server
    ~/.local/bin/physical-server doctor

- Use `gmake`: Apple's own `make` is too old.
- `physical-cad` uses Homebrew's OpenCASCADE where it is. After `brew upgrade opencascade`, build and install again.
- macOS guards `Documents`, `Desktop` and `Downloads`. Keep projects elsewhere, such as in `~/Repos`, or allow
  `physical-server` in System Settings → Privacy & Security → Files and Folders.
- Macs with an Intel processor may build it, but nobody has tried, and there are no simulation engines for them.

## Install on Windows

The build tools come from [MSYS2](https://www.msys2.org). Open its **CLANG64** shell and install:

    pacman -S --needed git make mingw-w64-clang-x86_64-{clang,lld,llvm-tools,openssl,opencascade}

Install OrcaSlicer with its Windows installer. Then, in the same shell, in `server/`:

    make -j MODE=release
    build/release/physical-server install --dry-run    # shows every step, changes nothing
    build/release/physical-server install --enable     # installs and starts the server
    "$LOCALAPPDATA/Programs/physical-tools/physical-server" doctor

- The installed programs run without MSYS2 and from any shell. Keep its `clang` anyway: parts are compiled with it.
- In `server.toml` write paths with forward slashes, `"C:/Users/you/Repos"`, or in single quotes,
  `'C:\Users\you\Repos'`. In double quotes TOML reads a backslash as the start of a special character.
- MSYS2's home folder is not your Windows one. `~` in `server.toml` means the Windows one, `C:\Users\you`. Clone to
  `$(cygpath "$USERPROFILE")/Repos`, not to MSYS2's `~`.

## What `physical-server install` does (macOS and Windows)

It does what the script below does on Linux: copies the programs it finds beside itself, writes `server.toml` if there is
none, stores the access code, adds the approval hook to `~/.claude/settings.json` (with a backup beside it), and starts
the server and waits until it answers. The hook runs `physical-server ask-hook` instead of a script, which needs Claude
Code 2.1.295 or newer. `uninstall` stops the server and removes the programs and the hook. It keeps the config and the
data.

- There is no sandbox of the system's around the service, as systemd's is on Linux. The server's own checks are the
  same: agents reach only what `roots` lists. `allow-roots` has nothing to do there.
- When a print ends and another is queued, macOS shows an alert and Windows a dialog, with "Not now" and the button that
  says the bed is clear. Keys do nothing dangerous: Return and Escape are "Not now".

## What `deploy/install.sh` does (Linux)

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

## What it needs on Linux

- To build: `make`, a C and C++ compiler (Clang 19+ or GCC 15+), and the development files of OpenSSL and
  OpenCASCADE 7.9 or 8.0.
- To run: `cc` (Clang or GCC), because parts are written in C and compiled when they are built, and OrcaSlicer.
- To install and update: systemd, `jq`, `git`, `curl`, `flock` and Python 3.11+.

## Simulation engines

Simulation engines are not installed with the server. They install on demand, into the store under the data
directory (`<data_dir>/sims`, by default `~/.local/share/physical-tools/sims`, set with `[sims] dir`). Install one with:

    physical-server sim list                  # what is available and what is installed
    physical-server sim install calculix      # asks first; --yes skips the question

An agent can install one too, with `install_simulator`. A run on an engine that is not installed fails and names that
call. Nothing is downloaded by a run. The store is one per user, so every agent and the CLI share the installs. A
package cache of downloads sits beside the installs; `physical-server sim gc` empties it, and
`physical-server doctor` reports the store's size. 13 of the 17 engines exist for macOS and 11 for Windows; `sim list`
shows those of your computer. See [../../docs/simulation.md](../../docs/simulation.md).

## Describe your printer

Create `~/.config/physical-tools/printer.env` before the first install (or edit `server.toml` by hand afterwards):

    PHYSICAL_PRINTER_HOST=192.168.1.50
    PHYSICAL_PRINTER_ACCESS_CODE=12345678
    PHYSICAL_PRINTER_SN=optional, discovered over UDP when absent

For the Elegoo Centauri Carbon 2 the host is on the printer's network screen and the access code is shown when LAN-only
mode is on. The file is parsed, not sourced, and the code is copied into its own mode-600 file.

## Run it on Linux

    deploy/install.sh --dry-run    # shows every step, changes nothing
    deploy/install.sh --enable     # installs, enables and starts the service

Logs: `journalctl --user -u physical-server -f`. Remove with `deploy/uninstall.sh` (keeps config, data and settings).

## Project folders

Agents may use the folders that `roots` lists in `server.toml` (default `~/Repos`, and `~/.t3/scratch` for T3 Code's
threads without a project, if it exists). After changing `roots`, restart the server. On Linux the service can write
only where its unit allows, so there run:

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

After choosing a folder, on Linux run `physical-server allow-roots`; then restart the service.

## Updates

On macOS and Windows, update by hand. A print that runs goes on, on the printer; wait for a start that is being sent:

    git pull
    make -j MODE=release                               # gmake on macOS
    build/release/physical-server install --enable     # replaces the programs and starts the server again

The rest of this section is about Linux. The installer copies `physical-update` to `~/.local/bin`. It needs Python 3.11+, Git, the build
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

Then restart the server. Check with `physical-server doctor`.

## The print queue

When a print ends and another is queued for that printer, the server shows a desktop notification with a "Bed is
clear, print it" button (`notify-send`, from libnotify, on Linux). Switch it off or point it elsewhere in `server.toml`:

    [notify]
    desktop = false                 # no notification
    notify_send = "/path/to/notify-send"

The queue card in the chat keeps its secret in `viewer-token` in the data directory.

## Known weakness

The agent runs as the same OS user that owns `settings.json` and `server.toml`. The rules guard against mistakes, not
against an agent that edits those files. The stronger option is Claude Code's managed settings,
on Linux `/etc/claude-code/managed-settings.json`: root-owned, so it needs `sudo` to write, and the agent cannot change it.

## Tested on macOS and Windows

Added on 2026-12-31. Every pull request runs on GitHub's computers, macOS 26 (Apple silicon) and Windows Server 2025:

- every test there is for that system, against fakes;
- the real thing: install, start, build a part and look at it, slice it with the real OrcaSlicer, kill the server and see
  it come back, restart, install CalculiX, uninstall.

All 13 engines for macOS and all 11 for Windows were installed and passed their check there on 2026-12-31.

Not tested by anyone yet: a real printer from macOS or Windows, the alert and the dialog on a real desktop, starting at a
real login, and Windows 10 or 11 on a real computer.
