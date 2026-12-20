"""Check the installed hook's decisions without a harness, server or printer."""

import json
import subprocess
import unittest
from pathlib import Path

HOOK = Path(__file__).with_name("ask-print.sh")


def prompt(tool, **args):
    payload = {"tool_name": f"mcp__physical__{tool}", "tool_input": args}
    return subprocess.check_output([HOOK], input=json.dumps(payload), text=True)


class ApprovalTests(unittest.TestCase):
    def test_sensitive_calls_always_ask_even_with_confirmations_supplied(self):
        for name in ("start_print", "cancel_print", "printer_snapshot", "export_time_lapse"):
            with self.subTest(tool=name):
                response = prompt(name, bed_clear=True, filament_loaded=True)
                decision = json.loads(response)["hookSpecificOutput"]
                self.assertEqual(decision["hookEventName"], "PreToolUse")
                self.assertEqual(decision["permissionDecision"], "ask")
                self.assertTrue(decision["permissionDecisionReason"])

    def test_later_start_shows_the_time_in_the_prompt(self):
        when = "2026-12-12T19:00:00+01:00"
        decision = json.loads(prompt("start_print", not_before=when))["hookSpecificOutput"]
        self.assertEqual(decision["permissionDecision"], "ask")
        self.assertIn(when, decision["permissionDecisionReason"])

    def test_inspecting_layers_does_not_prompt(self):
        self.assertEqual(prompt("preview_data"), "")
