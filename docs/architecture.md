# Architecture

What the server owns, and why it is built the way it is. Decisions are written down with their reasons so they can be
challenged; where something is a pick rather than a hard requirement, it says so.

## The idea: tools, not an app

An agent harness (T3 Code, Claude Code, others) already provides the agent loop, the chat, providers, subagents and
approval prompts. What it lacks is the real world. So `physical-tools` is **only the missing part**: a server that
offers physical work as MCP tools, a briefing that tells agents how to use them, and one embedded viewer.

Consequences:

- **No separate dashboard.** Every feature is a tool that answers in chat. One MCP App renders models, G-code,
  printer and filament snapshots, and the live queue under the relevant tool calls. Only the 3D views load three.js.
- **No hosted pages.** The viewer pulls its data through an app-only tool (`preview_data`), which also works from
  another device. T3 Code refuses that once the thread's session has stopped, so the viewer then fetches the same pages
  from `GET /viewer/data` on the listen address. The queue card reads and starts through `/viewer/queue` the same way
  (see [safety.md](safety.md)). Saved cards also fetch the current viewer from the server, so they
  [update themselves](agents.md#the-viewer).
- **The same server works from a terminal, another harness or a phone**, because nothing depends on one client.

Alternatives that were rejected: building a separate agent development environment (months spent matching an existing
harness's chat, steering and provider support), and forking a harness (a diff to carry against a fast-moving
upstream). A fork remains the last resort if a feature ever needs a native panel.

## The server

It runs on Linux, macOS and Windows; [c.md](c.md#three-systems) says how one source does that.

One binary, `physical-server`, written in C23, with threads and blocking calls. It uses two libraries, SQLite and
OpenSSL; JSON, TOML, HTTP, WebSocket, MQTT and the archive formats are its own, so a library needs a reason. The CAD
program `physical-cad` is a second binary. This is software for one person's workshop, not a scaled service, which
is why the database is SQLite and why there is no auth layer.

- **The server owns the real-world state**: devices, the print queue, filament. A print keeps going when no chat is
  open, and "an agent prints on its own" has exactly one place to live.
- **External programs are supervised child processes:** the slicer and `physical-cad`. A hung or crashing one cannot
  take the server down.
- **Protocols:** MCP over Streamable HTTP at `/mcp` for agents; HTTP + JSON and a WebSocket stream at `/v1/...` for
  other clients; `/health` for whoever connects. The API can serve several versions, and a caller picks one. Version
  differences live in the API layer, never in stored data.
- **Storage:** an append-only SQLite event log, and a content-addressed blob store for large files (STEP, G-code,
  meshes). The database only references blobs, and the store sits behind an interface so a NAS or object store is a
  swap, not a rewrite. Events are additive: a breaking change is a new variant, and old rows are read as written.
- **Network:** loopback by default; `tailscale = true` also binds the machine's tailnet address. Never `0.0.0.0`.
  Anything on the loopback or tailnet is trusted; there are no tokens on top.

### Components

Each is a folder in `server/src/`; its header is its contract with the others.

| Folder | Role |
|---|---|
| `base`, `codec`, `net` | Strings, JSON, TOML and XML; compression, archives and PNG; HTTP, WebSocket and MQTT |
| `types` | The contract: ids, events, permissions, print-request state machine, API bodies |
| `store` | SQLite event log, content-addressed blob store |
| `device`, `cc2` | The device standard, registry and plugin driver; the Elegoo CC2 driver |
| `gcode` | G-code analysis and the safety checks |
| `printing` | Print requests, queue, filament, one job per printer |
| `workers` | OrcaSlicer wrapper, vendored presets |
| `sims` | Simulation engines: the catalog, the store, the installers (conda-forge, PyPI, source), runs |
| `simres` | Reads solver output (VTK, CalculiX, the JSON result format, CSV) into the card's result |
| `tools` | The agent tools, the per-call permission check, the `/mcp` endpoint |
| `api`, `server` | HTTP and WebSocket API; the binary, config, health, and how each system runs and installs it |
| `cad` | `physical-cad`: the library parts are written with, measuring and drawing |

## Devices

Printers implement one standard. Some drivers are compiled in (the Elegoo Centauri Carbon 2 is the first); others are
**plugins**, executables the server runs and talks to over stdin/stdout, so a rare printer can be supported without
forking. See [the plugin protocol](../server/docs/device-plugin-protocol.md). Other appliances can follow the same
standard later.

The CC2 driver talks LAN-only MQTT for control and its camera's MJPEG stream for snapshots. Slicing always runs
OrcaSlicer with the printer's stock presets (50 common printers vendored in `server/presets/`, packed into the binary at
build time), so the checks and the slicer agree about the machine.

## Print requests

The state machine of a print request: `drafted → queued → armed → running → done`, ending in `failed` or `cancelled`.

There is one queue and one decision. `file_print_request` puts a print at the end of the queue by itself, and it stays
there until a person starts it or it is taken out. Only `start_print`, which needs the gated capability, goes further: it
starts exactly that request, now or at `not_before`, and a person approves the call in their harness; see
[safety.md](safety.md). The server refuses to start a request whose G-code changed since it was filed.

Once confirmed, a start runs to its end in the server, also when the card or client that asked for it goes away. Sending
the file may take 3 minutes. If the file cannot be sent, or the printer turns the job down, nothing was started: the
request goes back to the front of the queue with the reason, and needs a new "the bed is clear". If the printer does not
answer the start command, the job may be running, so the request ends `failed` and is not offered again.

Until 2026-12-19 a filed request first waited outside the queue for an approval. The event log still has those states:
`awaiting_review` and `approved` are read as `queued`, and old requests may have ended `declined` or `expired`.

The person reorders the queue on the queue card, or asks an agent to (`reorder_queue`). Both can also take a waiting
print out (`remove_from_queue`): it ends `cancelled`. No agent thread is messaged about it, or about anything else.

Nothing in the queue starts on "the printer finished": the bed still holds the part. It starts when a person says the
bed is clear, and the server owns the ways to say it, so none of them needs an agent to be running:

- **A scheduled start** is an event (`print_start_scheduled`), so it survives a restart. It names one request, so
  reordering the queue does not change what starts.
- **A desktop notification** when a print ends and another is queued: `notify-send` on Linux, an alert on macOS, a
  dialog on Windows.
- **The print request's card and the queue card**, the viewer app under `file_print_request` and `show_card`.
- **The printer's screen.** While a printer is free the server uploads its queued files, under the clean
  `file_name` the agent gave (`a8-front.gcode`; `a8-front-2.gcode` when that printer already got an `a8-front`). A
  job whose file name is a queued request's is that request: it goes `armed` (by the person) and `running`.

## Filament

A finished print takes its sliced weight off the spool in its printer. One that ends early takes what its G-code uses up
to the layer it reached, that layer included. If the printer reports only a percentage, it is that share of the sliced
weight, which is rough: slicers count progress by time. If it reported nothing, nothing is deducted and the log says so.

A spool's balance is never stored on its own. The event log holds what it is worked out from, and rows are only added:

| Row | Holds |
|---|---|
| `spool_added`, `spool_loaded`, `spool_removed` | the spool, and which printer it was in |
| `print_progressed` | layer and percentage of a running print, about every 5%, so a restart does not lose them |
| `print_filament_used` | for every print that ran: how far it got, the grams, what they came from, and the spool (or none) |
| `spool_weighed` | a balance set by hand (`set_spool_weight`), the one it replaced, who set it and how it was found |

The print request and its G-code stay too. `spool_history` replays all of it, works the grams of every print out again
and starts from the last weighing. It changes nothing: recording its figure is a `set_spool_weight` like any other.
Prints that ended early before 2026-12-24 have no `print_filament_used` row. The history lists them, and works them out
if the printer's last logged status says how far they got.

## Permissions: capabilities, not roles

An agent's reach is a set of capabilities (`read_workspace`, `write_workspace`, `run_cad`, `slice`, `simulate`,
`read_devices`, `request_print`, `manage_filament`, `feedback`, `memory`, and the gated `start_print` and `camera`), granted by a mode in
`server.toml`:

