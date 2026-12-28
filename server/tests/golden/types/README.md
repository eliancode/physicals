# Goldens: `physical-types`

The exact behaviour of the Rust reference. Strings named `direct`, `stored`, `value`, `output`, `encoded`, `out_*` and
`body` are the Rust bytes: compare them byte for byte.

## Regenerate

```sh
cd server
cargo run --release -p physical-types --example golden
cargo build --release -p physical-server
target/release/physical-server print-schema > tests/golden/types/print-schema.json   # needs no config
```

Fully deterministic (fixed ids, timestamps, seed). serde_json is 1.0.154 with `preserve_order` and `raw_value`, as the
server is built, and **without** `float_roundtrip` and `arbitrary_precision`.

## Two encodings of the same thing

- **direct**: the struct serialized straight to text (API responses). Fields in declaration order. `f32` fields print
  as the shortest f32 (`0.4`).
- **value** / **stored**: through `serde_json::Value` (what the event log holds in `data`). Same key order (insertion),
  but every `f32` is first widened to `f64` (`0.4000000059604645`).

`Option` fields are written as `null`, except `DeviceStatus.job_cancelled` (omitted when false) and
`PrinterProfile.bed_origin` (omitted when both are zero, `-0.0` included). Maps (`settings`) are sorted by bytes; sets
(`extra`, `granted`) are in the enum's declaration order.

## Rules that show in the files

- Floats: f64 is printed plainly for `1e-5 <= |x| < 1e16`, f32 for about `1e-6 <= |x| < 1e13` (f32.jsonl has the
  edges); otherwise `1e+16`, `9.999999999999999e-6` (sign on positive exponents, no padding). Integral floats keep `.0`;
  `-0.0` stays. NaN and infinities are written as `null`.
- Reading floats is **not** correctly rounded: `number_parse.jsonl` has many inputs where the result differs from
  `strtod` by one ulp. A C reader that uses `strtod` will disagree on those.
- A stored row with NaN/inf in a required `f32` (`grams: null`) reads back as `Unknown`.
- `Event::Unknown` cannot be serialized (`direct_error`); the API stream skips such rows.
- Unknown fields are ignored. In a typed read of a struct a duplicate field is an error; in the log's path (`Value`
  first) the last one wins. Structs also accept a JSON array of the fields in order.
- Ids are not validated: any string is an id.

## Files

| File | One line holds | C test |
|---|---|---|
| `events.jsonl` | `name`, `type_name`, `v`, `stored` (log `data`), `direct` | build the same event, encode both ways |
| `stored_events.jsonl`, `types.jsonl`, `api.jsonl` | `type`, `name`, `direct`, `value` (or `*_error`) | decode `direct`, re-encode, compare |
| `decode_types.jsonl` | `type`, `input`, `ok`, `output` or `error` | typed read from text: accept/reject, re-encoding, message |
| `decode_events.jsonl` | a log row (`type_name`, `v`, `data`) and `unknown`, `out_type_name`, `out_stored`, `out_direct(_error)` | decode the row, compare. `serde_error` only explains why it is unknown; the server never shows it |
| `stream_keys.jsonl` | `key`, `ok`, `stream` (its JSON), `rekey` | parse and format stream keys |
| `ids.json` | prefixes and the shape of new ids (the one thing that varies at run time) | match new ids against the regex |
| `permissions.jsonl` | `permissions`, `granted`, `decisions` per capability; all 3 modes x (no extra, each one, camera+start_print, all); last line the default | |
| `transitions.jsonl` | `state`, `terminal`, `can_become` (every other pair is refused) | check all 81 pairs |
| `file_names.jsonl` | `check_file_name(name)` and its message | length is in bytes |
| `printer_file.jsonl` | `title`, `id`, `file_name` to `printer_file()` | the id's tail is its last 6 characters, not bytes |
| `functions.jsonl` | `accepts_job`, `offline`, `has_enough_for`, `share`, `further`; floats as hex f32 bits | |
| `f64.jsonl`, `f32.jsonl` | `[hex bits, direct text, text through Value]` | format the bits, compare both |
| `integers.jsonl` | `[input, re-encoded]` (beyond u64/i64 becomes a float) | |
| `number_parse.jsonl` | `input`, `f64_bits`, `f32_bits`, `value`, or `error` | |
| `strings_encode.jsonl` | UTF-8 bytes (hex) and the encoded JSON string | |
| `strings_decode.jsonl` | input bytes (hex); read as a `String` and as a `Value` (the messages can differ) | |
| `parse_errors.jsonl` | a document, `ok`, `output` or `error`, `line`, `column`; includes the nesting limit (128) | |
| `print-schema.json` | the whole output of `physical-server print-schema` | byte compare |

Not covered here (they belong to `physical-api`): `DeviceList`, `ReorderQueue`, `LoadSpool` bodies and the HTTP
rejection messages. Their schemas are in `print-schema.json`.
