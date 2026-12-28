# Goldens: `physical-store`

Regenerate: `cd server && cargo run --release -p physical-store --example golden`. Deterministic, `.sqlite` files
included. The store stamps rows with the current time, so rows written by `append` are copied into a second database
made by the store, with only `ts` replaced (`1790000000000 + 1000 * batch`). Directory modes in `blobs.json` depend on
the umask (022 here). SQLite 3.50.2 (bundled).

**Copy a `.sqlite` file to a temporary directory before opening it**: opening creates `-wal` and `-shm` files and
appending changes it.

| File | Holds | C test |
|---|---|---|
| `events.sqlite` | 420 rows, every event type, unknown types, NaN rows, unicode | open a copy and read |
| `events_raw.jsonl` | the columns of every row: exactly what Rust writes | append the same events to an empty log; `type`, `v`, `data`, `stream` must match |
| `events_read.jsonl` | every row as read: `seq`, `ts`, `stream`, `type_name`, `unknown_v`, `body` (the event as JSON), `json` (the `StoredEvent` sent to clients; absent for unknown rows) | compare after `read_all` |
| `queries.jsonl` | `read_all(after, limit)` as `count`/`first`/`last` (a consecutive run; `limit` is a string, up to u64 max), `read_stream(stream, after)` as `seqs`, `head_seq` | run each on a copy of `events.sqlite` |
| `odd.sqlite`, `odd_read.jsonl` | unknown stream keys (skipped, and `limit` still fills), unknown types, known type with a bad body, large `v`, odd JSON text (re-written compactly), re-appending unknown events, empty type name | |
| `bad-json`, `empty-body`, `negative-v`, `huge-v`, `text-ts`, `blob-data` `.sqlite`, `newer.sqlite` + `open_and_read_errors.jsonl` | rows or versions that fail, with the message. A bad row fails the whole read that reaches it; `head_seq` still works | |
| `schema.json` | `sqlite_master`, pragmas, and the append-only trigger error for UPDATE and DELETE | compare a new database's objects |
| `blobs.json` | layout, modes, `BlobRef` JSON of several puts, `get`/`local_path`/`exists` for bad, missing, damaged and obstructed hashes | do the same in a temp dir; `<DATA>` stands for it |

## Things to know

- Layout: `<data>/blobs/<2 hex>/<62 hex>`, files mode 0600, temp files in `blobs/.tmp/`. There are **no metadata
  files**: name and media type are only in the returned `BlobRef` (and so in the events that mention it).
- `exists` is `false`, not an error, for a malformed hash. `get` verifies the content, `local_path` does not.
- All rows of one `append` share one `ts` and are one transaction.
- Messages containing `sqlite:` or `(os error N)` come from rusqlite and Rust's std; C has to build them itself.
- Not recorded: WAL mode failing to turn on, the 5 s busy timeout, broadcast lag (capacity 1024).
