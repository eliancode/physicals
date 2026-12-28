# Device goldens: registry, reconnect, plugin driver, fake printer

Recorded from the Rust crate `physical-device`. No network: plugins are local processes, printers are fakes.

## Files

| File | Holds |
|---|---|
| `plugin/<scenario>.json` | one plugin scenario: how to run it, driver calls and results, events, both directions of the pipe |
| `plugin.py` | the plugin used in them: the example plugin (`mock`) plus every misbehaviour as a mode |
| `plugin_rust_example.json` | proof that `plugin.py mock` and `examples/mock_printer_plugin.rs` put the same lines on the wire |
| `protocol_lines.json` | one plugin stdout line to what the driver makes of it |
| `registry.json` | registry and reconnect scenarios with attempt times and subscriber events |
| `fake_printer.json` | the built-in `fake` printer and driver: operations, results, broadcasts, status |
| `config.json` | `[[devices]]` / `[[plugins]]` TOML and defaults, `PluginDriver` config errors, error display texts |

Regenerate (from `server/`, about 40 s):

```text
cargo build --release -p physical-device --examples
./target/release/examples/golden_device            # an argument runs only that plugin scenario
```

The server's plugin protocol itself is described in `server/docs/device-plugin-protocol.md`.

## Using them from C

**Plugin scenarios.** Make a PluginConfig with `id` `"mock"` and command
`["python3", "-I", plugin.py, LOG, ...plugin_args]`, apply `plugin_config` (`{WORKDIR}`: any directory), connect with
device id `dev_p`, name `Plugin printer` and `device_config`, then run `steps[].do`:
`status`, `upload` (`len` bytes of `g`), `start` (`level_bed`), `pause`, `resume`, `stop`, `snapshot`, `time_lapse`,
`info` (device info and profile), `sleep` (`ms`), `{"concurrent": [a, b]}` (b starts 100 ms after a). Compare
`result`, `status_events` and the `wire` lines (`in` = what the driver wrote). `processes` says how many started and
which were alive before and after the device was dropped; `temp_upload_files_left` must be 0.

Placeholders: `{PID_n}` the n-th process, `{TEMP_PATH}`, `{PLUGIN_PY}`, `{DIR}`. `t_ms` and `took_ms` are
measurements: check them against the limits below, not for equality. Compare events by order and state; with a fast
crash loop two events can share a millisecond.

**Registry.** `steps[].do` uses the ops above plus `load` (the `[[devices]]` list), `remove_device`,
`add_device_with_id`. The C test needs a scripted driver (ids `scripted`, and `scripted-profile` with the static
profile shown in `load`): `connect` takes the next entry of `config.outcomes` for that device (the last repeats),
waits `takes_ms`, fails with `error`/`message` or returns a fake printer with `config.model`.

## Behaviour to keep

**Protocol driver**

- One process per device; command run directly (no shell); env added to the server's; own working directory optional.
- Requests are compact JSON in key order `id`, `method`, `params`, one per line. `id` counts from 1 per process.
  `info` params: `protocol`, `device_id`, `name`, `config`. `upload`: `file_name`, `size`, then `data_b64` or `path`.
  `start`: `file_name`, `level_bed` (`time_lapse` is not forwarded).
- connect = start, `info`, `profile`. A restart sends `info` only, then `status` (broadcast if it succeeds; if that
  call times out the new process is killed too).
- `profile.time_lapse` is forced to false. `info.protocol` above 1 is refused; missing is fine.
- stdout: empty and whitespace-only lines are skipped; a bad line is logged and ignored; a line with an `event` key is
  an event whatever else it has; a response needs an unsigned integer `id` (not `1.0`, not `"1"`); `ok` must be the
  boolean true. No line length limit (10 MB accepted). A line that is not UTF-8 ends the reading: the process is killed.
- stderr is the plugin's log. stdout closing kills the process.
- Limits: `call_timeout_ms` (15000) for everything but `upload` (`upload_timeout_ms`, 300000). The limit covers writing
  the request too. A timeout kills the process and fails every other waiting call.
- A call that dies with the process is `unreachable`; the text is `plugin closed its output` or
  `plugin process exited`, whichever is noticed first (a race: accept either).
- `status` on a dead or timed-out plugin is an offline status, not an error. Commands are `unreachable`
  ("plugin is not running (restarting)" when there is no process).
- Temp file for uploads over `inline_upload_max_bytes` (262144; equal stays inline): `$TMPDIR/physical-upload-XXXXXX`,
  mode 0600, deleted when the call returns, whatever happened.
- Restart: broadcast offline "plugin process exited", wait, start. Waits double from `restart_backoff_ms` (1000, at
  least 1) to `restart_backoff_max_ms` (30000, at least the first), also across failed handshakes; reset to the first
  only when the process that died had been up 30 s or more.
- Dropping the device kills the process.

**Registry and reconnect**

- `load`: unknown driver and repeated id are rejected; everything else registers. A failed connect of **any** kind
  registers an offline wrapper that retries every 15 s, counted from the end of the previous attempt.
- Offline wrapper: info has `driver` = `model` = the driver id; profile = the driver's static profile, else zeros with
  `preset_family` = driver id; `status` is offline with the last connect error as message; every command is
  `unreachable` "device is offline, reconnecting (LAST ERROR)".
- After the connect: subscribe to the device, publish it, send one status to subscribers, then relay.
- `add_device` fails and registers nothing when the connect fails. Removing a device stops its retries.
- A null device config reaches the driver as `{}`. The name defaults to the id. Listings keep registration order.

**The fake printer** (`fake` driver): see `fake_printer.json`; time moves only on `advance` unless `auto_tick_ms` is
set. It is for tests; the auto tick is not recorded here.
