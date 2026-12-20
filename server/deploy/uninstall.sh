#!/usr/bin/env bash
# Stop and remove the physical-server user service and its binary.
# Leaves alone: server.toml, the access-code file, the data directory (events, blobs), the CAD venv, and
# ~/.claude/settings.json (the ask hook stays; remove it by hand if you no longer want it).
set -euo pipefail

CONF_BASE="${XDG_CONFIG_HOME:-$HOME/.config}"
UNIT="physical-server.service"
UNIT_FILE="$CONF_BASE/systemd/user/$UNIT"
BIN="$HOME/.local/bin/physical-server"

if [ -d "$HOME/.local/share/physical-tools" ]; then
  exec 9>"$HOME/.local/share/physical-tools/update.lock"
  flock -n 9 || { echo "Update in progress; retry uninstall when it finishes." >&2; exit 1; }
fi
echo "Physical tools / Uninstall"
echo "[1/4]  Disable automatic updates"
systemctl --user disable --now physical-update.timer 2>/dev/null || true
hook="$HOME/.config/omarchy/hooks/post-update.d/physical-tools.hook"
if cmp -s "$hook" "$(dirname "$0")/physical-tools.hook"; then rm -f "$hook"; fi
rm -f "$CONF_BASE/systemd/user/physical-update."{timer,service} "$HOME/.local/bin/physical-update"

echo "[2/4]  Stop and disable $UNIT"
if systemctl --user cat "$UNIT" >/dev/null 2>&1; then
  systemctl --user disable --now "$UNIT" || true
else
  echo "    unit not loaded: nothing to stop"
fi

echo "[3/4]  Remove the unit file and reload systemd"
if [ -e "$UNIT_FILE" ]; then
  rm -f "$UNIT_FILE"
  echo "    removed $UNIT_FILE"
fi
rm -f "$UNIT_FILE.d/roots.conf"
rmdir "$UNIT_FILE.d" 2>/dev/null || true
systemctl --user daemon-reload || true
systemctl --user reset-failed "$UNIT" 2>/dev/null || true

echo "[4/4]  Remove the binary"
if [ -e "$BIN" ]; then
  rm -f "$BIN"
  echo "    removed $BIN"
else
  echo "    $BIN not present"
fi

echo
echo "Kept for later use:"
echo "    $CONF_BASE/physical-tools/server.toml and cc2.access_code"
echo "    $HOME/.local/share/physical-tools (events, blobs, slicer work)"
echo "    $HOME/.claude/settings.json and hooks/physical-ask-print.sh (the print ask hook)"
echo "    the MCP registration: claude mcp remove --scope user physical"
