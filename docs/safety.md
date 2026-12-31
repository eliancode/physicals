# Safety model

A printer heats metal to 250 °C and runs unattended. This server is built so that an agent can do all the *planning* on
its own and cannot do the one irreversible thing, starting a print, without a person.

## The layers

1. **Capabilities at the tool call.** `start_print` (which also covers `cancel_print`) and `camera`
   are not part of any permission mode; only `extra = ["start_print", "camera"]` in `server.toml` grants them. Without that line the server
   refuses the call itself.
2. **The harness asks the person, every call.** The installer sets a Claude Code `PreToolUse` hook
   (`~/.claude/hooks/physical-ask-print.sh`; on macOS and Windows `physical-server ask-hook`) on `mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse)` that
   answers "ask". The harness then shows its own approval prompt in the thread. This holds in "full access" modes too:
   a hook's decision is enforced even when ordinary permission prompts are skipped.
3. **The server's own G-code review.** `file_print_request` parses the G-code itself and refuses to file a request that
   fails any of 13 checks, among them: it extrudes something, fits the bed and the printer's height, homes before the
   first extrusion, uses a sane first layer, has nozzle and bed temperatures that fit the material, waits for heat,
   runs the part fan, has no skipped layers, has plausible extrusion, and switches the heaters off at the end. A line
   it cannot read for certain fails the file too (`every_line_read`); firmware spellings such as `G01`, `g1x10`, line
   numbers, checksums and comments are read like the usual form. The viewer shows failures in full and passes as one
   line.
4. **Approval stands for a physical statement.** By approving `start_print`, the person confirms the bed is clear and
   the filament is loaded. The agent cannot make that statement; it is the whole point of the prompt.
5. **File access is fenced.** Tools take absolute paths and refuse anything outside the configured `roots` after
   resolving `..` and symlinks. On Windows, a path on another computer (`\\server\share`) is refused without asking that
   computer, unless a root is on it: asking would already send it your login.
6. **Network exposure is small.** Loopback by default, optionally the Tailscale address, never `0.0.0.0`. The printer's
   access code is in its own mode-600 file, never in `server.toml` or the repository.

**Editing the queue is free.** Agents add prints to it (`file_print_request`), reorder it, call off a scheduled start and remove waiting prints
(`remove_from_queue`) without a prompt, because none of that can start a print. Removing is refused once a print has
started, so stopping one still takes an approved `cancel_print`.

Why layers 1 and 2 are separate: a mistake in one is caught by the other.

## Starting a queued print without the agent

Being in the queue permits nothing: agents put prints there by themselves, and you may not have looked at one yet. A
print starts when the person says "the bed is clear", which is also their yes to that print. They can say it in four places:

| Where | What stands for "bed clear, filament loaded" |
|---|---|
| To the agent | approving `start_print` |
| The print card or queue card in the chat | pressing its **Bed clear** button |
| The desktop notification after a print | pressing its button |
| The printer's screen | starting the queued file there |

The same cards can reorder the queue or take a print out, which starts nothing. The middle two start a print **without a harness prompt**, because the click is itself the person's statement. What
keeps them from being a way around the prompt:

- The card's routes (`/viewer/queue/...`) need a token that the server writes into the viewer app's HTML. It is never
  in a tool result, so the model does not see it, and a web page cannot read it. A program on your machine that goes
  looking can find it, which is the same limit as the unauthenticated HTTP API (below).
- Cards load their current page from `GET /viewer/app`, which any web page may read, so the token is not in that
  answer: the saved card fills in its own. A card runs what that address returns inside the chat's sandbox, so it
  trusts whatever program listens there, as it already does when it sends the token.
- The notification stays until it is answered on macOS and Windows. Return and Escape mean "Not now" there, so a key
  meant for another window starts nothing.
- The notification names one print and is void if the printer has been used since it was shown. Only the button
  counts, not a click on the notification.
- A later start ("not before 7:00") is for one request and one clear bed: it is dropped if the printer starts anything
  else first, or if it cannot start within 15 minutes of its time. A server that was off past that does not start it.
- All of this exists only when `start_print` is granted in `server.toml`. `[notify] desktop = false` switches the
  notification off.

The server cannot see the bed. A scheduled start trusts that nobody put something on it in the meantime without
printing.

So that a queued print can be started on the printer, the server **uploads queued files to the printer while it is
free**. Uploading moves nothing. A file stays on the printer after its request is cancelled; starting it there then is
an ordinary manual print the server ignores.

## Why the approval is a harness hook and not a button on the printer

"The person presses start on the printer" sounds safer but enforces nothing here: the printer takes commands over the
LAN, and an agent that can run shell commands could send a start itself. So the real gate is the harness's permission
on the print tool (and on shell access). The server's checks are a second layer, not the first.

## Why a hook and not a `permissions.ask` rule

With any `ask` rule for an `mcp__` tool present, T3 Code stops treating the viewer's read-only `preview_data` as
read-only and prompts for every layer page. A hook's "ask" is enforced the same way, also in bypass mode, but is not in
the rule list T3 Code reads.

## The camera

