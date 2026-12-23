# How agents use it

The server is attached to every thread of the harness, but a thread should only use it when the person asks for
physical work. This page explains how that is arranged and how a run goes.

## Attached everywhere, used on request

An MCP server's `instructions` land in the system prompt of every session that has it attached, coding sessions
included. A strict briefing there ("your job is physical, do not write software") would turn every coding thread into a
CAD thread. So the always-on text ([server/instructions.md](../server/instructions.md)) is one neutral paragraph: use
this server only when the person asks for a part, a print, the printer or filament, and call `physical_briefing`
before the first such step. The full briefing ([server/briefing.md](../server/briefing.md)) comes from that tool.
Tool descriptions are loaded on demand, so the tools cost an unrelated thread little.

## What the briefing says

It is short on purpose: only what an agent needs.

- **Role.** You are working in a harness at a project's repo and the person asked for physical work. Do not write
  software or open PRs unless asked. Use the server's tools, never shell commands, and never talk to a printer
  directly. Its checks are rules, not obstacles.
- **The project comes first.** Read the project's own docs and follow its layout and naming before making anything,
  stay in scope, and touch nothing unrelated. Only where the project says nothing, use the default layout.
- **Default layout.** `cad/<part>/<part>.py` (build123d source, named dimensions at the top, millimetres, the final
  shape assigned to `result`), the exported `.step` and `.stl`, and a `README.md` that is the part's log. G-code is not
  committed; the log references a print by its request id.
- **Clean names.** A part is named by what it is, in few words (`a8-front`), because the person reads the name on the
  printer's screen. `file_print_request` takes it as `file_name` and refuses a long, vague or untidy one.
- **Leave traces.** The next agent has none of your context, so each part's log records requirements, every
  measurement and where it came from, each decision with its reason, and each print. The traces go next to the part
  and link into the project's normal docs instead of living in a separate system.
- **Measure, don't guess.** Never work out sizes from a picture. If a real-world value is needed, ask in chat once and
  all at once: what to measure, with what, and a photo with a ruler in it. Then wait.
- **Design rules** are generic FDM starting values (walls of at least 1.2 mm, 0.2 to 0.3 mm clearance for sliding fits,
  holes print small, overhangs of 45 degrees or less, pick the print orientation first), not tuned to one printer.
- **Print requests.** What to put in one, and that `start_print` is called only when the person asks,
  with the harness's approval of a start standing for "bed clear, filament loaded".

Anything the tools already enforce (approval, the G-code review, the request state machine) is not repeated in the
prompt beyond "do not route around it".

## A run

1. The person gives requirements for a part.
2. The agent calls `physical_briefing`, checks the project's conventions, and writes the build123d file.
3. `cad_build` builds it. The result reports size, volume, mass, warnings, the holes and cylinders as built, and what
   changed since the last build. `cad_inspect` measures the fit to other parts; `cad_look` draws the part for the agent.
4. `slice_model` slices it with a material and a quality. The agent never touches raw slicer settings unless it passes
   `overrides` deliberately.
5. `file_print_request` puts the print in the queue, also while another one runs. The server runs its G-code review and
   the viewer shows the checks and the layers. The agent tells the person what to look at, and stops.
