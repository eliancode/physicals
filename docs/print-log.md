# The print log

The print log is an optional record of your prints, with photos if you want them. It is a folder on **your own computer**,
for you.

## Nobody collects this

- **It never leaves your computer through physicals.** There is no telemetry, no analytics, no account and no upload.
  The developers get nothing, not even a count. There is no server that could receive it.
- **Everything is off until you turn it on.** Three separate settings, and none of them turns on another.
- **It is plain files.** Read them, edit them, copy them or delete them whenever you like.

There is one way photos can leave your computer, and it has its own setting:
[letting your AI agent see them](#let-your-agent-see-the-photos). It is off unless you set it.

## The settings

In `~/.config/physical-tools/server.toml`. This example turns on the record and the photos; by default all three
switches are `false`:

```toml
[print_log]
enabled = true                 # 1. keep a record of each print
photos = true                  # 2. photograph each print with the printer's camera
show_photos_to_agent = false   # 3. let your AI agent see those photos

folder = "~/Documents/prints"  # where it all goes
photo_every_s = 10             # seconds between photos
```

| Setting | Default | What it does |
| --- | --- | --- |
| `enabled` | `false` | Keeps a record of each print. While it is `false`, the settings below do nothing |
| `folder` | `~/.local/share/physical-tools/print-log` | Where the records go |
| `photos` | `false` | Photographs each print into that folder |
| `photo_every_s` | `10` | Seconds between photos. `0` takes only the one after the print |
| `show_photos_to_agent` | `false` | Tells the agent where a print's photos are. What it opens goes to its AI provider |

Then apply it and check what is on:

```sh
physical-server allow-roots                  # lets the service write in a folder you chose
systemctl --user restart physical-server
physical-server doctor                       # the "print log" line says what is kept, where, and who sees it
```

## What you get

Each print gets its own folder:

```
prints/
  2026-12-20_volume-knob_preq_0197.../
    print.md                     the record
    photos/
      2026-12-20T14-30-05.jpg    while it printed
      after-print.jpg            once it was over
```

`print.md` has the result, printer, filament, weight, estimated time, size and settings. When you tell an agent how the
part came out, it adds that too (`record_observation` with the print's id). The server only ever adds to the end of the
file, so your own notes stay.

`physical-server print-log` lists all prints in the terminal, and `--json` gives them to a script. It reads
`print-log.jsonl` in the data directory, which holds the same facts, one JSON object per line. A fact the server does
not know is `null`, not a guess: today that is the actual print time and the names of the slicer presets.

## Photos

The server takes the photos itself, so they don't depend on an agent remembering to, and cost no tokens.

- **When.** Every `photo_every_s` seconds while a print runs, heating and pauses included, and once when it finishes,
  fails or is stopped. Only for prints from the physicals queue, never in between.
- **No prompt for each photo.** Turning on `photos` is your yes to all of them. Agents still have to ask for each
  `printer_snapshot`.
- **What is in them.** Whatever the camera sees, which can include your room.
- **Space.** A photo from the Centauri Carbon 2 is about 35 KB, so the default is roughly 13 MB for each hour of
  printing. Nothing is deleted for you.
- A print that ends while the server is off gets no record and no photo after it. If the server restarts during a print,
  the photos go on.

Taking photos during a print has been tested against a fake camera, not yet through a whole print on a real printer.

## Let your agent see the photos

With `show_photos_to_agent = true`, the message an agent gets when its print ends also says where that print's photos
are. It can open the ones it needs, for example to see why a print failed.

**An agent that opens a photo sends it to the company that runs its model**, such as Anthropic for Claude. That is how
the agent sees anything. Their terms apply to it, not ours. Leave this off if you don't want that.

While it is off, physicals never mentions the photos to an agent. That is not a lock: an agent runs as your user and can
read your files, as it can any other file of yours.

## Keeping it private

- Each print's folder can only be opened by your user on this computer.
- Each print's folder has a `.gitignore` that ignores everything in it, so it isn't committed by accident if you put
  the log inside a repository.
- If you put the log in a folder that Dropbox, Nextcloud or a backup copies, that service copies the log too.

To stop, set `enabled = false` and restart. To erase it, delete the folder and `print-log.jsonl`.

The [memory of the physical world](agents.md#the-memory-of-the-physical-world) is separate: short notes that agents on
this computer share. It is also a local file, holds no photos, and is always on.
