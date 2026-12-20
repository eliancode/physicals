#!/usr/bin/env bash
# Install the physical-tools server as a systemd user service, for Claude Code / T3 Code on this machine.
#
#   deploy/install.sh --dry-run     print what each step would do. Changes nothing.
#   deploy/install.sh               do it, but do not start the service.
#   deploy/install.sh --enable      do it, and enable and start physical-server.service now.
#
# Steps: a) build and install the binary, b) set up the CAD worker's Python venv, c) write the config (only if it
# does not exist yet), d) install the systemd user unit, e) add the Claude Code ask hook to ~/.claude/settings.json,
# f) print how to register the MCP server, g) health check when the service runs.
# Idempotent: re-running updates the binary, unit and ask hook; it never overwrites server.toml.
# The printer's access code is copied from printer.env into its own 600 file; it is never printed.
set -euo pipefail

DRY=0
ENABLE=0
for arg in "$@"; do
  case "$arg" in
    --dry-run) DRY=1 ;;
    --enable) ENABLE=1 ;;
    -h|--help) sed -n '2,12{s/^# \{0,1\}//;p;}' "$0"; exit 0 ;;
    *) echo "install.sh: unknown argument: $arg (try --help)" >&2; exit 2 ;;
  esac
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"   # the server workspace root (this checkout)
CONF_BASE="${XDG_CONFIG_HOME:-$HOME/.config}"
CONF_DIR="$CONF_BASE/physical-tools"
CONFIG="$CONF_DIR/server.toml"
ACCESS_CODE_FILE="$CONF_DIR/cc2.access_code"
DATA_DIR="$HOME/.local/share/physical-tools"
BIN_DIR="$HOME/.local/bin"
UNIT_DIR="$CONF_BASE/systemd/user"
UNIT="physical-server.service"
PRINTER_ENV="$CONF_DIR/printer.env"
CLAUDE_SETTINGS="$HOME/.claude/settings.json"
ORCA_DIR="$HOME/Applications"
LISTEN="127.0.0.1:7878"
TODAY="$(date +%F)"
TMP_CLEAN=""
trap 'if [ -n "$TMP_CLEAN" ]; then rm -f "$TMP_CLEAN"; fi' EXIT

step() { printf '\n[%s/8]  %s\n' "$1" "$2"; }
say() { printf '    %s\n' "$*"; }
die() { echo "install.sh: $*" >&2; exit 1; }

# Run a command, or only print it in dry-run mode.
run() {
  if [ "$DRY" -eq 1 ]; then
    say "[dry-run] would run: $*"
  else
    say "running: $*"
    "$@"
  fi
}

