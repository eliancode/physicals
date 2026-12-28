# Goldens: print manager (`physical-printing`)

Recorded from the Rust print manager. This crate decides whether a real printer starts: the C code must match every
result, every logged event and every call to the printer.

Regenerate: `cd server && cargo run --release -p physical-printing --example golden`. Output is the same every run.
Sources: `crates/physical-printing/examples/golden/` (`main.rs` is the interpreter, `scenarios.rs` the scripts).

## Files

| File | Holds |
|---|---|
| `index.json` | `base_ms` and the scenario names |
| `pure.json` | `validate_schedule_time(at, now)`, `printer_file()` of a request, the allowed state moves, the terminal states |
| `scenarios/NN_name.json` | one script and what happened |

## A scenario

`config` (all `PrintConfig` fields, durations in ms), `printers` (profiles; printer N has id `dev_` + 32 hex digits of
N+1, starts `idle`), `steps`, `analyzer_calls`, `final_queue`, `after_restart`.

Each step: `step` (the call), `result` (`{"ok": value}` or `{"error": {"kind": "refused" | "not_found" | "other",
"text": Display string}}`), `events` (rows appended during the step), `device_calls` (upload/start/stop the printer
got; `ok` says whether it accepted), `view` (only when it changed: queue, active, scheduled, on_printer, requests
with state/reason/printer file, spools, waiting_count, availability per printer at the current clock, bed_uses).

`after_restart`: a new manager is opened on the finished log; `view` is what it shows, `events` what it wrote while
opening.

An event row: `seq`, `ts`, `stream` (the stream key), `type`, `v`, `data` (**the exact text** of the SQLite `data`
column: keys in struct order, `type` first, f32 written as the f64 it widens to, e.g. `0.20000000298023224`).

## The test doubles a C test needs

- **Clock.** "Now" is `base_ms` plus the clock offset (0 until `set_clock`). Event `ts`, `created`, `updated` and
  `ts` of a printer status use it. `now_ms`, `at_ms` in steps are offsets from `base_ms`. `created` of a request is
  recorded as the `ts` of its filing row. The Rust manager reads the real clock for `schedule_start`'s time check, so
  no scenario combines `set_clock` with scheduling.
- **Ids.** Requests are `preq_` and spools `spool_` + 32 hex digits counting from 1 in creation order. Real ids are
  time-ordered (UUIDv7), and lists sorted by id (spools, active, scheduled) rely on it. Ids like `preq_queued` were
  seeded by the script.
- **Log.** In memory, `append` is atomic; after `fail_log` it returns `storage error: disk full`. Rows pass through
  `Event::decode`, so an unknown `type` is kept as it is. It overwrites `status.ts` of `device_state_changed`.
- **Blobs.** By SHA-256. `get` of a missing one: `not found: blob <sha>`. `hold_blob_read` makes the next `get` wait.
- **Printer.** `status()` returns what `set_printer`/`report` last set. `fake` sets how calls behave (`ok`,
  `unreachable`, `refused`, `unsupported`, `other`; `upload` also `hold`: wait for `release_upload`). Error details:
  upload `connection reset` / refused `storage full`; start `no answer` / refused `door open`; stop `no route`;
  status `no route to host` / refused `not now`.
- **Analyzer.** Scripted, never the real G-code analysis: it returns the default report (42.5 g, 120 layers, 5400 s,
  220/60 C, bounds `[10,10,0.2,90,90,24]`, one passing check) with the fields of the last `analyzer` step replaced.
  `"nan"`, `"inf"` stand for those floats. Filament per layer (`filament_by_layer`) is the real one.

## Ops

Manager calls: `add_spool load_spool set_spool_weight remove_spool spool_history file start_next start_request
schedule_start unschedule start_due stage_queue cancel remove_from_queue withdraw (AgentPrintPort) reorder get queue
list_requests request_of_file availability refresh_device check_offline`. `report` = set the printer's status and call
`observe_status(status, now_ms)`; `set_printer` only sets it. Absent `bed_clear`/`filament_loaded` mean true, absent
`level_bed` false, absent `by` person.

Control: `put_blob`, `tamper_blob` (no `text`: delete), `analyzer`, `fake`, `unregister_printer`, `fail_log`,
`set_clock`, `append_log` (rows written behind the manager's back: its memory does not see them until `restart`),
`restart` (open a new manager on the same log, optionally with `config` changes), `watch` (run the watchers for `ms`
of real time), `spawn`/`join`/`abort`/`forget` (a call in the background; `abort` drops the caller, the start itself
goes on; `forget` is a process that dies and never comes back), `wait_upload` (until the printer's `upload` was entered
`count` times), `release_upload`, `hold_blob_read`, `wait_blob_read`, `release_blob_read`, `wait_state`.

`"$name"` in a step is a value saved earlier (`save`): a request or spool id, a blob reference, `"$<save>_gcode"` the
stored G-code of a filed request, `"$printer0"` a device id. A number as `printer` is its index.

## Not covered

The watchers' timing (rescan, lagged or closed status feeds, several printers at once) and the one-time offline
warning, which is only logged. Log lines are not recorded.
