# API

Served by `physical-server` on `http://127.0.0.1:7878` (plus the tailnet address when `tailscale = true`). No auth: the
tailnet and loopback are the trust boundary. The server never binds `0.0.0.0`. Shapes come from
`crates/physical-types/src/api.rs` and `event.rs`; `physical-server print-schema` prints the JSON Schema.

Two surfaces:

- `/mcp`: the endpoint coding agents use (Claude Code, and T3 Code through it). See below.
- `/v1/...` and `/health`: the HTTP API the person's own clients use (devices, print queue, filament, files, live
  stream).

## Conventions (HTTP)

- Bodies are JSON. Errors are `{"error": "<message>", "code": "<code>"}`. Internal failures are a generic
  `500 internal`; the detail goes to the server log only.
- Status codes: `400` for a malformed id or `websocket_required`; `404 not_found` and `unsupported_version`;
  `409 refused` (the print manager refused: nothing queued, printer busy, G-code changed since it was filed) and
  `device_refused`; `415 unsupported_media_type`; `422` for well-formed but unacceptable input (`invalid_body`,
  `invalid_query`, `confirmation_required`, `duplicate_ids`, `invalid_spool`); `malformed_json` and `bad_body`
  for unreadable bodies; `501 not_supported`; `503 device_unreachable`, and `/health` when a core service fails.
- Timestamps are Unix milliseconds. Ids are prefixed strings (`dev_…`, `preq_…`, `spool_…`).
- An unknown version (`/v7/...`) answers `404 unsupported_version` and names the versions served.

## Version-independent

| Method | Path | Returns |
|---|---|---|
| GET | `/health` | `Health`: `ok`, `server_version`, `uptime_s`, `event_seq`, `devices` (`device_id`, `name`, `reachable`), `print_requests_waiting`, `disk_free_bytes`, `warnings`. `200` when `ok`; `503` when the event log or a core service fails. An unreachable printer is a warning, not a failure. |
| GET | `/api/versions` | `{server_version, supported: ["v1"]}` |

## v1

### Devices

| Method | Path | Returns |
|---|---|---|
| GET | `/v1/devices` | `{devices: [{info, status}]}`. A printer that does not answer in 3 s is `offline`. |
| GET | `/v1/devices/{id}/status` | `DeviceStatus` |

When `state` is `finished`, the optional `job_cancelled: true` means the printer reported a stop rather than success.

### Print requests and queue

In this API a print starts only through `POST /v1/devices/{id}/start-next`, and only with a body saying both
`bed_clear: true` and `filament_loaded: true`; anything else is `422 confirmation_required`. `?level_bed=true` runs bed leveling first
(off by default). Agents file requests straight into the queue; a person starts them.

Outside this API the server also starts prints from the agent tools, from a scheduled start and from the queue card's
routes (`GET /viewer/queue?token=`, `POST /viewer/queue/start`, `/viewer/queue/reorder`, `/viewer/queue/remove` and `/viewer/queue/unschedule`, only for the viewer
app); see [safety.md](../../docs/safety.md).