6. If the person asks for the print, the agent calls `start_print`; the harness prompts the person.
7. When the print ends, the agent is called back. If more is queued, the person starts the next one once the bed is
   clear, without the agent: see [safety.md](safety.md#starting-a-queued-print-without-the-agent).

## Calling the agent back when a print ends

An MCP server cannot push to a client that only POSTs to it (`/mcp` has no event stream, and a T3 Code agent session
has no inbound channel), so the callback goes through the harness's own command line:

1. `file_print_request` and `start_print` take `notify_thread_id`. The agent passes its own thread id (T3 Code sets
   `$T3CODE_THREAD_ID` in the agent's shell, and the briefing tells it to). The tool refuses anything that is not a
   plain id, and refuses to leave a print waiting in the queue (`file_print_request`, or `start_print` with
   `not_before`) without one.
2. The server writes `request id → thread id` to `print-callbacks.json` in its data directory.
3. It listens to its own event feed. When a watched request ends it runs `t3 thread send <thread> <message>` (config
   `[notify] t3_cli`, default `~/.t3/bin/t3`). An idle thread starts a turn with the message; a busy thread gets it as
   its next turn; nothing is interrupted.
4. The message says it is automatic, names the print and its outcome (done: grams deducted; failed: the printer's
   reason; stopped: why), and tells the agent to tell the person and update the part's log.
5. When the queue is reordered (on the queue card, by `reorder_queue` or over HTTP), each thread whose print changed
   place on its printer gets one message with the new place and that printer's queue. The server waits until the order
   has been left alone for 30 s, so a series of moves is one message, and moving a print back sends none. A thread that
   passes `notify_thread_id` to `reorder_queue` is not told about its own change.

Decisions:

- **Through the harness CLI, not an MCP notification.** It is the only way into a running thread today, and it works
  after the agent's turn has ended, which is the normal case: the agent ends its turn after starting the print rather
  than polling.
- **The agent passes its thread id; the server cannot find it.** T3 Code sends no thread header to MCP servers. If the
  agent leaves it out of an immediate start, the thread that filed the print keeps the callback.
- **Retried, not fire-and-forget.** If the harness is closed when the print ends, undelivered messages stay in the file
  and are retried every 30 s for a day. A print that ended while the server was down is found on the next start.
- **A cancel sends one too**, including a `cancel_print` call: the person approved it, and the thread that is waiting
  may not be the one that cancelled. So does a removal from the queue, unless the waiting thread did it itself and
  passed `notify_thread_id` to `remove_from_queue`.

## Simulation runs

Simulation is the same kind of tool use as printing, for solvers instead of printers. The briefing says when to use it:
only when a run can answer a real question about the part, see [simulation.md](simulation.md#when-to-simulate). The flow:

1. `list_simulators` and `simulator_info` show what is installed. `simulator_info` gives one engine's programs, its
   usage notes (input format, how to run it, what it writes) and how its results reach the card.
2. `install_simulator` installs an engine that is missing. Only it installs: a run on a missing engine fails and names
   the install call, so nothing is downloaded by accident.
3. `run_simulation` runs one program in a folder of the project, with its `question`, `decision` and `assumptions`. It
   waits briefly; `simulation_status` follows the run and `cancel_simulation` stops it. The usage notes say what to
   search for in the output, because the exit code is not always enough (the CalculiX notes say to look for `*ERROR`).
4. `show_simulation` draws the result as a card, once per question.

The person can do all of this from the command line, see [simulation.md](simulation.md#from-the-command-line).

## The memory of the physical world

Agents in different threads and projects know nothing of each other, but they share one printer, one shelf of filament
and one room. So the server keeps one memory of the physical world for the whole machine: short observations, one fact
each, such as how a print turned out, which objects exist and where, how the printer or a filament behaves.

- `recall_observations` returns them newest first. With `project` (the project's folder) it returns that project's
  observations and the machine-wide ones; `kind` and `query` narrow it.
- `record_observation` adds one, with a `kind` (`print`, `object`, `printer`, `filament`, `workshop`, `other`) and at
  most 500 characters of text. With `project` it belongs to that project; without, to the whole machine.
- **The server writes what it knows for certain**: every print that finishes, fails or is stopped part-way, with its
  title, printer, weight and time (`by: server`). It cannot see the part, so how it turned out is the agent's line,
  from the person or a photo. A print that ends while the server is down is not recorded.
- **Free to use, like feedback.** Every permission mode grants `memory`; the briefing tells agents to read it before
  designing or printing and to record facts without asking.
- **A plain file**, `observations.jsonl` in the data directory (default `~/.local/share/physical-tools/`), one JSON
  object per line, outside any repository. The person may read or edit it by hand; a line that is not an observation is
  skipped. The part's README stays the detailed log; this is the short, shared one. It is the first step towards
  digital twins (see the [roadmap](roadmap.md)).

```sh
jq -r '[.at, .kind, .project // "machine", .text] | @tsv' ~/.local/share/physical-tools/observations.jsonl
```

## Summaries and measuring (opt-in)

With `[print_log] agent_summary = true` ([print-log.md](print-log.md#summaries-from-gcode-to-the-real-part)) three
things change, and only then:

- `physical_briefing` ends with a section ([briefing-summaries.md](../server/briefing-summaries.md)): after a print ended
  and the person said how it came out, one sub-agent on `summary_model` (default `haiku`) writes the summary and calls
  `record_print_summary`. The print-end message adds one sentence pointing at it, for prints that ran (done or failed).
- `record_print_summary` exists. Its fields are structured on purpose: the person's own words, measurements with their
  designed values (the server works out each difference) and a short factual paragraph. There is no field for advice.
  It refuses a print that is not in the print log, because a summary without the G-code side has no point.
- The briefing lets the agent ask the person to measure the part, but only when the request is about how the real part
  differs from the design, once, after the print, without holding up other work.

Off (the default), none of this is in any agent's context: the briefing is byte for byte `briefing.md`, there is no
extra tool and no extra sentence in messages. The server never calls a model itself, so it cannot spend quota or send
anything anywhere; it only tells the agent which model the person chose.

## Complaints and feature requests

Agents are the main users of these tools, so they can say what is wrong with them: `file_feedback` takes a `kind`
(`complaint` or `feature_request`), a title, details, and optionally the tool and the agent's thread id. It appends
one JSON object per line to `feedback.jsonl` in the server's data directory (default
`~/.local/share/physical-tools/feedback.jsonl`). To read it yourself:

```sh
jq -r '[.kind, .tool // "-", .title] | @tsv' ~/.local/share/physical-tools/feedback.jsonl
```

Decisions:

- **Free to use.** Every permission mode grants it and the install adds no approval hook; the briefing tells agents
  not to ask first.
- **Read before filing.** `list_feedback` returns the 100 newest reports with the start of each one's details, so an
  agent can see that a problem is already known. The server does not try to detect duplicates itself: whether two
  reports mean the same thing is a judgement the agent makes better.
- **In the data directory, not the repository or an issue tracker.** Agents work in the person's other projects, so a
  report may name private things; the file stays on this machine. Agents in other projects can read it through
  `list_feedback`. The data directory also
  survives reinstalling the server.
- **A plain file, not the event log.** Reports are notes for whoever maintains the tools, not printer state. Deleting
  handled lines is fine.

## The viewer

Only three tools draw a card, because a card is added on every call and agents call the others many times while they
work:

- `file_print_request` draws the print's card: 3D layers, numbers and safety checks, with **Print...** and
  **Remove** while it waits in the queue. The card then follows the request (queued, printing, done); a removed one
  shrinks to its title.
- `show_card` draws what the person asked to see: the live `queue`, `printers`, `filament`, a `model` or a
  [`design`](#the-design-card). Printers and filament are snapshots from the tool result; ask for another reading to
  refresh them.
- `show_simulation` draws one simulation result: the field, flow, motion, plot or compare view, with the run's question,
  decision and assumptions and the agent's verdict. See [simulation.md](simulation.md#the-simulation-card).

In the queue, drag a print or use its arrows to change its position. The bin takes it out of the queue, after a second
press; the print's own card has **Remove** for the same. **Print...** opens the timing and confirmation
controls for one job. Choose **Now** or **Later**, check the displayed time, clear the bed and check the filament.
Only the final **Bed clear** button starts or schedules the job.
**Unschedule** keeps the job queued. The cards read the server every 10 s on the server computer; elsewhere their
buttons are off, so tell the agent instead.

All three carry `_meta.ui.resourceUri = ui://physical/viewer`. The harness
renders `server/apps/viewer.html` in a sandboxed frame under the tool call. Drag to orbit, right-drag to pan,
scroll or pinch to zoom, and press `0` to fit the part. For G-code, the slider and arrow keys use one-based
layer numbers. Play the stack, isolate one layer, or toggle paths in the legend. Expand the safety checks for
the measurements behind each result. The viewer loads three.js from a CDN and pages geometry through the
app-only `preview_data` tool, and from `GET /viewer/data` on this server when the thread that made the view has stopped
(T3 Code then refuses tool calls; this fallback needs a browser on the same machine); tool results are compact (pages of about 175 KB, not the whole file).

**Cards follow the theme.** Every colour in `viewer.html` comes from the style variables the host sends, also in the 3D
view, and a theme change recolours open cards. Nothing names a theme. T3 Code sends an app only part of a theme, so:

- The accent is the focus ring's colour (`--color-ring-primary`), which T3 Code's themes keep equal to their accent.
  `--color-background-info` is the same blue in every theme; do not use it as the accent.
- Corners and fonts are the ones T3 Code sends. A theme's own CSS (square corners, gradients) does not reach an app.
- The page has no background, so the thread shows through, including a theme's background picture.

The one exception is the colour scale of simulation results. It is fixed, so a stress plot means the same in a light and
a dark theme; the frame and text of that card still follow the theme ([simulation.md](simulation.md#colours)).

**Cards update themselves.** T3 Code saves a card's HTML with the message, so without help a card would stay as it was
on the day it was made. What it saves is therefore a small shell (`server/apps/card.html`) with the workbench
(`viewer.html`) inside. The shell asks this server for the current workbench (`GET /viewer/app`) when the card opens
and every 30 s while it is visible, and swaps it in. A card you are using (it has the keyboard focus) waits until you
click elsewhere. If the server is out of reach, the saved copy shows. This has three consequences for whoever changes
the workbench:

- It gets tool results that older servers made, so keep reading their fields.
- The shell itself and a card's CSP can never be changed in saved cards. Keep `/viewer/app` and the token placeholder
  working, and expect a newly needed host to be blocked in old cards.
- The shell swaps an inner frame instead of reloading, because T3 Code closes a card whose document loads twice.

Cards from before the shell existed (up to 2026-12-13) do not update; ask to see the queue again to get a new one.

Where the host does not support MCP Apps the tools still return everything as text and structured content.

### The design card

The person asks for it, and an agent also shows it once when a design of several parts is ready to judge.

| Tab or tool | What it does |
| --- | --- |
| **Parts** | every part with its size and count; hide one to look behind it |
| **How it works** | plays the design's `moves`, or drag the slider |
| **Put together** | plays the `steps` one by one, with what to print, what to buy and the tools |
| **Take apart** | pulls the parts away from each other, along the way they go in |
| **Cut open** | cuts across X, Y or Z at any place; the cut material is striped |
| **Measure** | two clicks give the distance; corners and edges snap |

**Asking for a change.** Click a spot, say what should change and press **Send**. Or type new values under *Sizes you can
change*, which lists the named dimensions at the top of the source. The card changes nothing itself: it sends one
message to the chat (`ui/message`), with the part, the CAD face and the coordinates in it, and T3 Code asks before it is
sent. When the host refuses, the card shows the text to copy.

**What it shows is computed by `cad_build`,** in one JSON document per build (`design_sha256`): meshes, places, moves and
steps. The card has no physics. `cad_build` looks for overlapping parts at rest and at eight places of each move, so a
very short collision can be missed, and a move only shows what the agent wrote down. Whether a thing holds, or runs by
itself, is a question for a [simulation](simulation.md) or a test print.