- `ask`: read only (workspace and devices) plus feedback and the memory of the physical world; the default of the permission type
- `design`: ask plus writing files, CAD, slicing, simulation and filament
- `plan`: design plus filing and managing print requests. This is the config default.

`extra = [...]` adds capabilities on top. **No mode grants `start_print` or `camera`**: full autonomy is meant to be a
later, deliberate change, not a setting someone drifts into. The server enforces this at the tool call.

## Workers

- **CAD:** `cad_build` has `physical-cad` compile the agent's C file and run it in a child process, with a hard 180 s
  limit, and write `.step` and `.stl` next to it, with bounding box, volume, mass (an upper bound, solid PLA), watertightness and warnings. The
  result also lists the holes and cylinders as built and what changed since the last build, because an edit that goes
  wrong usually leaves a valid solid. `cad_inspect` measures a finished STEP file and its fit to others, and `cad_look`
  draws it for the agent, in software. The tools report measurements and leave the verdict to the agent: a tool cannot
  know what the part was meant to be.
  A design of several parts is a group of labelled, placed shapes. The same source says how it moves and goes together,
  in the same named dimensions, so nothing has to be kept in step by hand. `physical-cad` exports each part as it prints, all of them on one plate, and looks for collisions.
- **Slicing:** OrcaSlicer behind one trait so nothing else knows about Orca. It arranges the part on the plate itself
  (a part built at the origin would otherwise hang off the bed's corner).
- **Simulation:** each run is a child process in its own process group, with a time limit, watched by a supervisor
  task. Installs run in-process from lockfiles, without a solver; the server never shells out to `pixi`, `conda` or `pip`. The details are in
  [simulation.md](simulation.md).

## Choices that were considered and dropped

Desktop and mobile clients, a web client served by the server, and generated client types were all part of an earlier
plan to build a separate environment; none is needed while a harness is the front end. Revisit a phone client only if a
harness's own phone access turns out to be insufficient.
