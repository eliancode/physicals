# CC2 goldens and protocol spec

Recorded from the Rust crate `physical-device-cc2` against its fake printer (`src/testkit.rs`). Nothing here touched a
real printer: these say what the **Rust driver does**, not what the firmware does. Checked against a real CC2 earlier
(per the crate's notes): discovery, login, registration, status, one full print. **Not** checked on hardware: pause,
resume, stop, time-lapse, turning the camera on.

## Files

| File | Holds |
|---|---|
| `tables/status.json` | `{case, input, output}`: a `1002` result and the device status made from it (no `ts`; device id `dev_cc2`) |
| `tables/codes.json` | method ids, machine statuses, **every** print sub-status and error code the Rust code knows, `classify` |
| `tables/config.json` | config JSON to parsed config or error; access-code sources (`{DIR}` is a temp directory) |
| `tables/helpers.json` | file-name check, 1 MB chunk ranges, MD5s, `1020` params, printer profile, device info |
| `tables/http_reply.json` | how the uploader reads each kind of HTTP reply |
| `tables/mjpeg.json` | camera stream bytes (as the segments sent) to the frame or the error |
| `tables/discovery.json` | UDP request bytes, reply parsing, serial probe results |
| `tables/connect_errors.json` | each CONNACK code and other failed MQTT connects |
| `tables/backoff.json` | reconnect attempt times with production timings |
| `transcripts/<scenario>.json` | one scenario: config, steps with results, statuses given to subscribers, every frame on the wire |
| `fake_printer.py` | the fake printer for C tests (MQTT, HTTP, camera, UDP discovery) |

Regenerate (from `server/`, about 4 minutes):

```text
cargo run --release -p physical-device-cc2 --example golden_cc2            # everything
cargo run --release -p physical-device-cc2 --example golden_cc2 -- tables  # tables except backoff.json
cargo run --release -p physical-device-cc2 --example golden_cc2 -- verify  # Rust driver against fake_printer.py
```

The recorder is `crates/physical-device-cc2/examples/golden_cc2.rs`; it compiles the crate's modules in by path. It
needs serde_json's `preserve_order` (a dev-dependency), because the server build has it on (through `rattler_shell`)
and it decides the key order on the wire. The crate built alone sorts keys; the installed server does not.

## Using them from C

**Tables**: feed `input` to the C function, compare with `output` / `ok` / `error`. An error is
`{kind, text}`: `text` is `"<prefix>: <message>"` with the prefixes `device unreachable`, `device refused`,
`not supported`, `device error`.

**Transcripts**: start `python3 -I fake_printer.py`, run the C driver through the `steps` (`fake_set` is a `set`
command for the fake, the rest are driver calls), and compare results, then what the fake received (`requests`,
`http_log`). To compare bytes, put your own recording proxy in front of the fake.

A frame is `{t_ms, channel: mqtt|http|camera, conn, dir: c2s|s2c, hex, decoded, varies}` or `{..., "closed": true}`.
`"truncated": true` marks an HTTP body cut off by a hang-up: its length differs between runs. A `DISCONNECT` frame at
the end of a connection is optional.

- `hex` is exactly what crossed the wire in that run. For HTTP bodies over 2048 bytes it is the head only
  (`hex_is`); `body_len` and `body_md5` describe the body, which is the matching slice of the file whose byte `i` is
  `i % 251`.
- `varies` lists `{offset, len, what}` ranges of `hex` that differ from run to run: `client_id`, `request_id`,
  `request number`, ports. A different request number can change the MQTT remaining-length byte.
- `decoded` has those values as `{CLIENT_ID_n}`, `{REQUEST_ID_n}` (n: per connection attempt), `{ID_k}` (the k-th
  request number on that MQTT connection), `{HTTP_PORT}`, `{CAMERA_PORT}`, `{MQTT_PORT}`. Compare `decoded`.
- `t_ms`, `Date`-like timing, which side closes first, and the interleaving of *different* channels/directions are not
  contract. Order within one `(channel, conn, dir)` is.
- Tests use `poll_interval_ms` 60000 and `request_timeout_ms` 1000 unless a scenario says otherwise, and wait 300 ms
  after `connect` so the first poll is done.
- Texts after `connection to the printer lost: `, `I/O: `, `upload failed at byte N: ` come from Rust libraries and the
  OS (`Broken pipe` against `unexpected end of file` even varies between runs). Keep the prefix; the tail is free.
  The same holds for serde's wording after `invalid elegoo-cc2 config: ` on type errors (the sentences with
  backticked field names that the crate writes itself are in `config.json` too).

