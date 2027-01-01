# Install physicals: instructions for AI agents

You are an AI agent and the person asked you to install physicals. This file is the whole procedure. Follow it from
top to bottom. You are installing, not developing: do not branch, commit or open a pull request.

**What you are installing:** `physical-server`, an MCP server that runs in the background on `127.0.0.1:7878`. It lets agents design parts in CAD, slice them with OrcaSlicer and send them to a 3D printer. A
person approves every print. Details for humans: [server/docs/install.md](server/docs/install.md).

## Rules

- **The printer's access code is a secret.** Never ask for it in chat, echo it, log it, pass it on a command line or
  write it anywhere in the repository. It lives only in `~/.config/physical-tools/`.
- **Ask before you install system packages, use `sudo` or download OrcaSlicer.** Ask once, listing everything that is
  missing.
- **Tell the person what changed.** The installer edits `~/.claude/settings.json` (it makes a backup first).
- **Don't turn on the print log by yourself.** `[print_log]` and its photos are off by default. Turn one on only if the
  person asks for it, and never set `show_photos_to_agent` or `agent_summary` without telling them that what the agent
  or its cheap model then reads goes to their AI provider.
- **Check, don't assume.** Each step below ends with a check. If a check fails, stop and use
  [Troubleshooting](#troubleshooting). Don't skip ahead.

## 1. Pick the machines

The server only listens on `127.0.0.1`, so each machine whose agents should use it needs its own install.

- **In T3 Code,** list the linked environments (the `t3_environment_links` tool). If there is more than one, ask the
  person which ones to install on, then run the steps below on each one.
- Each server keeps its own print queue. Ask before you configure the same printer on two machines.

## 2. Check the prerequisites

`uname -s` tells the system: `Linux`, `Darwin` for macOS, or `MINGW64_NT…` for Windows (in PowerShell there is no
`uname`: that is Windows too). For macOS and Windows go to [macOS](#macos) or [Windows](#windows) below.

### Linux

physicals needs a systemd user session. Run:

```sh
systemctl --user is-system-running                # any answer but "offline" or a bus error is fine
for t in make cc jq git curl python3 flock; do command -v "$t" >/dev/null || echo "missing: $t"; done
command -v clang++ >/dev/null || command -v g++ >/dev/null || echo "missing: a C++ compiler"
{ clang --version || gcc --version; } 2>/dev/null | head -1   # needs Clang 19+ or GCC 15+
test -f /usr/include/openssl/ssl.h || echo "missing: OpenSSL development files"
grep -h 'OCC_VERSION_COMPLETE ' /usr/include/opencascade/Standard_Version.hxx || echo "missing: OpenCASCADE development files"   # needs 7.9 or 8.0
python3 -c 'import sys; assert sys.version_info >= (3, 11)' || echo "python3 is older than 3.11"
ls ~/Applications/OrcaSlicer*.AppImage 2>/dev/null || echo "missing: OrcaSlicer"
```

If anything is missing, show the list to the person and suggest how to install each one:

| Missing | How to install it |
| --- | --- |
| `make`, a compiler | the system package manager: Clang 19 or newer, or GCC 15 or newer with `g++` |
| OpenSSL and OpenCASCADE 7.9 or 8.0 development files | the system package manager (on Arch: `openssl` and `opencascade`) |
| `jq`, `git`, `curl`, `python3`, `flock` | the system package manager (`flock` is in `util-linux`) |
| OrcaSlicer | The Linux AppImage from [OrcaSlicer's releases](https://github.com/SoftFever/OrcaSlicer/releases), version 2.5.2 or later. Save it in `~/Applications/` and run `chmod +x` on it. Keep a file name that starts with `OrcaSlicer` and ends with `.AppImage` |

Install them only after the person agrees. OrcaSlicer can also come later: the server looks for it on each slice. Without
it, slicing fails until it is there.

**Check:** run the commands again. Nothing prints `missing`.

### macOS

It needs macOS 26 on Apple silicon (`uname -m` prints `arm64`) and [Homebrew](https://brew.sh). An older macOS or a Mac
with an Intel processor has not been tried: say so before you go on. After the person agrees:

```sh
brew install make llvm openssl@3 opencascade
brew install --cask orcaslicer
```

Ask the person to open OrcaSlicer once, so that macOS asks its question about it now.

**Check:** `ls /Applications/OrcaSlicer.app` works, and `cc --version` answers without opening a window.

### Windows

It needs Windows 10 version 2004 or newer on x86-64, Git, [MSYS2](https://www.msys2.org) (`winget install MSYS2.MSYS2`)
and OrcaSlicer 2.5.2 or later (its Windows installer from
[the releases](https://github.com/SoftFever/OrcaSlicer/releases)). Install what is missing after the person agrees, then
the build tools:

```powershell
C:\msys64\usr\bin\pacman -S --needed --noconfirm make mingw-w64-clang-x86_64-clang mingw-w64-clang-x86_64-lld mingw-w64-clang-x86_64-llvm-tools mingw-w64-clang-x86_64-openssl mingw-w64-clang-x86_64-opencascade
```

**Check:** `C:\msys64\clang64\bin\clang --version` prints 19 or higher.

## 3. Describe the printer

The built-in driver controls an **Elegoo Centauri Carbon 2** in LAN-only mode. Ask the person for:

- the printer's **IP address**, which is on its network screen.
- its **access code**, which the printer shows once LAN-only mode is on. Get it through your harness's secret prompt.
  In T3 Code, call `request_secret` with `delivery: "file"`. If you have no secret prompt, ask the person to write the
  file below themselves.

Write `~/.config/physical-tools/printer.env`, readable only by the person. `$CODE_FILE` is the file your secret prompt
returned and `$HOST` is the IP address:

```sh
install -d -m 700 ~/.config/physical-tools
( umask 077
  printf 'PHYSICAL_PRINTER_HOST=%s\n' "$HOST"
  printf 'PHYSICAL_PRINTER_ACCESS_CODE=%s\n' "$(cat "$CODE_FILE")"
) > ~/.config/physical-tools/printer.env
```

The serial number is found over the network, so you don't need it. If `server.toml` already exists, the installer
leaves it alone and ignores this file. See [Troubleshooting](#troubleshooting).

On Windows write the same lines to `C:\Users\<name>\.config\physical-tools\printer.env` in UTF-8 without a byte order
mark. The person's own folder is closed to other users already, so there is no mode to set.

**No printer, or a different model?** Skip this step. CAD, slicing and the queue still install, and the
[50 bundled presets](server/presets/) cover many printers for slicing. To control another printer, someone has to write a
[device plugin](server/docs/device-plugin-protocol.md). Tell the person that.

**Check** (Linux, macOS): `ls -l ~/.config/physical-tools/printer.env` starts with `-rw-------`. Don't print the file.

## 4. Build and install the server

Clone into the person's usual code folder (`~/Repos` is the default project root the server allows), not into a
temporary directory:

```sh
git clone https://github.com/eliancode/physicals ~/Repos/physicals
```

The build compiles the server and the CAD program and can take a few minutes. Give the command a long timeout or run it
in the background.

### macOS and Windows

On macOS, in `~/Repos/physicals/server`:

```sh
gmake -j MODE=release
build/release/physical-server install --dry-run
build/release/physical-server install --enable
```

On Windows, in PowerShell, in the `server` folder of the clone:

```powershell
$env:MSYSTEM = 'CLANG64'; $env:CHERE_INVOKING = '1'
C:\msys64\usr\bin\bash -lc 'make -j MODE=release'
build\release\physical-server install --dry-run
build\release\physical-server install --enable
```

It copies the programs to `~/.local/bin` (Windows: `%LOCALAPPDATA%\Programs\physical-tools`), writes the config and the
access code, adds the approval hook to `~/.claude/settings.json` after a backup, and starts the server, now and at each
login. Then check with the installed program: `physical-server status`, `health` and `doctor`. There is no updater: to
update, `git pull` and run the same commands again. Continue with [step 5](#5-connect-the-agent-harness).

### Linux

```sh
cd ~/Repos/physicals/server
deploy/install.sh --dry-run    # shows every step and changes nothing
deploy/install.sh --enable     # builds, installs, enables and starts the service
```

The installer:

- installs `physical-server`, `physical-cad` and `physical-update` in `~/.local/bin`
- writes `~/.config/physical-tools/server.toml` if it doesn't exist yet, and copies the access code into
  `cc2.access_code` (mode 600)
- installs and starts the `physical-server` systemd user unit
- adds a `PreToolUse` hook to `~/.claude/settings.json` that makes Claude Code ask the person before each
  `start_print`, `cancel_print`, `printer_snapshot` and `export_time_lapse` call. It backs up the file first.

Then point updates at what you installed. You built `main`, and `physical-update` follows numbered releases unless it is
told otherwise:

```sh
physical-update --track dev --check   # records the track and checks; installs nothing
```

**Check:**

```sh
physical-server doctor                       # ends with "All checks passed" or "Ready with warnings"
curl -fsS http://127.0.0.1:7878/health       # JSON with "ok": true
```

Read the warnings to the person. An unreachable printer is a warning, not a failure.

## 5. Connect the agent harness

Register one MCP server named `physical` with the URL `http://127.0.0.1:7878/mcp` (Streamable HTTP). Do it once per
machine, in one place:

- **T3 Code.** Add it for the whole environment. If you have the `t3_mcp_server_update` tool, call it with
  `name: "physical"` and `server: { url: "http://127.0.0.1:7878/mcp" }`. Pass `environmentId` for another machine.
  Otherwise ask the person to add it in **Settings → MCP servers**.
- **Claude Code without T3 Code:**

  ```sh
  claude mcp add --transport http --scope user physical http://127.0.0.1:7878/mcp
  ```

**Check:** the server appears in the harness's MCP list (`t3_mcp_servers_read`, or `claude mcp list`). A thread only
loads MCP tools when it starts, so your current thread may not see them.

## 6. Hand over

Tell the person, briefly:

1. What you installed, and on which machines.
2. That `~/.claude/settings.json` has a new approval hook, and where the backup is.
3. **Approvals are only enforced for Claude Code** (including in T3 Code). Threads running Codex or other agents aren't
   gated by the hook. If they use those agents, offer to remove `extra = ["start_print", "camera"]` from
   `~/.config/physical-tools/server.toml` and restart the server (`systemctl --user restart physical-server`; macOS and
   Windows: `physical-server restart`). That turns print control off for everyone. [Why](docs/safety.md#what-this-does-not-protect-against).
4. To open a **new thread** and try a read-only request: *"What's on the printer, and how much filament is left?"*
5. How to update: on macOS and Windows as in step 4. On Linux `physical-update`. Hourly updates that wait until a restart is safe: `physical-update --auto on`.

## Troubleshooting

| Symptom | What to do |
| --- | --- |
| macOS, Windows: the server does not answer | `physical-server status` names its log, `~/.local/share/physical-tools/server.log`. |
| Windows: `invalid escape sequence` or a missing folder in `server.toml` | Write paths with `/`, or in single quotes. |
| `cad_build` says `no C compiler that knows C23` | macOS: `xcode-select --install`. Windows: MSYS2's `clang` was removed or moved; install it again (step 2) and build again. |
| `install.sh: jq is required` | Install `jq`, then rerun the installer. |
| `~/.claude/settings.json is not valid JSON` | Show the person the parse error (`jq . ~/.claude/settings.json`). Don't fix it without asking. |
| `systemctl --user` can't reach the bus | There is no user session (plain SSH or a container). Ask the person. `loginctl enable-linger "$USER"` keeps user services running after logout. |
| The health check fails | `journalctl --user -u physical-server -n 50`, then `physical-server doctor`. |
| `doctor` warns about OrcaSlicer | Put the AppImage in `~/Applications` (step 2) or set `[slicer] orca_path` in `server.toml`. |
| An agent's file can't be written, or `doctor` says the service may not write in a root | `physical-server allow-roots`, then `systemctl --user restart physical-server`. |
| Printer added after the first install | `server.toml` is never overwritten. Move it aside, write `printer.env` (step 3) and rerun `deploy/install.sh --enable`, then copy back any edits the person made. The `[[devices]]` block it writes is in `render_config` in [install.sh](server/deploy/install.sh). |
| `the build made no physical-cad` | The OpenCASCADE development files are missing (step 2). Nothing was installed. |
| `another install or update is running` | Wait for it to finish. Don't delete the lock. |

To remove it: on macOS and Windows `physical-server uninstall`, which also takes the hook out and keeps the config and the
data. On Linux `server/deploy/uninstall.sh`. It keeps the config, the data and the approval hook in
`~/.claude/settings.json`. Remove the hook by hand if the person wants it gone.
