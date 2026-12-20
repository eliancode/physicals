#!/usr/bin/env bash
# Claude Code PreToolUse hook for start_print, cancel_print, printer_snapshot and export_time_lapse: always ask
# the person, also in Full access.
# Installed by install.sh to ~/.claude/hooks/physical-ask-print.sh and wired to the matcher
# mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse).
#
# Why a hook and not a `permissions.ask` rule: T3 Code treats every MCP App tool call as needing approval as soon as
# any `ask` or `deny` rule for an `mcp__` tool exists, because it cannot tell which tool the rule covers. That made the
# 3D viewer's `preview_data` (read-only) pop up "Allow physical to run preview_data?" on every layer page. A hook's
# "ask" is enforced the same way (also in bypass mode) but is not in the rule list T3 reads.
set -euo pipefail
input="$(cat)"
tool="$(jq -r '.tool_name // ""' <<<"$input" 2>/dev/null || true)"
not_before="$(jq -r '.tool_input.not_before // ""' <<<"$input" 2>/dev/null || true)"
case "$tool" in
  *start_print)
    reason="Print now? Approve only if the bed is clear and the correct filament is loaded."
    if [ -n "$not_before" ]; then
      reason="Schedule an automatic start for $not_before? Approve only if the correct filament is loaded and the bed is clear and will stay clear until then."
    fi ;;
  *cancel_print) reason="Cancel this job? This stops a running print or removes a waiting job from the queue." ;;
  *printer_snapshot) reason="Take a photo inside the printer? The camera image will be shared in this chat." ;;
  *export_time_lapse) reason="Save this print's time-lapse video into the project? It shows the inside of the printer." ;;
  *) exit 0 ;;
esac
jq -nc --arg r "$reason" '{hookSpecificOutput: {hookEventName: "PreToolUse", permissionDecision: "ask", permissionDecisionReason: $r}}'