`fake_printer.py` is proven by `verify`: the Rust driver runs every scenario against it and the decoded frames and step
results equal the recorded ones. `status_polling` and `ping_unanswered` depend on timing and are compared by step count
only. Its camera-off mode is a bound, not yet listening, socket.

---

# Protocol and behaviour spec

## 1. Config

JSON object. Unknown keys are refused (so a literal `access_code` cannot be pasted in).

| key | type | default |
|---|---|---|
| `host` | string, required | |
| `serial` | string or null | discovered |
| `access_code_file` / `access_code_env` | path / variable name; **exactly one** | |
| `mqtt_port`, `http_port`, `discovery_port`, `camera_port` | u16 | 1883, 80, 52700, 8080 |
| `poll_interval_ms` | u64, at least 500 | 3000 |
| `request_timeout_ms` | u64, above 0 | 10000 |

Checks after the types, in this order: host non-empty with no surrounding (Unicode) whitespace; no whitespace, control
character, `/`, `\`, `@` in it; serial 1..64 of ASCII letters, digits, `-`, `_`; exactly one code source; poll;
timeout. The code is the file's (or variable's) text with Unicode whitespace trimmed from both ends; empty is an error;
a non-UTF-8 file is an error. The code never appears in a log or an error.

## 2. `connect`

1. Parse config, load the code (errors: kind `other`, before any network).
2. Start the session task (section 4) and the poller (section 6).
3. Wait at most **8 s** for the first session attempt to settle. Up: the device. Still connecting:
   `unreachable` "the printer at HOST did not connect within 8s". Refused login: `refused`. Else `unreachable` with the
   session's reason. On error both tasks are cancelled.

The device: info `{id, kind: "printer", driver: "elegoo-cc2", name, model: "Elegoo Centauri Carbon 2"}`, profile in
`helpers.json` (also the driver's static profile).

## 3. Discovery (only when `serial` is absent)

Resolve HOST (first address), bind an ephemeral UDP socket, enable broadcast, send `{"id":0,"method":7000}` (no
newline) to HOST:`discovery_port`. Wait 2 s. The **first datagram that is JSON with a `result` key** ends the wait,
even if it has no serial. `result.sn` (a string) is the serial; it must pass the serial check. Found once, it is kept
for later sessions. Parsed fields: `discovery.json`.

## 4. Session (one per MQTT connection)

Per attempt: `client_id` = `"0cli"` + 6 lowercase hex, `request_id` = 16 lowercase hex, both random, new each time.

**MQTT 3.1.1** over plain TCP to HOST:`mqtt_port`:

- CONNECT: protocol `MQTT`, level 4, flags `0xC2` (user, password, clean session), keep-alive 30, client id, user
  `elegoo`, password the access code.
- CONNACK within **5 s**. Code 1..5: `refused` "the printer refused the MQTT login (NAME): check the access code"
  with NAME = RefusedProtocolVersion, BadClientId, ServiceUnavailable, BadUserNamePassword, NotAuthorized. Anything
  else (code 6+, closed, silent, connection refused): `unreachable`.
- Packet ids: one counter shared by SUBSCRIBE and PUBLISH, starting at 1, after 100 back to 1.
- Largest packet accepted or sent: 1 MiB (1048576). A larger one ends the session.
- Incoming QoS 1 PUBLISH must be answered with PUBACK.
- PINGREQ every 30 s from the connect on, **whatever other traffic there is**. If the previous PINGREQ has no
  PINGRESP when the next is due, the session ends (so 30 to 60 s after the printer goes mute).
- Dropping a connection just closes the socket. A DISCONNECT packet sometimes goes out first and sometimes not (a race
  in the Rust code); a C driver may do either.

**Registration**, with `base` = `elegoo/<serial>`:

1. SUBSCRIBE `base/<client_id>/api_response` QoS 1.
2. SUBSCRIBE `base/<request_id>/register_response` QoS 1 (a separate packet).
3. After **two SUBACKs**, or **1 s** without them, PUBLISH (QoS 1, not retained) to `base/api_register`:
   `{"client_id":"...","request_id":"..."}`.
4. Wait for a message on the register_response topic, **10 s** from step 1. `"error":"ok"` = registered. Any other
   string: `unreachable` "the printer refused registration: ERROR", plus " (close other apps connected to the printer)"
   if ERROR contains `many`. No string `error` (or not JSON): ERROR is "no error field".

**Requests** (link Up): PUBLISH QoS 1 to `base/<client_id>/api_request`, compact JSON in this key order:
`{"id":N,"method":M,"params":{...}}`. N: at session start take a random number in 0..0xFFFFF plus 1, and add 1 before
each use. A reply is a message on the api_response topic that is JSON with a numeric `id` (a float is rounded) matching
a waiting request and a `result` key. A `result` that is not an object counts as `{"value": result}`. Anything else is
ignored. Messages on other topics are ignored; the driver never subscribes to `api_status`, so **printer pushes are not
used**.

**Calling a method** (all of section 7):

- Link still connecting: `unreachable` "still connecting to the printer". Down: `unreachable` (or `refused` after a
  rejected login) with the reason the session ended. These fail at once, nothing is queued.
- No reply within `request_timeout_ms`: `unreachable` "the printer did not answer method M within 10s" (Rust duration
  format: `1s`, `300ms`, `1.5s`).
- Session ends first: `unreachable` "the connection to the printer was lost before it answered".
- `result.error_code` (number, rounded; else 0) not 0: `refused` "the printer answered method M with error C (TEXT)".

**Reconnect**: when a session ends the link is Down with its reason. Wait, then try again. Waits: 1, 2, 4, 8, 16, 30,
30... s. A session that reached Up resets the next wait to 1 s. `tables/backoff.json`.

## 5. Status mapping

Input: the `1002` result. `M = machine_status.status`, `S = machine_status.sub_status` (numbers, floats rounded half
away from zero, anything else 0). Use `codes.json`:

1. If M is not 2: state and label from the machine table (unlisted: busy, "unknown machine status"). Message: none if
   idle; "unknown machine status M" for unlisted; else the label.
2. If M is 2: if S is in the sub-status table, its state; message = label, except none for "printing";
   `job_cancelled` = (S == 2504). Else by `print_status.state` (string): `paused` paused/"paused", `complete`
   finished/"complete", `cancelled` or `stopped` finished/"stopped" + cancelled, `error` error/"print error", otherwise
   printing/"unknown print sub-status S".
3. `machine_status.exception_status`: keep the numbers (rounded) other than 0. If any and the state is not finished:
   state error, message = for each "TEXT (C)" or "printer exception C", joined with ", ". (`job_cancelled` stays.)
4. `nozzle_c` = `extruder.temperature`, `bed_c` = `heater_bed.temperature` (numbers, single precision), always.
5. Job fields only if the state is preparing, printing, paused, finished or error **and** `print_status.filename` is a
   non-empty string: `job_file`; `progress` = (`print_status.progress`, else `machine_status.progress`) / 100 clamped
   to 0..1, single precision; `layer`, `total_layers`, `remaining_s` from `print_status.current_layer`,
   `total_layer`, `remaining_time_sec` (negative to 0, fraction cut, above u32 max = u32 max).

JSON shape: all keys present with `null`, except `job_cancelled`, present only when true. Key order as in `status.json`.

## 6. Status, polling, subscribers

- `status()`: if still connecting, an offline status "still connecting to the printer". Else call 1002: a reply is
  mapped; `unreachable` becomes an **offline status with the reason as message** (not an error); `refused` stays an
  error. Every status obtained this way is also sent to subscribers.
- Poller: while the link is Up, do that at once, then again `poll_interval_ms` after the previous one **finished**.
  Sent every time, changed or not. Each time the link is set Down (the drop, then every failed reconnect attempt) send
  one offline status with the reason.
- A mute printer: polls report offline while the link is still Up, until the ping fails (`ping_unanswered`).

## 7. Commands

| driver call | method | params |
|---|---|---|
| status | 1002 | `{}` |
| start | 1020 | below |
| pause / stop / resume | 1021 / 1022 / 1023 | `{}` |
| verify upload | 1046 | `{"storage_media":"local","filename":NAME}` |
| camera on | 1042 | `{"enable":true}` |
| history | 1036 | `{}` |
| render time-lapse | 1051 | `{"url":URL}` |

```json
{"storage_media":"local","filename":NAME,"config":{"delay_video":TIME_LAPSE,"printer_check":LEVEL_BED,"print_layout":"A","bedlevel_force":false,"slot_map":[]}}
```

Every key is always sent (the firmware remembers a key left out). After an accepted start, pause, resume or stop, call
1002 once (and publish it); a failure of that refresh is ignored.

**File names** (start, upload, time_lapse; checked first): 1..128 bytes of ASCII letters, digits, `. _ - + ( )` and
space; not starting with `.` or space, not ending with space. The error quotes the name in Rust debug form.

## 8. Upload

Order: check name; refuse empty (`refused` "refusing to upload an empty file"); take the per-printer upload lock; if the
link is Down, `unreachable` with its reason (still connecting passes); send; verify.

One new TCP connection (connect limit 10 s, TCP_NODELAY) for the whole file, chunks of 1048576 bytes, each sent once
and **never retried or resumed**. Per chunk, exactly:

```text
PUT /upload HTTP/1.1\r\n
Host: HOST:PORT\r\n
User-Agent: physical-tools\r\n
Accept: application/json\r\n
Content-Type: application/octet-stream\r\n
Content-Length: N\r\n
Content-Range: bytes START-END/TOTAL\r\n      (END inclusive)
X-File-Name: NAME\r\n                          (raw, spaces included)
X-File-MD5: 32 lowercase hex of the WHOLE file\r\n
X-Token: access code\r\n
Connection: keep-alive\r\n
\r\n
N bytes
```

Read the reply before sending the next chunk; sending plus reply has 60 s. Then close the connection.

Reply parsing: lines end with LF (CR optional), at most 8192 bytes including the end; status line `HTTP/1.x CODE`;
headers need a `:`; names case-insensitive; `Content-Length`, `Transfer-Encoding` containing `chunked` (wins),
`Connection` `close`/`keep-alive`; HTTP/1.0 defaults to close. No body for 1xx, 204, 304. Neither length nor chunked:
read to close (and the connection counts as not kept). Body at most 1 MiB.

Per reply, in order:

1. I/O or parse failure / timeout: `unreachable` "upload failed at byte START: WHY (not retried)" /
   "upload failed at byte START: no answer within 60s (not retried)".
2. Status not 200: `refused` "the printer answered the upload at byte START with HTTP C" + " (access code rejected)"
   for 401, + " (printer busy; not retried, a retried chunk corrupts the file)" for 429.
3. Body not all ASCII whitespace and not JSON: `other` "the printer's upload reply at byte START is not JSON".
   `error_code` (number only; a string counts as 0) not 0: `refused` "the printer refused the upload at byte START:
   error C (TEXT)".
4. Not the last chunk and the connection is not kept: `other` "the printer closed the connection after the chunk at
   byte START; an upload needs one connection and is not retried".

Connect failures: `unreachable` "could not connect to the printer's file port HOST:PORT: WHY" (or "... within 10s").

**Verify** (MQTT 1046): an `unreachable` here becomes `other` "the upload finished but could not be verified: WHY";
a non-zero error_code stays `refused`. `result.size` must be a number exactly equal to the byte count (3000.0 is fine,
2999.8 is not): else `other` "the printer stored S bytes of NAME, we sent N", or without a number "the printer did not
report a size for NAME; the upload could not be verified".

## 9. Camera (`snapshot`)

Its own HTTP service; works whether or not MQTT is up. Connect to HOST:`camera_port`, send

```text
GET /?action=snapshot HTTP/1.0\r\nHost: HOST\r\nAccept: image/jpeg\r\nConnection: close\r\n\r\n
```

Read in pieces; after each read:

1. Buffer above 4 MiB + 16 KiB: `other` "the camera sent more than a frame without ending it".
2. Until the image start is found: if 12 or more bytes and not starting `HTTP/`: `other` "the camera port did not
   answer with HTTP". Look for `FF D8 FF`. Found: the wanted length is the **last** line starting `content-length:`
   (lowercased) before it, if it parses as a number (this may be the response's own header). Not found and over
   16 KiB: `other` "the camera did not send an image".
3. Found: with a length, once that many bytes are there, that is the frame; without one, the frame ends at the first
   `FF D9` after the start.

End of stream before that: `other` "the camera stream ended before a whole frame arrived". A frame over 4 MiB: "the
camera frame is too large". It must start `FF D8` and end `FF D9`: "the camera frame is not a complete JPEG". Close the
connection. Network errors: `unreachable` "camera at HOST:PORT: WHY" (WHY = the OS error kind, e.g.
`connection refused`); time limit 8 s: "no frame arrived in time".

**Camera off**: only if the grab failed with `unreachable`: call 1042. If that fails: `unreachable`
"OFF; turning the camera on failed: ERR" (OFF = the camera message, ERR = the whole error text). Else retry for 8 s:
each try's time limit is the time left; after an `unreachable` sleep 250 ms; once 250 ms or less was left:
`unreachable` "WHY, also after turning the camera on". Other errors end it at once.

## 10. Time-lapse

1. Check name. Call 1002. If `machine_status.status` is 12: **rendering**.
2. If the mapped state is not idle or finished: `refused` "the printer is busy; get the time-lapse when it is idle".
3. Call 1036. In `history_task_list`, take the entry with `task_name` == NAME and the largest `begin_time` (missing
   sorts lowest; of equal ones the last). None: **not recorded**.
4. `time_lapse_video_status` of it: missing or 0 not recorded; 1 call 1051 with its `time_lapse_video_url`: ok **or
   unreachable** = rendering, else the error; 2 download; 3 `other` "the printer could not make the time-lapse video";
   N `other` "the printer reports an unknown time-lapse state N".

**Download**: from the url (trimmed) take FILE: the text after the first `file_name=` up to `&` or `#`; else, if it has
`://`, everything from the first `/` after the host (nothing: empty); else the url itself. The host is dropped: the
code only goes to the configured printer. Empty FILE: `other` "the printer gave no address for the time-lapse".
Percent-encode (uppercase hex) every byte except `A-Za-z0-9-._~/`; in FILE an existing `%XX` is kept; the token is
encoded without that exception. New connection:

```text
GET /download?X-Token=TOKEN&file_name=FILE HTTP/1.1\r\nHost: HOST:PORT\r\nUser-Agent: physical-tools\r\nConnection: close\r\n\r\n
```

Limit 300 s for the exchange ("the time-lapse did not arrive within 300s" / "fetching the time-lapse failed: WHY",
both `unreachable`), body at most 256 MiB. Status not 200: `refused` "the printer answered the time-lapse download with
HTTP C". Body empty, or first non-whitespace byte `{` or `<`: `other` "the printer answered the time-lapse download
without a video". **No error may contain the request line (it holds the code).**

## 11. Snapshot and time-lapse on other devices

A driver without them answers `not supported`; see `../device/`.