`printer_snapshot` returns one JPEG from the printer's built-in camera as an image block; the server stores nothing. It is a
permission-needed capability, not a free read, because a camera sees the room and an agent that can look will look
unasked. It has the same two layers as `start_print`.

**Time-lapses** are recorded only when the person asks for one: the agent files the print with `time_lapse: true`, which
needs `camera` too. The choice belongs to that request, the confirmation on its card says that the camera records, and
every other start tells the printer not to record. (A start on the printer's own screen uses the setting there.)
`export_time_lapse` saves the video of one such print, after it ended, into a project folder, and asks first. An
installation from before this tool gets that prompt after `deploy/install.sh` runs again; `physical-update` does not change
hooks.

**Print log photos** are the one case where the camera runs without a prompt: the person switches them on for every print with
`photos = true` under `[print_log]`. The server takes them, only while a print it started runs and once after it, and
writes them to the person's disk. It needs no `camera` capability, because no agent takes part: an agent is told where
the photos are only with the separate `show_photos_to_agent = true`. No code sends them anywhere. Changes must keep that
true; [print-log.md](print-log.md) promises it. `agent_summary` is the same kind of separate choice: the server never calls
a model, it only tells the agent which one to use, and the summary tool is not registered while it is off.

The time-lapse commands come from Elegoo's own client and community tools. They have been tested against a fake printer, not yet on
a real one. The printer gives no live "recording" status: whether it recorded shows only in its history afterwards.

## What this does not protect against

- **An agent that edits its own guardrails.** The agent runs as your OS user, which also owns `~/.claude/settings.json`,
  `server.toml` and the access code. These rules guard against mistakes, not against an agent set on getting round
  them.
  - The stronger place for the ask rule is Claude Code's *managed settings* (on Linux `/etc/claude-code/managed-settings.json`),
    which is root-owned, so the agent cannot change it. The installer does not do this because it needs `sudo`.
  - The server's config should likewise not be writable by the agent's user if you rely on the capability layer.
- **The HTTP API.** `/v1/...` on the listen address has no authentication, including the route that starts the next
  queued print. An agent with shell access could call it.
- **Other harnesses.** The ask-every-time guarantee is verified for Claude Code (including through T3 Code). Other
  providers enforce permissions differently; check each before trusting it.
- **macOS and Windows have no second fence around the server's files.** On Linux, systemd lets the service write only in
  the folders the unit names. Elsewhere only the server's own check of `roots` stands between a tool and the rest of your
  files.
- **"Done" does not mean "good".** The server knows the printer finished the job. Whether the part is any good is the
  person's call, and the agent's instructions say so.
- **Pause, resume and stop** have not been verified against real hardware (see [roadmap.md](roadmap.md)).

## The simulation runner

The server installs and runs simulation engines (see [simulation.md](simulation.md#the-runner)). The runner is built to
prevent mistakes. It is not a sandbox, and no simulation tool touches the printer, so the approval hook does not cover
them.

- **Not a sandbox.** A run executes a program as your OS user, with the same access to files as you. The fences below
  do not contain a determined agent or a buggy solver.
- **A clean environment.** A run and its smoke check start from a fixed `PATH` and shell, with only `HOME`, `USER`,
  `LOGNAME`, `LANG`, `LC_ALL`, `TERM` and `TMPDIR` copied from the server, plus what the engine's own environment adds.
  Tokens and other secrets in the server's environment do not reach a simulator.
- **Programs by name.** A run starts a program by its bare name, from the simulator's own environment and only if the
  catalog lists it (for OpenFOAM, any program in that environment's `bin/`). A path is refused.
- **The folder is fenced.** For agents, the working folder must be an existing folder inside the configured `roots`,
  after `..` and symlinks are resolved. The `physical-server sim` command has no such fence: the person picks the folder.
- **Limits, enforced at the call:**
  - a run's time limit: 600 s by default, 24 h at most, then it is stopped;
  - at most `max_parallel_runs` runs at once (`[sims]`, 2 by default), counted across the server and the CLI;
  - an install needs twice the engine's approximate size free on disk;
  - an engine cannot be uninstalled while a run uses it, and the package cache cannot be emptied during an install.
- **Nothing implicit.** A run never downloads or installs. Only `install_simulator` and `sim install` download, and only
  for the engine they name.
- **Downloads are checked.** Conda-forge packages against the SHA-256 in their repository record; PyPI wheels against
  PyPI's SHA-256; a source archive against the SHA-256 pinned in its catalog entry. A file with another hash is refused
  and nothing from it is installed. Source archives cannot unpack outside their build folder.

## Turning things off

Remove `start_print` or `camera` from `extra` in `server.toml` and restart the server (`systemctl --user restart
physical-server`, or `physical-server restart` on macOS and Windows);
`physical-server doctor` reports the effective permissions. Restarting without `start_print` also stops background
uploads and calls off scheduled starts. The requests stay queued; restoring the permission does not reschedule them.
`[print_log] enabled = false` stops the [print log](print-log.md) and its photos.
`deploy/uninstall.sh`, or `physical-server uninstall` on macOS and Windows, removes the service and keeps your config and
data.
