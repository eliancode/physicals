# Roadmap

Direction, not commitment. This is what is missing and what is undecided; priorities can change, and anything here
can be dropped. If you want to work on something listed, open an issue first so the design can be agreed.

## Not built yet

- **macOS and Windows. Top priority.** physicals only runs on Linux with systemd today, and simulation only on
  x86-64 Linux. The parts that are Linux-only:
  - the installer and updater: systemd user units, `flock`, GNU `stat`, cgroup v2
  - finding OrcaSlicer: by default it looks for an AppImage in `~/Applications`
  - desktop notifications: `notify-send`
  - the simulation store: `host_platform` and the catalog only know `linux-64`, and the PyPI resolver assumes Linux
  - run tracking: it reads `/proc`
  - the worker processes: they are stopped through Unix process groups, which Windows does not have
- **Digital twins.** The next big direction: a model of the person's physical world (the printers, the parts that
  exist, the room) that agents can reason and simulate against. It starts small, with the shared
  [memory of the physical world](agents.md#the-memory-of-the-physical-world): a plain list of observations every
  thread on the machine reads and adds to. How that grows into a structured twin (objects with geometry, where they
  are, links to their CAD and prints) is open. The context models agents make for fits (the phone a case goes around,
  see [simulation.md](simulation.md#context-modeling-and-fit-tests)) are a natural source of such objects.

- **Simulation follow-ups.** The runner and the card are built ([simulation.md](simulation.md)). Open: coupling
  between engines (fluid and structure through preCICE), GPU checks beyond the `gpu` field in the catalog, a binary
  backend for engines on neither conda-forge nor PyPI, source distributions on PyPI, and a backtracking PyPI resolver.
- **More for the design card.** Left out on purpose when it was built (December 2026), after looking at what chat-based
  3D design products offer. Each can still come if it turns out to be missed:
  - *Physics in the card* (push it, drop it). Cards may not run WebAssembly, and physicals already has real engines in
    `run_simulation`. `moves` cover "does it open, and does anything collide".
  - *Editing the shape by hand.* The source is the truth, so changes go through the agent.
  - *A version history.* The project's git has it, and `cad_build` reports what each build changed.
  - *Paper and laser-cut templates,* *importing STL, 3MF or OBJ to edit,* and *a parts shop search.*
- **Print log fields.** The actual print time and the slicer preset names are `null` in the
  [print log](print-log.md) until the server can know them.
- **A project system.** v1 only has the default layout in the briefing. Open question: should a project-init tool
  write the project's chosen layout into its docs once, so later agents read it instead of guessing?
- **More printers.** The Elegoo Centauri Carbon 2 is the only built-in driver. Support is meant to grow gradually,
  mostly through the [plugin protocol](../server/docs/device-plugin-protocol.md).
- **Other harnesses.** Approval-on-every-call is verified for Claude Code (including via T3 Code). Codex, Cursor and
  others enforce permissions differently and need checking. The briefing's delivery to non-Claude providers is also open.
- **Network access.** Binding to a tailnet address exists in the config but has not been exercised end to end.
- **A NAS or object store** behind the blob-store interface.
- **Printer camera as a person-armed "watch the first layer" mode.** It would need a repeated, still
  person-approved, camera call. Undecided.

## Needs verification on hardware

- Everything on a real Centauri Carbon 2 with the server in C: connecting, status, upload, start, camera, time-lapse. It
  sends the same messages as the Rust server, but only a simulated printer has answered it so far.
- Pause, resume and stop on a real Centauri Carbon 2 (with the Rust server, upload, start and a complete print worked).
- Starting a queued file on the CC2's own screen: that the screen lists uploaded files by name, and that the printer
  then reports that name, which is how the server recognizes the print.
- Whether the CC2 takes an upload while it still shows the previous print as finished.
- Whether the CC2 driver's wire format for resume (method 1023) is right; it comes from protocol notes only.
- Whether method 1042 turns the CC2's camera stream on; it comes from protocol notes only. Until then, print log photos are
  unproven on the real printer.

## Open design questions

- **Is the event log still the right shape?** It was designed to replay agent runs, which a harness now owns. It may
  still make sense for print and device state. If kept, events stay append-only and additive.
- **Exact auto-permission levels.** Starting a print is gated by the harness's ask-every-time with the server's
  capabilities as a second layer. Whether any future mode should grant more, and under what proof, is open. Full
  autonomy is meant to be a later, deliberate change.
- **Stronger separation between agent and guardrails**, such as shipping managed-settings instructions or running the
  server as a separate OS user. See [safety.md](safety.md).
- **Where the viewer's data limits sit** (decimated layers, page size) as parts get larger.
