# Device plugin protocol (version 1)

A **plugin** adds a printer the server does not ship a driver for, without forking the server. It is an executable the server runs as a child process and talks to over **stdin and stdout, one JSON object per line** (UTF-8, `\n`-terminated). The server speaks first; the plugin answers. Code: `crates/physical-device/src/plugin/`; a working example is `crates/physical-device/examples/mock_printer_plugin.rs`.

## Wiring it in

In the server's config, declare the plugin (it becomes a driver with that id) and then devices that use it:

```toml
[[plugins]]
id = "acme-x1"                       # driver id, what devices name in `driver`
command = ["/opt/physical/plugins/acme-x1", "--verbose"]   # run directly, no shell
env = { ACME_REGION = "eu" }         # optional
# optional limits, shown with their defaults:
# call_timeout_ms = 15000            # info, profile, status, start, pause, resume, stop
# upload_timeout_ms = 300000         # upload
# restart_backoff_ms = 1000          # first wait after a crash; doubles up to the maximum
# restart_backoff_max_ms = 30000
# inline_upload_max_bytes = 262144   # larger uploads go through a temp file

[[devices]]
id = "dev_shelf"
name = "Shelf printer"
driver = "acme-x1"
[devices.config]                     # passed to the plugin untouched, in `info`
host = "192.168.1.60"
```

In code: `registry.register_plugin(PluginConfig { .. })`, or `registry.register_driver(Arc::new(PluginDriver::new(cfg)?))`.

## Rules

