//! Elegoo Centauri Carbon 2 driver (`elegoo-cc2`) for the physical-tools device standard.
//!
//! [`Cc2Driver`] implements [`physical_device::DeviceDriver`]; `connect` returns an `Arc<dyn PrinterDevice>`
//! ([`Cc2Printer`]). Config JSON:
//!
//! ```json
//! {"host": "192.168.1.50", "serial": "optional, discovered over UDP when absent",
//!  "access_code_file": "/path/to/file"}
//! ```
//!
//! The access code is read from that file (or from the environment variable named by `access_code_env`), never
//! from the config itself; it is held in a redacted type and is never logged or put in an error message.
//!
//! # Protocol
//!
//! The CC2's LAN-only mode (not SDCP, which was the CC1). All of it is in this crate:
//!
//! - **discovery**: UDP `{"id":0,"method":7000}` to port 52700; the reply carries the serial number.
//! - **control**: MQTT 3.1.1 on `<ip>:1883`, user `elegoo`, password = access code. Register on
//!   `elegoo/<sn>/api_register`, then `{"id","method","params"}` on `elegoo/<sn>/<client_id>/api_request`,
//!   answered on `.../api_response`. Methods: 1002 status, 1020 start, 1021 pause, 1022 stop, 1023 resume,
//!   1046 file detail. A session that drops is rebuilt with backoff and registered again; while it is down the
//!   printer reports `Offline`.
//! - **upload**: HTTP `PUT /upload` on port 80 in 1 MB chunks with `Content-Range`, `X-File-Name`, `X-File-MD5`
//!   and `X-Token`, all on one kept-alive connection and never retried (a retried chunk corrupts the file),
//!   then a size check against method 1046.
//! - **camera**: the printer's own MJPEG stream on `<ip>:8080` (no login); `snapshot()` reads its first frame and
//!   closes the connection. Checked on the real printer on 2026-12-07. While the stream is off the port refuses
//!   connections (seen on 2026-12-21); `snapshot()` then turns it on with method 1042, which is from the protocol notes
//!   and not yet checked on the real printer.
//!
//! Status is polled (default every 3 s) and each result is sent to `subscribe()`; the printer's own pushes on
//! `elegoo/<sn>/api_status` are not used.
//!
//! # What is verified, and what is not
//!
//! Checked against a real CC2 (fw 02.01.01.13): discovery, MQTT login, registration, status, history and the file
//! list, and a complete real print (upload, start, running status, end). **Not verified against hardware: pause,
//! resume and stop.** The wire format follows ElegooSlicer captures and the elegoo-homeassistant client's protocol
//! notes, and those calls are tested here only against fakes (an in-process fake printer, a local MQTT broker, a
//! local HTTP server). The resume method (1023) is from those notes only, and this crate never calls the history
//! method (1036). Starting a print is always a person's call.
//!
//! The code tables (in the private `codes` module) cover the machine and print sub-statuses seen on the printer; a code
//! outside them maps to `Busy` (or `Printing` inside a job) with the number in the message, never to `Idle`.

mod camera;
mod codes;
mod config;
mod core;
mod discovery;
mod driver;
mod mqtt;
mod printer;
mod upload;

#[cfg(test)]
mod testkit;

pub use config::{AccessCode, Cc2Config};
pub use discovery::{DISCOVERY_PORT, DiscoveredPrinter, discover, discover_broadcast};
pub use driver::Cc2Driver;
pub use printer::{Cc2Printer, DRIVER_ID};