| Method | Path | Body | Returns |
|---|---|---|---|
| GET | `/v1/print-requests/{id}` | | `PrintRequest` |
| POST | `/v1/print-requests/{id}/cancel` | | `PrintRequest` (recorded as the person's action) |
| GET | `/v1/queue` | | `{queue: [PrintRequest], active: [PrintRequest], scheduled: [ScheduledStart], on_printer: [id]}` |
| POST | `/v1/queue/reorder` | `{order: [id, ...]}` | `204`; `422 duplicate_ids`; `409 refused` |
| POST | `/v1/devices/{id}/start-next?level_bed=` | `{bed_clear, filament_loaded, level_bed?}` | `200` `PrintRequest`; `404` unknown device; `409 refused` |

### Filament

| Method | Path | Body | Returns |
|---|---|---|---|
| GET | `/v1/spools` | | `{spools: [Spool]}` |
| POST | `/v1/spools` | `{material, color, brand?, diameter_mm?, initial_g}` | `201` `Spool`; `422 invalid_spool` |
| POST | `/v1/spools/{id}/load` | `{device_id?}` (optional) | `204`; omit `device_id` to unload |
| POST | `/v1/spools/{id}/weight` | `{remaining_g, note?}` | `200` `Spool`; `409 refused` while a print runs from it, or for more than it had when new |
| GET | `/v1/spools/{id}/history` | | `SpoolHistory`: every logged change and the balance worked out again; also for a removed spool |
| DELETE | `/v1/spools/{id}` | | `204` |

### Blobs

`GET /v1/blobs/{sha256}` returns the bytes. Content-addressed: `Cache-Control: public, max-age=31536000, immutable`,
`ETag` = the hash, `304` on `If-None-Match`. The type comes from the content (STEP, STL, G-code, glTF, PNG), otherwise
`application/octet-stream`. Never HTML or SVG.

### Live stream

`GET /v1/stream?after=<seq>` upgrades to a WebSocket of JSON messages tagged by `type`:

- `event`: `{type, event: StoredEvent}`. Every logged row with `seq > after`, once and in order (the log is replayed,
  then live rows follow; no gaps, no duplicates at the handover).
- `device_status`: `{type, status}`. Live only, never logged.
- `lagged`: `{type, missed}`. The client was too slow; the server closes with code `1013`. Reconnect with `after` set
  to the last `seq` handled.

A shutdown closes open streams with `1001`.

## `/viewer/data`

`GET /viewer/data?kind=model|design|gcode|simulation&sha256=<hash>&page=<n>` returns one page of geometry for the viewer app (the same as
the `preview_data` tool), with `Access-Control-Allow-Origin: *`; `404` for an unknown file or page.

## `/viewer/app`

`GET /viewer/app?have=<version>` returns the current workbench for a card saved in a chat, `{app: "physical-viewer",
version, html}`, or `204` when `have` is that version. `Access-Control-Allow-Origin: *`, so `html` has a placeholder
where the card puts its token. Saved cards depend on this route: add fields if needed, but do not change it.

## `/mcp`

A POST without `Content-Type: application/json` is `415`, so a web page cannot call tools.

One endpoint: `POST http://127.0.0.1:7878/mcp`. The minimal MCP "Streamable HTTP" subset:

- Each request is one JSON-RPC 2.0 message (or a batch); the answer is `application/json`. The server never opens an
  SSE stream.
- Notifications get `202 Accepted`. `GET` and `DELETE` are `405`.
- Methods: `initialize`, `notifications/*`, `ping`, `tools/list`, `tools/call`, `resources/list`, `resources/read`.
  Other methods get `-32601`.
- `initialize` answers with the server `instructions` (`instructions.md` at the server root, the text agents read first:
  how to work with the person, the default layout, print rules) and the capabilities `tools` and `resources`.
- Tool results are text plus `structuredContent`. A refused call says which permission mode or capability would allow it
  and does nothing. Tool errors are readable messages, not transport errors.

Tools (registered in `crates/physical-tools/src/tools/mod.rs`): `physical_briefing`, `list_devices`, `printer_status`,
`printer_snapshot`, `export_time_lapse`, `queue_status`, `show_card`, `list_filament`, `list_presets`, `cad_build`,
`cad_inspect`, `cad_look`, `slice_model`, `file_print_request`,
`preview_data` (app-only), the print-control and filament tools (`start_print`, `unschedule_print`,
`cancel_print`, `reorder_queue`, `remove_from_queue`, `add_spool`, `load_spool`,
`set_spool_weight`, `spool_history`, `remove_spool`), feedback (`file_feedback`, `list_feedback`), and the memory of the physical world (`record_observation`,
`recall_observations`). Each call is checked against `[permissions]` before it
runs. Tools take absolute paths inside the `roots` folders only.

Resources: `resources/list` and `resources/read` serve `ui://physical/viewer` (the 3D viewer and queue-card MCP App,
from `apps/viewer.html` in the shell `apps/card.html`). Viewer tools carry `_meta.ui.resourceUri = "ui://physical/viewer"`.