- **stdout is the protocol, nothing else.** Log to stderr (the server shows it at debug level). A stdout line that is not valid protocol is logged and ignored.
- **One process per device.** The plugin handles one printer; the server starts it per configured device.
- **The plugin may answer requests in any order**, and may take its time, within the timeouts. Match responses to requests by `id`. Requests are sent without waiting for earlier ones to finish, so a plugin that handles one at a time can just read, answer, repeat.
- **When stdin closes, exit.** The server also kills the process when the device is removed or the server stops.
- **File names are plain names** (no `/`, `\`, `..`, control characters); the server refuses anything else before it reaches the plugin. Still, never use `file_name` as a path on your disk without your own checks.

## Messages

### Request (server to plugin)

```json
{"id": 12, "method": "status", "params": {}}
```

`id` is a positive integer, unique per process. `params` is an object (empty when a method has none).

### Response (plugin to server)

Success:

```json
{"id": 12, "ok": true, "result": { ... }}
```

Failure:

```json
{"id": 12, "ok": false, "error": {"kind": "refused", "message": "printer is busy"}}
```

`kind` is one of:

| kind | meaning |
|---|---|
| `unreachable` | the printer cannot be reached right now |
| `refused` | the printer will not do it (wrong state, file not uploaded, bad credentials) |
| `unsupported` | this printer cannot do that at all |
| `other` | anything else (also used for an unknown kind) |

### Event (plugin to server, any time)

Unsolicited. It carries no `id`:

```json
{"event": "status", "status": {"state": "printing", "progress": 0.31, "layer": 120, "total_layers": 380}}
```

Send one whenever the printer's state changes, and periodic progress ticks while it prints. The server forwards each to everyone watching the printer (the print manager logs state changes; progress ticks are live only). Unknown event kinds are ignored.

## Methods

### `info` (always the first request)

The handshake. The server sends the plugin its device configuration:

```json
{"id": 1, "method": "info", "params": {"protocol": 1, "device_id": "dev_01926f...", "name": "Shelf printer", "config": {"host": "192.168.1.60"}}}
```

Answer with the model line and the protocol version you speak:

```json
{"id": 1, "ok": true, "result": {"model": "Acme X1", "protocol": 1}}
```

If `protocol` is higher than the server's, the server refuses the plugin. Do not touch the printer's network before this request, because the config arrives here. After a crash the server starts a fresh process and sends `info` again, so it must work every time.

### `profile`

What the printer can do (slicer preset family and limits):

```json
{"id": 2, "ok": true, "result": {"bed_mm": [180, 180, 150], "nozzle_mm": 0.4, "preset_family": "acme-x1", "materials": ["PLA", "PETG"]}}
```

`preset_family` names the slicer preset set to use; ask the server's owner which exist. Asked once per server start.

### `status`

The printer's current status. An unreachable printer is a normal answer, `"state": "offline"`, not an error.

```json
{"id": 3, "ok": true, "result": {
  "state": "printing",
  "progress": 0.31, "layer": 120, "total_layers": 380, "remaining_s": 2400,
  "nozzle_c": 215.0, "bed_c": 60.0, "job_file": "part.gcode", "message": null
}}
```

`state` is required and one of `offline`, `idle`, `preparing`, `printing`, `paused`, `finished`, `error`, `busy`. Everything else is optional (leave it out or `null`). `progress` is 0.0 to 1.0. Use `message` for a human-readable detail such as an error text. The server adds the device id and a timestamp. The same object is the `status` field of events.

Use `busy` for a file transfer that does not start a print. For a job stopped on the printer, send `state: "finished"`
with `job_cancelled: true`. Without that flag the server treats `finished` as success and deducts the full estimated
weight from the loaded spool. For a print that ends early it deducts what the G-code uses up to the furthest `layer` you
reported, so send `layer` and `total_layers` if the printer has them. With only `progress` the figure is rough.

### `upload`

Put a G-code file on the printer's storage. The file arrives in one of two forms:

```json
{"id": 4, "method": "upload", "params": {"file_name": "part.gcode", "size": 5120, "data_b64": "RzI4Cg..."}}
{"id": 5, "method": "upload", "params": {"file_name": "big.gcode", "size": 48000000, "path": "/tmp/physical-upload-AbC123"}}
```

- `data_b64`: the bytes, standard base64, for files up to `inline_upload_max_bytes` (256 KiB by default).
- `path`: a temp file on the same machine holding the bytes. It is readable by the plugin and **deleted by the server as soon as you answer**, so read or copy it before responding. Do not keep the path.

`size` is the byte count of the file in both cases. Answer `{"ok": true, "result": {}}` when the printer has the whole file. Uploads can take long (limit `upload_timeout_ms`); if your protocol to the printer is slow, answer only when finished.

### `start`

Start a previously uploaded file.

```json
{"id": 6, "method": "start", "params": {"file_name": "part.gcode", "level_bed": false}}
```

`level_bed: true` asks for the printer's bed leveling before the print (a per-print choice; ignore it if the printer cannot). Answer `refused` if the file was not uploaded or the printer is not ready.

### `pause`, `resume`, `stop`

No parameters. Answer `ok` once the printer has accepted the command, or `refused` when it does not apply to the current state (for example `pause` while idle).

## Supervision and failure handling

- **Crash or exit:** every request in flight fails with `unreachable`, the server broadcasts the device as `offline`, waits `restart_backoff_ms` (doubling after each failed restart, up to `restart_backoff_max_ms`, reset after the plugin stayed up 30 s) and starts a new process with a fresh `info`. Meanwhile `status` answers `offline` and commands fail with `unreachable`.
- **Timeout:** a request that is not answered within its limit fails with `unreachable` and the process is **killed and restarted** (a plugin that stopped answering is treated as crashed). So answer promptly, and answer `upload` only when it is done.
- **Cannot start at all** (program missing, handshake fails): at server start the device is registered as offline and retried every 15 seconds; the server itself still starts.
- **Server stops or the device is removed:** the process is killed.

## Try the example

```text
cargo build -p physical-device --example mock_printer_plugin
printf '%s\n' '{"id":1,"method":"info","params":{"config":{}}}' '{"id":2,"method":"status","params":{}}' \
  | target/debug/examples/mock_printer_plugin
```

Writing a plugin in another language only needs a line reader and a JSON library. The example is about 150 lines of Rust; the structure is: read a line, parse, switch on `method`, write one response line, flush.
