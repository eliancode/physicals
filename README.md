<h1 align="center">physicals</h1>

<p align="center">
  <strong>3D printing for coding agents.</strong><br>
  Design, slice and print parts from a chat. You approve every print.
</p>

<p align="center">
  <a href="#install"><strong>Install</strong></a> ·
  <a href="#how-it-works">How it works</a> ·
  <a href="docs/safety.md">Safety</a> ·
  <a href="#documentation">Docs</a> ·
  <a href="docs/roadmap.md">Roadmap</a>
</p>

<p align="center">
  <a href="https://github.com/eliancode/physicals/releases"><img alt="Latest release" src="https://img.shields.io/github/v/release/eliancode/physicals?color=ee4800"></a>
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-blue"></a>
  <img alt="Runs on Linux, macOS and Windows" src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS%20%7C%20Windows-lightgrey">
  <a href="https://modelcontextprotocol.io"><img alt="An MCP server" src="https://img.shields.io/badge/MCP-server-1f2328"></a>
</p>

physicals is a local [MCP](https://modelcontextprotocol.io) server that connects your coding agent to a CAD kernel, a
slicer and your 3D printer. Ask for a part in a [T3 Code](https://github.com/pingdotgg/t3code) thread. You can rotate
the model and scrub through its layers in the chat, and nothing prints until you press **Print**.

## What you get

- **CAD the agent can check.** The agent writes a part in C, with a small CAD library on
  [OpenCASCADE](https://dev.opencascade.org), and gets back what it built: every hole, what changed since the last build,
  walls too thin to print. It can measure the gap to the thing the part has to fit, and look at the part or a cut through
  it. *CAD is in active development.*
- **Real slicing.** [OrcaSlicer](https://github.com/SoftFever/OrcaSlicer) slices with 50 bundled printer presets, and
  every layer is on the print card.
- **Nothing prints without you.** The server reads the G-code itself and runs
  [13 safety checks](docs/safety.md#the-layers). Every start, cancel and camera call asks you first.
- **A queue that waits for a clear bed.** Line prints up, reorder them or give one a start time. Finishing one print
  never starts the next.
- **Filament tracking.** Spool balances update when each job ends, also when it is stopped part-way. Everything behind a
  balance is logged, so it can be worked out again.
- **An optional print log.** Keep a [record of each print, with photos](docs/print-log.md), in a folder on your own
  computer. It's off by default, and nobody else gets it.
- **Simulation.** When a question needs it, the agent can install one of
  [17 engines](docs/simulation.md), such as CalculiX, OpenFOAM or MuJoCo (13 on macOS, 11 on Windows).
- **Memory.** Measurements, decisions and test fits are saved next to each part. Observations are shared between
  threads, so the next session can continue where the last one stopped.

## Install

### Let your agent do it

Paste this into a T3 Code thread on the machine that will run the printer:

```text
Install physicals by following
https://raw.githubusercontent.com/eliancode/physicals/main/llms-install.md
```

[llms-install.md](llms-install.md) takes the agent through the prerequisites, your printer's details, the build,
connecting T3 Code and a final check. It asks before installing system packages. If you have several T3 Code machines,
it asks which ones to install on. It asks for the printer's access code through a secret prompt, never in the chat.

### Or by hand

You build it from source, on the computer that will run it. The compiler is also needed later: parts are compiled when
they are built.

| | You'll need |
| --- | --- |
| **Linux** | systemd, `make`, Clang 19+ or GCC 15+, the development files of OpenSSL and OpenCASCADE 7.9 or 8.0, `jq`, Python 3.11+ (for updates) and an [OrcaSlicer](https://github.com/SoftFever/OrcaSlicer/releases) AppImage in `~/Applications` |
| **macOS** 26, Apple silicon | [Homebrew](https://brew.sh), then `brew install make llvm openssl@3 opencascade` and `brew install --cask orcaslicer` |
| **Windows** 10 or 11, x86-64 | [MSYS2](https://www.msys2.org) with [these packages](server/docs/install.md#install-on-windows), and OrcaSlicer's installer |

1. [Describe your printer](server/docs/install.md#describe-your-printer) in `~/.config/physical-tools/printer.env`.
   Keep its access code out of the repo.
2. Build and start the service:

   ```sh
   git clone https://github.com/eliancode/physicals
   cd physicals/server
   deploy/install.sh --dry-run   # shows every step and changes nothing
   deploy/install.sh --enable    # builds, installs and starts the service
   physical-server doctor
   ```

   On [macOS](server/docs/install.md#install-on-macos) and [Windows](server/docs/install.md#install-on-windows), instead
   of the script:

   ```sh
   make -j MODE=release          # gmake on macOS
   build/release/physical-server install --enable
   ```

3. In **T3 Code → Settings → MCP servers**, add `physical` at `http://127.0.0.1:7878/mcp`.
4. Open a new thread and ask: **“What's on the printer, and how much filament is left?”**

**Updates.** On Linux, `physical-update` installs by default the latest numbered release. Since you built `main`, run
`physical-update --track dev` once to stay on `main`. `physical-update --auto on` checks hourly and waits until a
restart is safe. On macOS and Windows you update by hand. See the [install guide](server/docs/install.md#updates).

## How it works

In this example, the volume knob on an amplifier is missing.

> **You** &nbsp; I lost the volume knob on my amp. Make me a ribbed one, 32 mm across.
>
> **Agent** &nbsp; Is the shaft round or flat on one side? Can you measure its diameter, the distance from the flat to
> the opposite edge, and how far it sticks out?
>
> **You** &nbsp; One flat side. 6 mm diameter, 4.5 mm across the flat, 12 mm long.

### 1. The agent designs it

<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/knob-dark.webp">
    <img src="docs/images/knob-light.webp" width="100%" alt="A dimensioned 32 mm knob and its CAD model, viewed from behind. The D-shaped socket engages the flat on the shaft.">
  </picture>
</p>

The agent puts your measurements at the top of [knob.c](docs/knob.c) and leaves a little room for the fit.
`cad_build` runs the model, checks the solid and exports STEP and STL. You can rotate the model in the chat. If the knob
turns out too tight, the next revision is a one-line change:

```diff
- constexpr double CLEARANCE = 0.1;
+ constexpr double CLEARANCE = 0.2;
```

A design can also have several parts, like a [box with a hinged lid](server/examples/hinged_box.c). The
server looks for collisions, also while the parts move. Its card in the chat plays how it works and how to put it
together, cuts it open and measures it. Click a spot to ask for a change there. All printed parts fit on one plate if
the bed is big enough, so that is one print to start.

### 2. You check the layers

<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/layers-dark.webp">
    <img src="docs/images/layers-light.webp" width="100%" alt="Toolpaths at layers 4, 42 and 80: the recessed pointer, sparse infill around the socket, then the closed back with its D-shaped opening.">
  </picture>
</p>

`slice_model` uses your printer's own OrcaSlicer preset, here with PLA, standard quality and no supports. The knob
prints face down, so the socket is open at the top. You can scrub through every layer on the print request card.

**80 layers at 0.20 mm · 14 min 14 s · ~5.8 g PLA**

### 3. You press Print

When the agent calls `file_print_request`, the server runs [13 checks](docs/safety.md#the-layers) on the G-code,
including bed limits, temperatures, extrusion and heater shutdown. It refuses a request that fails any of them. A
request that passes joins the print queue, and waits there until you press **Print** or remove it. A line the server
cannot read for certain fails it too (`every_line_read`); spellings such as `G01`, `g1x10` and line numbers are read.

> **You** &nbsp; Fine, after the cable clips. I'll clear the bed when I get home.

| Printer queue | Part | What happens next |
| :--- | :--- | :--- |
| Printing | Cable clips | 8 minutes left |
| First in line | **Volume knob** | Waits for a clear bed |
| Second in line | Desk feet | Drag to reorder, or remove it |

The knob doesn't start when the clips finish. Clear the bed, check the filament and press start on the print's card,
the queue card or the desktop notification. You can also approve a start in chat, with a start time like *not before
7 pm*. When the job ends, the server updates the spool. It never messages your chat, so nothing wakes a thread or spends
your usage. Come back when you like and ask how it went.

<sub>The chat and the queue are made up. The estimates come from slicing [knob.c](docs/knob.c) for an Elegoo Centauri
Carbon 2. The fit hasn't been tested on hardware.</sub>

## Safety

**An agent can't start a print without you.** A Claude Code hook asks you before every start, cancel or camera
call, and the server refuses G-code that fails its checks. Two limits:

- The hook has been verified with Claude Code, including inside T3 Code. Other agents enforce approvals differently, so
  check yours before you turn on print control.
- The local HTTP API has no authentication. It only listens on `127.0.0.1`.

**Nobody collects your data.** physicals has no telemetry, no analytics and no upload. The optional
[print log](docs/print-log.md) is only written to your own disk.

The [safety model](docs/safety.md) covers the details and
[what it does not protect against](docs/safety.md#what-this-does-not-protect-against).

## Printers

- **Controls:** the Elegoo Centauri Carbon 2 in LAN-only mode. To support another printer, write a
  [device plugin](server/docs/device-plugin-protocol.md).
- **Slices for:** printers with one of the 50 bundled [OrcaSlicer presets](server/presets/).
- **Tested on a real machine:** `cad_build`, `slice_model` with OrcaSlicer, and all 13 G-code checks.
- **Tested on a real CC2, before the server was rewritten in C:** printer status and one complete print through
  `start_print`. The C server has so far only talked to a simulated CC2.
- **macOS and Windows** are new (2026-12-31). [Each change is tested](server/docs/install.md#tested-on-macos-and-windows)
  on both, with the real OrcaSlicer, but no real printer has been driven from either yet.
- **Not tested on hardware yet:** pause, resume and stop. See the [roadmap](docs/roadmap.md#needs-verification-on-hardware).

<details>
<summary><strong>All MCP tools</strong></summary>

| Task | MCP tools |
| --- | --- |
| Get oriented | `physical_briefing`, `list_devices`, `printer_status`, `list_presets` |
| Design and slice | `cad_guide`, `cad_build`, `cad_inspect`, `cad_look`, `slice_model` |
| Manage the queue | `file_print_request`, `queue_status`, `reorder_queue`, `remove_from_queue`, `unschedule_print` |
| Show you something | `show_card` (running print, queue, printers, filament, model or design) |
| Control the printer | `start_print`, `cancel_print`, `printer_snapshot`, `export_time_lapse` |
| Track filament | `list_filament`, `add_spool`, `load_spool`, `set_spool_weight`, `spool_history`, `remove_spool` |
| Simulate | `list_simulators`, `simulator_info`, `install_simulator`, `uninstall_simulator`, `run_simulation`, `simulation_status`, `cancel_simulation`, `clean_simulator_cache` |
| Show a simulation result | `show_simulation` |
| Remember the physical world | `recall_observations`, `record_observation` |
| Summarise a print, G-code to the real part (opt-in) | `record_print_summary` |
| Give feedback | `file_feedback`, `list_feedback` |

MCP clients other than T3 Code can use the tools, but they don't show the embedded viewer.

</details>

## Documentation

| Guide | What it covers |
| --- | --- |
| [Install guide](server/docs/install.md) | Configuration, updates, approvals and the queue |
| [Agent workflow](docs/agents.md) | How agents are briefed and how a run goes |
| [Safety model](docs/safety.md) | The approval path, the G-code checks and what they don't cover |
| [Print log](docs/print-log.md) | The optional local record of your prints, its photos and who can see them |
| [Simulation](docs/simulation.md) | The engines, the runner and the result card |
| [Architecture](docs/architecture.md) | What the server owns and why it's built this way |
| [Written in C](docs/c.md) | Why C, how the code is written, and what changed from the Rust server |
| [Server](server/README.md) and [HTTP API](server/docs/api-v1.md) | Code layout, CLI commands and endpoints |
| [Device plugins](server/docs/device-plugin-protocol.md) | How to add a printer |
| [Roadmap](docs/roadmap.md) | What's missing and what's undecided |

## Contributing

AI-assisted contributions are welcome. Most changes here are made with agents. Every change goes through a pull
request; see [CONTRIBUTING.md](CONTRIBUTING.md) for the workflow and the development setup.

## Acknowledgements

physicals is one server written in C, with SQLite. It uses [OpenCASCADE](https://dev.opencascade.org) for CAD,
[OrcaSlicer](https://github.com/SoftFever/OrcaSlicer) for slicing and [three.js](https://threejs.org) for the in-chat
viewer. Thanks to the elegoo-homeassistant project for its notes on the Centauri Carbon protocol.

## License

[MIT](LICENSE). The [OrcaSlicer presets](server/presets/) keep their AGPL-3.0 license.