# Value of KEY in printer.env, quotes stripped. The file is parsed, not sourced. Prints nothing and fails if absent.
env_value() {
  local key="$1" line
  [ -f "$PRINTER_ENV" ] || return 1
  line="$(grep -E "^[[:space:]]*${key}=" "$PRINTER_ENV" | tail -n 1)" || return 1
  [ -n "$line" ] || return 1
  line="${line#*=}"
  case "$line" in
    \"*\") line="${line:1:${#line}-2}" ;;
    \'*\') line="${line:1:${#line}-2}" ;;
  esac
  printf '%s' "$line"
}

valid_host() { [[ "$1" =~ ^[A-Za-z0-9._:-]+$ ]]; }
valid_serial() { [[ "$1" =~ ^[A-Za-z0-9_-]+$ ]]; }

# Read the printer settings once (read-only). Only the host and serial are kept as text; the code is never stored.
PRINTER_HOST=""
PRINTER_SN=""
HAS_CODE=0
HAS_DEVICE=0
if [ -f "$PRINTER_ENV" ]; then
  PRINTER_HOST="$(env_value PHYSICAL_PRINTER_HOST || true)"
  PRINTER_SN="$(env_value PHYSICAL_PRINTER_SN || true)"
  if [ -n "$(env_value PHYSICAL_PRINTER_ACCESS_CODE || true)" ]; then HAS_CODE=1; fi
  if [ -n "$PRINTER_HOST" ] && valid_host "$PRINTER_HOST" && [ "$HAS_CODE" -eq 1 ]; then
    HAS_DEVICE=1
  fi
  if [ -n "$PRINTER_SN" ] && ! valid_serial "$PRINTER_SN"; then
    PRINTER_SN=""
  fi
fi

# The Orca AppImage, the same choice orca.rs makes: the last OrcaSlicer*.AppImage in ~/Applications, sorted.
ORCA_BIN=""
for img in "$ORCA_DIR"/OrcaSlicer*.AppImage; do
  if [ -f "$img" ]; then ORCA_BIN="$img"; fi
done

for tool in jq uv cargo curl systemctl git python3 flock; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    if [ "$tool" = jq ]; then die "jq is required to merge ~/.claude/settings.json (install it, e.g. pacman -S jq)"; fi
    echo "install.sh: note: $tool is not on PATH; the step that needs it will fail" >&2
  fi
done

echo "Physical tools / Installation"
[ "$DRY" -eq 1 ] && echo "Dry run: nothing will be changed. Read-only checks still run."
if [ "$DRY" -eq 0 ]; then
  mkdir -p "$DATA_DIR"
  exec 9>"$DATA_DIR/update.lock"
  flock -n 9 || die "another install or update is running"
fi

# ---- a. binary -------------------------------------------------------------------------------------------------------
step 1 "Build and install the server"
say "source: $HERE (workspace root)"
if [ "$DRY" -eq 1 ]; then
  say "[dry-run] would run: cargo build --release -p physical-server (in $HERE)"
  say "[dry-run] would install target/release/physical-server to $BIN_DIR/physical-server (mode 755)"
else
  (cd "$HERE" && cargo build --release -p physical-server)
  TARGET_DIR="${CARGO_TARGET_DIR:-$HERE/target}"
  echo unknown > "$DATA_DIR/installed-revision"
  install -Dm755 "$TARGET_DIR/release/physical-server" "$BIN_DIR/physical-server"
  say "installed $BIN_DIR/physical-server"
fi

# ---- b. CAD worker ---------------------------------------------------------------------------------------------------
CAD_DIR="$DATA_DIR/workers/cad"
step 2 "Set up the CAD worker"
say "destination: $CAD_DIR"
say "a copy, so the server keeps working when this checkout moves or a worktree is removed"
say "creates $CAD_DIR/.venv (Python 3.12) with uv; safe to re-run"
run mkdir -p "$CAD_DIR"
run cp -r "$HERE/workers/cad/cad_build.py" "$HERE/workers/cad/pyproject.toml" "$HERE/workers/cad/setup.sh" "$HERE/workers/cad/README.md" "$CAD_DIR/"
run "$CAD_DIR/setup.sh"

# ---- c. config and access code ---------------------------------------------------------------------------------------
# T3 Code's threads without a project work in ~/.t3/scratch.
ROOTS="\"$HOME/Repos\""
if [ -d "$HOME/.t3/scratch" ]; then ROOTS="$ROOTS, \"$HOME/.t3/scratch\""; fi
render_config() {
  cat <<TOML
# Written by deploy/install.sh on $TODAY. install.sh never overwrites this file: edit it by hand.
# Every field is documented in crates/physical-server/src/config.rs.

listen = "$LISTEN"
data_dir = "$DATA_DIR"
roots = [$ROOTS]

[permissions]
mode = "plan"
extra = ["start_print", "camera"]
TOML
  if [ -n "$ORCA_BIN" ]; then
    printf '\n[slicer]\norca_path = "%s"\n' "$ORCA_BIN"
  fi
  cat <<TOML

[cad]
python = "$CAD_DIR/.venv/bin/python"
script = "$CAD_DIR/cad_build.py"

# A record of each print, with photos if you want them. Off by default, and only ever written to this computer's disk:
# nobody collects it. See docs/print-log.md.
# [print_log]
# enabled = true
# photos = true
TOML
  if [ "$HAS_DEVICE" -eq 1 ]; then
    cat <<TOML

[[devices]]
id = "cc2"
name = "Centauri Carbon 2"
driver = "elegoo-cc2"

[devices.config]
host = "$PRINTER_HOST"
TOML
    if [ -n "$PRINTER_SN" ]; then printf 'serial = "%s"\n' "$PRINTER_SN"; fi
    printf 'access_code_file = "%s"\n' "$ACCESS_CODE_FILE"
  fi
}

step 3 "Configure the server"
say "$CONFIG"
if [ -e "$CONFIG" ]; then
  say "exists: leaving it unchanged"
elif [ "$DRY" -eq 1 ]; then
  say "[dry-run] would create $CONFIG with the content below (host shown; access code is never in the config)"
  render_config | sed 's/^/        | /'
else
  mkdir -p "$CONF_DIR" "$DATA_DIR"
  TMP_CLEAN="$(mktemp "$CONF_DIR/.server.toml.XXXXXX")"
  render_config > "$TMP_CLEAN"
  mv -n "$TMP_CLEAN" "$CONFIG"
  TMP_CLEAN=""
  say "wrote $CONFIG"
fi
if [ "$HAS_DEVICE" -eq 0 ]; then
  say "note: no usable printer settings in $PRINTER_ENV (need PHYSICAL_PRINTER_HOST and PHYSICAL_PRINTER_ACCESS_CODE);"
  say "      the config has no [[devices]] entry for the CC2 unless you add one by hand"
fi

step 4 "Store the printer access code privately"
say "$ACCESS_CODE_FILE (mode 600)"
if [ "$HAS_CODE" -ne 1 ]; then
  say "no PHYSICAL_PRINTER_ACCESS_CODE in $PRINTER_ENV: skipped"
elif [ "$DRY" -eq 1 ]; then
  say "[dry-run] would write the access code from printer.env to $ACCESS_CODE_FILE (mode 600, value not shown)"
else
  mkdir -p "$CONF_DIR"
  old_umask="$(umask)"
  umask 077
  TMP_CLEAN="$(mktemp "$CONF_DIR/.cc2.XXXXXX")"
  printf '%s\n' "$(env_value PHYSICAL_PRINTER_ACCESS_CODE)" > "$TMP_CLEAN"
  chmod 600 "$TMP_CLEAN"
  mv -f "$TMP_CLEAN" "$ACCESS_CODE_FILE"
  TMP_CLEAN=""
  umask "$old_umask"
  say "wrote $ACCESS_CODE_FILE (mode 600)"
fi

# ---- d. systemd user unit --------------------------------------------------------------------------------------------
step 5 "Install the systemd user service"
run install -Dm755 "$HERE/deploy/physical-update" "$BIN_DIR/physical-update"
for file in physical-update.service physical-update.timer; do
  run install -Dm644 "$HERE/deploy/$file" "$UNIT_DIR/$file"
done
say "Update with physical-update; opt into hourly checks with physical-update --auto on"
if [ "$DRY" -eq 1 ]; then
  say "[dry-run] would install $HERE/deploy/physical-server.service to $UNIT_DIR/$UNIT (mode 644)"
  say "[dry-run] would run: physical-server allow-roots (the service may write in the config's roots; daemon-reload)"
else
  install -Dm644 "$HERE/deploy/physical-server.service" "$UNIT_DIR/$UNIT"
  say "installed $UNIT_DIR/$UNIT"
  "$BIN_DIR/physical-server" allow-roots --config "$CONFIG" | sed 's/^/    /'
fi
if [ "$ENABLE" -eq 1 ]; then
  if systemctl --user is-active --quiet "$UNIT" 2>/dev/null; then
    run systemctl --user enable "$UNIT"
    run systemctl --user restart "$UNIT"
  else
    run systemctl --user enable --now "$UNIT"
  fi
else
  say "not enabled or started (pass --enable to do that)"
  if systemctl --user is-active --quiet "$UNIT" 2>/dev/null; then
    say "the service is already running: restart it to load the new binary: systemctl --user restart physical-server"
  fi
fi

# ---- e. Claude Code ask hook -----------------------------------------------------------------------------------------
# start_print, cancel_print, printer_snapshot and export_time_lapse (the camera) always ask the person, through a PreToolUse hook that answers "ask". Not a permissions.ask
# rule: with any `mcp__` ask rule present, T3 Code stops treating read-only MCP App tools as read-only and pops up
# "Allow physical to run preview_data?" on every layer page of the viewer. The old rules are removed (only ours).
HOOK_SRC="$HERE/deploy/ask-print.sh"
HOOK_DST="$HOME/.claude/hooks/physical-ask-print.sh"
HOOK_MATCHER='mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse)'
merge_ask_hook() {
  jq --arg cmd "$HOOK_DST" --arg matcher "$HOOK_MATCHER" '
    .permissions = (.permissions // {})
    | .permissions.ask = ((.permissions.ask // []) | map(select(. != "mcp__physical__start_print" and . != "mcp__physical__cancel_print")))
    | if (.permissions.ask | length) == 0 then del(.permissions.ask) else . end
    | if (.permissions | length) == 0 then del(.permissions) else . end
    | .hooks = (.hooks // {})
    | .hooks.PreToolUse = ((.hooks.PreToolUse // [])
        | map(select(((.hooks // []) | any(.command == $cmd)) | not))
        + [{matcher: $matcher, hooks: [{type: "command", command: $cmd, timeout: 10}]}])
  '
}

step 6 "Set up approval prompts in Claude Code"
say "$CLAUDE_SETTINGS"
say "hook: $HOOK_DST on $HOOK_MATCHER (PreToolUse, answers ask); removes the old mcp__physical__ ask rules"
if [ -f "$CLAUDE_SETTINGS" ] && ! jq -e . "$CLAUDE_SETTINGS" >/dev/null 2>&1; then
  die "$CLAUDE_SETTINGS is not valid JSON; fix it by hand. Nothing was changed."
fi
if [ "$DRY" -eq 1 ]; then
  say "[dry-run] would copy $HOOK_SRC to $HOOK_DST"
  if [ -f "$CLAUDE_SETTINGS" ]; then
    say "[dry-run] would back up to $CLAUDE_SETTINGS.bak-$TODAY (unless that exists)"
    say "[dry-run] resulting hooks.PreToolUse and permissions would be:"
    merge_ask_hook < "$CLAUDE_SETTINGS" | jq -c '{PreToolUse: .hooks.PreToolUse, permissions: .permissions}' | sed 's/^/        /'
  else
    say "[dry-run] would create $CLAUDE_SETTINGS with the hook"
    echo '{}' | merge_ask_hook | jq -c '.hooks.PreToolUse' | sed 's/^/        /'
  fi
else
  mkdir -p "$(dirname "$CLAUDE_SETTINGS")" "$(dirname "$HOOK_DST")"
  install -m 755 "$HOOK_SRC" "$HOOK_DST"
  say "installed $HOOK_DST"
  if [ -f "$CLAUDE_SETTINGS" ]; then
    if [ -e "$CLAUDE_SETTINGS.bak-$TODAY" ]; then
      say "backup $CLAUDE_SETTINGS.bak-$TODAY exists: keeping it"
    else
      cp -p "$CLAUDE_SETTINGS" "$CLAUDE_SETTINGS.bak-$TODAY"
      say "backed up to $CLAUDE_SETTINGS.bak-$TODAY"
    fi
  fi
  TMP_CLEAN="$(mktemp "$CLAUDE_SETTINGS.XXXXXX")"
  if [ -f "$CLAUDE_SETTINGS" ]; then
    merge_ask_hook < "$CLAUDE_SETTINGS" > "$TMP_CLEAN"
    chmod "$(stat -c %a "$CLAUDE_SETTINGS")" "$TMP_CLEAN"
  else
    echo '{}' | merge_ask_hook > "$TMP_CLEAN"
    chmod 644 "$TMP_CLEAN"
  fi
  jq -e . "$TMP_CLEAN" >/dev/null
  mv -f "$TMP_CLEAN" "$CLAUDE_SETTINGS"
  TMP_CLEAN=""
  say "updated $CLAUDE_SETTINGS (atomic replace)"
fi

# ---- f. how to connect --------------------------------------------------------------------------------------------------
step 7 "Connect Claude Code and T3 Code"
say "Run this command yourself to register the server:"
say "claude mcp add --transport http --scope user physical http://127.0.0.1:7878/mcp"
say "T3 Code runs Claude Code, so the same registration serves it. Details: docs/install.md"

# ---- g. health --------------------------------------------------------------------------------------------------------
step 8 "Check the service"
if systemctl --user is-active --quiet "$UNIT" 2>/dev/null; then
  if [ "$DRY" -eq 1 ]; then
    say "[dry-run] would run: curl -fsS http://127.0.0.1:7878/health"
  else
    # The server answers once the printer link is tried, which takes a second or two after a (re)start.
    ok=0
    for _ in $(seq 1 20); do
      if curl -fsS "http://127.0.0.1:7878/health"; then ok=1; break; fi
      sleep 0.5
    done
    [ "$ok" -eq 1 ] || die "the health check failed: journalctl --user -u physical-server -n 50"
    echo
  fi
else
  say "the service is not running: skipped. Start it with: $0 --enable"
fi

if [ "$DRY" -eq 1 ]; then
  echo
  echo "Dry run complete. No changes made."
elif git -C "$HERE" diff --quiet HEAD -- . && revision="$(git -C "$HERE" rev-parse HEAD)"; then
  echo "$revision" > "$DATA_DIR/installed-revision"
fi
