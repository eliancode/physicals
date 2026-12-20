//! File upload: `PUT /upload` in 1 MB chunks, every chunk on **one** kept-alive connection, **never retried**.
//!
//! Why this is a hand-written HTTP/1.1 client and not a pooled one: the printer treats the upload as one session
//! and a retried chunk corrupts the file, so "one connection, no retry" has to be a property of the code, not of
//! a library's pool. Here the connection is opened once, each chunk is written once, and any failure ends the
//! upload with the byte offset it failed at.

use crate::codes::{as_i64, error_text};
use crate::config::AccessCode;
use async_trait::async_trait;
use bytes::Bytes;
use md5::{Digest, Md5};
use physical_device::DeviceError;
use serde_json::Value;
use std::io;
use std::time::Duration;
use tokio::io::{AsyncBufRead, AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::TcpStream;

pub(crate) const CHUNK_BYTES: usize = 1 << 20;
const MAX_RESPONSE_BODY: usize = 1 << 20;
/// The largest time-lapse taken from the printer.
const MAX_VIDEO: usize = 256 << 20;
const MAX_LINE: u64 = 8192;

/// What a finished upload looked like, for verification.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Receipt {
    pub bytes: u64,
    pub md5: String,
}

#[async_trait]
pub(crate) trait Uploader: Send + Sync {
    async fn upload(&self, file_name: &str, data: &Bytes) -> Result<Receipt, DeviceError>;
    /// Fetch a time-lapse video by the address the print history gives for it.
    async fn download_video(&self, url: &str) -> Result<Bytes, DeviceError>;
}

/// A file name the printer's storage and an HTTP header can both take: ASCII letters, digits and `._-+() `.
pub(crate) fn validate_file_name(name: &str) -> Result<(), DeviceError> {
    let ok = !name.is_empty()
        && name.len() <= 128
        && !name.starts_with('.')
        && !name.starts_with(' ')
        && !name.ends_with(' ')
        && name.chars().all(|c| {
            c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '+' | '(' | ')' | ' ')
        });
    if ok {
        Ok(())
    } else {
        Err(DeviceError::Refused(format!(
            "unusable file name {name:?}: use up to 128 ASCII letters, digits and ._-+() (no path, no leading dot)"
        )))
    }
}

/// The inclusive byte ranges of the chunks of a `total`-byte file.
pub(crate) fn chunk_ranges(total: usize, chunk: usize) -> Vec<(usize, usize)> {
    assert!(chunk > 0);
    (0..total)
        .step_by(chunk)
        .map(|start| (start, (start + chunk).min(total) - 1))
        .collect()
}

pub(crate) fn md5_hex(data: &[u8]) -> String {
    format!("{:x}", Md5::digest(data))
}

pub(crate) struct HttpUploader {
    pub host: String,
    pub port: u16,
    pub token: AccessCode,
    pub chunk_bytes: usize,
    pub connect_timeout: Duration,
    /// Per chunk: sending it and reading the answer.
    pub chunk_timeout: Duration,
    /// For a whole download.
    pub download_timeout: Duration,
}

impl HttpUploader {
    pub fn new(host: String, port: u16, token: AccessCode) -> Self {
        Self {
            host,
            port,
            token,
            chunk_bytes: CHUNK_BYTES,
            connect_timeout: Duration::from_secs(10),
            chunk_timeout: Duration::from_secs(60),
            download_timeout: Duration::from_secs(300),
        }
    }

    async fn connect(&self) -> Result<TcpStream, DeviceError> {
        let at = format!("the printer's file port {}:{}", self.host, self.port);
        let connecting = TcpStream::connect((self.host.as_str(), self.port));
        match tokio::time::timeout(self.connect_timeout, connecting).await {
            Err(_) => Err(DeviceError::Unreachable(format!(
                "could not connect to {at} within {:?}",
                self.connect_timeout
            ))),
            Ok(Err(e)) => Err(DeviceError::Unreachable(format!(
                "could not connect to {at}: {e}"
            ))),
            Ok(Ok(stream)) => Ok(stream),
        }
    }
}

/// The file an address from the print history names: its `file_name` parameter, the path of a full URL, or the
/// address itself. The host in it is dropped, because the access code only ever goes to the configured printer.
fn video_file(url: &str) -> &str {
    let url = url.trim();
    if let Some((_, rest)) = url.split_once("file_name=") {
        return rest.split(['&', '#']).next().unwrap_or(rest);
    }
    match url.split_once("://") {
        Some((_, rest)) => rest.find('/').map_or("", |i| &rest[i..]),
        None => url,
    }
}

/// Percent-encode everything but unreserved characters and `/`. `keep_escapes` leaves a `%XX` that is there already.
fn encode(value: &str, keep_escapes: bool) -> String {
    let bytes = value.as_bytes();
    let mut out = String::with_capacity(bytes.len());
    for (i, &b) in bytes.iter().enumerate() {
        let encoded = keep_escapes
            && b == b'%'
            && bytes
                .get(i + 1..i + 3)
                .is_some_and(|h| h.iter().all(u8::is_ascii_hexdigit));
        if encoded || b.is_ascii_alphanumeric() || b"-._~/".contains(&b) {
            out.push(b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

struct Response {
    status: u16,
    body: Vec<u8>,
    /// The connection may carry another request.
    keep_alive: bool,
}

async fn read_line<R: AsyncBufRead + Unpin>(r: &mut R) -> io::Result<String> {
    let mut line = String::new();
    let n = (&mut *r).take(MAX_LINE).read_line(&mut line).await?;
    if n == 0 {
        return Err(io::ErrorKind::UnexpectedEof.into());
    }
    if !line.ends_with('\n') {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "HTTP line too long",
        ));
    }
    Ok(line.trim_end_matches(['\r', '\n']).to_string())
}

fn invalid(msg: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, msg.to_string())
}

async fn read_response<R: AsyncBufRead + Unpin>(
    r: &mut R,
    max_body: usize,
) -> io::Result<Response> {
    let status_line = read_line(r).await?;
    let mut parts = status_line.split_whitespace();
    let version = parts.next().unwrap_or("");
    let status: u16 = parts
        .next()
        .and_then(|s| s.parse().ok())
        .ok_or_else(|| invalid("bad HTTP status line"))?;
    if !version.starts_with("HTTP/1.") {
        return Err(invalid("not an HTTP/1.x answer"));
    }
    let mut keep_alive = version != "HTTP/1.0";
    let mut content_length: Option<usize> = None;
    let mut chunked = false;
    loop {
        let line = read_line(r).await?;
        if line.is_empty() {
            break;
        }
        let Some((name, value)) = line.split_once(':') else {
            return Err(invalid("bad HTTP header"));
        };
        let value = value.trim();
        match name.trim().to_ascii_lowercase().as_str() {
            "content-length" => {
                content_length = Some(value.parse().map_err(|_| invalid("bad Content-Length"))?)
            }
            "transfer-encoding" => chunked = value.to_ascii_lowercase().contains("chunked"),
            "connection" => {
                let v = value.to_ascii_lowercase();
                if v.contains("close") {
                    keep_alive = false;
                } else if v.contains("keep-alive") {
                    keep_alive = true;
                }
            }
            _ => {}
        }
    }
    let mut body = Vec::new();
    if (100..200).contains(&status) || status == 204 || status == 304 {
        // no body
    } else if chunked {
        loop {
            let size_line = read_line(r).await?;
            let size_hex = size_line.split(';').next().unwrap_or("").trim();
            let size =
                usize::from_str_radix(size_hex, 16).map_err(|_| invalid("bad chunk size"))?;
            if size == 0 {
                // trailers until the blank line
                while !read_line(r).await?.is_empty() {}
                break;
            }
            if body.len().checked_add(size).is_none_or(|n| n > max_body) {
                return Err(invalid("response body too large"));
            }
            let start = body.len();
            body.resize(start + size, 0);
            r.read_exact(&mut body[start..]).await?;
            if !read_line(r).await?.is_empty() {
                return Err(invalid("bad chunk framing"));
            }
        }
    } else if let Some(n) = content_length {
        if n > max_body {
            return Err(invalid("response body too large"));
        }
        body.resize(n, 0);
        r.read_exact(&mut body).await?;
    } else {
        // Delimited by the connection closing: it cannot carry another request.
        keep_alive = false;
        (&mut *r)
            .take(max_body as u64 + 1)
            .read_to_end(&mut body)
            .await?;
        if body.len() > max_body {
            return Err(invalid("response body too large"));
        }
    }
    Ok(Response {
        status,
        body,
        keep_alive,
    })
}

#[async_trait]
impl Uploader for HttpUploader {
    async fn upload(&self, file_name: &str, data: &Bytes) -> Result<Receipt, DeviceError> {
        validate_file_name(file_name)?;
        let total = data.len();
        if total == 0 {
            return Err(DeviceError::Refused(
                "refusing to upload an empty file".into(),
            ));
        }
        let md5 = md5_hex(data);
        let ranges = chunk_ranges(total, self.chunk_bytes);

        let stream = self.connect().await?;
        let _ = stream.set_nodelay(true);
        let (rd, mut wr) = stream.into_split();
        let mut rd = BufReader::new(rd);

        let last = ranges.len() - 1;
        for (i, (start, end)) in ranges.into_iter().enumerate() {
            let part = &data[start..=end];
            let head = format!(
                "PUT /upload HTTP/1.1\r\nHost: {host}:{port}\r\nUser-Agent: physical-tools\r\n\
                 Accept: application/json\r\nContent-Type: application/octet-stream\r\n\
                 Content-Length: {len}\r\nContent-Range: bytes {start}-{end}/{total}\r\n\
                 X-File-Name: {name}\r\nX-File-MD5: {md5}\r\nX-Token: {token}\r\n\
                 Connection: keep-alive\r\n\r\n",
                host = self.host,
                port = self.port,
                len = part.len(),
                name = file_name,
                token = self.token.expose(),
            );
            let exchange = async {
                wr.write_all(head.as_bytes()).await?;
                wr.write_all(part).await?;
                wr.flush().await?;
                read_response(&mut rd, MAX_RESPONSE_BODY).await
            };
            let resp = match tokio::time::timeout(self.chunk_timeout, exchange).await {
                Err(_) => {
                    return Err(DeviceError::Unreachable(format!(
                        "upload failed at byte {start}: no answer within {:?} (not retried)",
                        self.chunk_timeout
                    )));
                }
                Ok(Err(e)) => {
                    return Err(DeviceError::Unreachable(format!(
                        "upload failed at byte {start}: {e} (not retried)"
                    )));
                }
                Ok(Ok(r)) => r,
            };
            if resp.status != 200 {
                let why = match resp.status {
                    401 => " (access code rejected)",
                    429 => " (printer busy; not retried, a retried chunk corrupts the file)",
                    _ => "",
                };
                return Err(DeviceError::Refused(format!(
                    "the printer answered the upload at byte {start} with HTTP {}{why}",
                    resp.status
                )));
            }
            let code = if resp.body.iter().all(u8::is_ascii_whitespace) {
                0
            } else {
                let v: Value = serde_json::from_slice(&resp.body).map_err(|_| {
                    DeviceError::Other(format!(
                        "the printer's upload reply at byte {start} is not JSON"
                    ))
                })?;
                v.get("error_code").and_then(as_i64).unwrap_or(0)
            };
            if code != 0 {
                return Err(DeviceError::Refused(format!(
                    "the printer refused the upload at byte {start}: error {code} ({})",
                    error_text(code)
                )));
            }
            if i < last && !resp.keep_alive {
                return Err(DeviceError::Other(format!(
                    "the printer closed the connection after the chunk at byte {start}; an upload needs one \
                     connection and is not retried"
                )));
            }
        }
        Ok(Receipt {
            bytes: total as u64,
            md5,
        })
    }

    async fn download_video(&self, url: &str) -> Result<Bytes, DeviceError> {
        let file = video_file(url);
        if file.is_empty() {
            return Err(DeviceError::Other(
                "the printer gave no address for the time-lapse".into(),
            ));
        }
        // The access code is part of the request line: no error below may quote it.
        let head = format!(
            "GET /download?X-Token={token}&file_name={file} HTTP/1.1\r\nHost: {host}:{port}\r\n\
             User-Agent: physical-tools\r\nConnection: close\r\n\r\n",
            token = encode(self.token.expose(), false),
            file = encode(file, true),
            host = self.host,
            port = self.port,
        );
        let stream = self.connect().await?;
        let (rd, mut wr) = stream.into_split();
        let mut rd = BufReader::new(rd);
        let exchange = async {
            wr.write_all(head.as_bytes()).await?;
            wr.flush().await?;
            read_response(&mut rd, MAX_VIDEO).await
        };
        let resp = tokio::time::timeout(self.download_timeout, exchange)
            .await
            .map_err(|_| {
                DeviceError::Unreachable(format!(
                    "the time-lapse did not arrive within {:?}",
                    self.download_timeout
                ))
            })?
            .map_err(|e| {
                DeviceError::Unreachable(format!("fetching the time-lapse failed: {e}"))
            })?;
        if resp.status != 200 {
            return Err(DeviceError::Refused(format!(
                "the printer answered the time-lapse download with HTTP {}",
                resp.status
            )));
        }
        // A failure can come as a JSON or HTML page with status 200.
        if matches!(
            resp.body.trim_ascii_start().first(),
            None | Some(b'{' | b'<')
        ) {
            return Err(DeviceError::Other(
                "the printer answered the time-lapse download without a video".into(),
            ));
        }
        Ok(resp.body.into())
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use axum::Router;
    use axum::extract::{ConnectInfo, State};
    use axum::http::{HeaderMap, StatusCode};
    use axum::routing::{get, put};
    use std::net::SocketAddr;
    use std::sync::{Arc, Mutex};

    #[derive(Clone, Debug)]
    pub(crate) struct Seen {
        pub peer: SocketAddr,
        pub range: String,
        pub name: String,
        pub md5: String,
        pub token: String,
        pub len: usize,
        pub content_length: String,
    }

    /// A fake printer upload endpoint. `fail_at` makes the request with that 0-based index answer `fail_status`.
    pub(crate) struct FakeHttp {
        pub port: u16,
        pub seen: Arc<Mutex<Vec<Seen>>>,
        pub body: Arc<Mutex<Vec<u8>>>,
    }

    #[derive(Clone)]
    struct St {
        seen: Arc<Mutex<Vec<Seen>>>,
        body: Arc<Mutex<Vec<u8>>>,
        fail_at: Option<usize>,
        fail_status: u16,
        error_code: i64,
    }

    async fn handler(
        State(st): State<St>,
        ConnectInfo(peer): ConnectInfo<SocketAddr>,
        headers: HeaderMap,
        body: Bytes,
    ) -> (StatusCode, String) {
        let h = |k: &str| {
            headers
                .get(k)
                .and_then(|v| v.to_str().ok())
                .unwrap_or("")
                .to_string()
        };
        let index = {
            let mut seen = st.seen.lock().unwrap();
            seen.push(Seen {
                peer,
                range: h("content-range"),
                name: h("x-file-name"),
                md5: h("x-file-md5"),
                token: h("x-token"),
                len: body.len(),
                content_length: h("content-length"),
            });
            seen.len() - 1
        };
        if Some(index) == st.fail_at {
            return (
                StatusCode::from_u16(st.fail_status).unwrap(),
                "{\"error_code\":0}".into(),
            );
        }
        st.body.lock().unwrap().extend_from_slice(&body);
        (
            StatusCode::OK,
            format!("{{\"error_code\":{}}}", st.error_code),
        )
    }

    /// Answers with the query it got, so a test sees the token and the decoded file name.
    async fn video(
        axum::extract::Query(q): axum::extract::Query<std::collections::HashMap<String, String>>,
    ) -> (StatusCode, String) {
        match q["file_name"].as_str() {
            "/gone.mp4" => (StatusCode::NOT_FOUND, String::new()),
            "/refused.mp4" => (StatusCode::OK, "{\"error_code\":1020}".into()),
            name => (StatusCode::OK, format!("video {name} {}", q["X-Token"])),
        }
    }

    #[tokio::test]
    async fn downloads_a_video_from_the_configured_printer_only() {
        let http = fake_http(None, 200, 0).await;
        let u = uploader(http.port);
        for (url, file) in [
            ("/local/aic_tlp/a (1).mp4", "/local/aic_tlp/a (1).mp4"),
            ("http://203.0.113.9:80/video/a%20b.mp4", "/video/a b.mp4"),
            (
                "http://x/download?X-Token=old&file_name=/v/a%2Bb.mp4&y=1",
                "/v/a+b.mp4",
            ),
        ] {
            let got = u.download_video(url).await.unwrap();
            assert_eq!(got, format!("video {file} SECRET-TOKEN"), "{url}");
        }
    }

    #[tokio::test]
    async fn a_failed_download_is_an_error_without_the_access_code() {
        let http = fake_http(None, 200, 0).await;
        for (port, url) in [
            (http.port, "/gone.mp4"),
            (http.port, "/refused.mp4"),
            (http.port, "http://host-only"),
            (1, "/a.mp4"),
        ] {
            let e = uploader(port).download_video(url).await.unwrap_err();
            assert!(!e.to_string().contains("SECRET"), "{e}");
        }
    }

    pub(crate) async fn fake_http(
        fail_at: Option<usize>,
        fail_status: u16,
        error_code: i64,
    ) -> FakeHttp {
        let st = St {
            seen: Default::default(),
            body: Default::default(),
            fail_at,
            fail_status,
            error_code,
        };
        let out = FakeHttp {
            port: 0,
            seen: st.seen.clone(),
            body: st.body.clone(),
        };
        let app = Router::new()
            .route("/upload", put(handler))
            .route("/download", get(video))
            .layer(axum::extract::DefaultBodyLimit::max(8 << 20))
            .with_state(st);
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            axum::serve(
                listener,
                app.into_make_service_with_connect_info::<SocketAddr>(),
            )
            .await
            .unwrap();
        });
        FakeHttp { port, ..out }
    }

    pub(crate) fn uploader(port: u16) -> HttpUploader {
        let mut u = HttpUploader::new("127.0.0.1".into(), port, AccessCode::new("SECRET-TOKEN"));
        u.chunk_timeout = Duration::from_secs(5);
        u
    }

    fn data(n: usize) -> Bytes {
        Bytes::from((0..n).map(|i| (i % 251) as u8).collect::<Vec<u8>>())
    }

    #[test]
    fn chunk_boundaries() {
        let mb = CHUNK_BYTES;
        assert_eq!(chunk_ranges(1, mb), vec![(0, 0)]);
        assert_eq!(chunk_ranges(mb - 1, mb), vec![(0, mb - 2)]);
        assert_eq!(chunk_ranges(mb, mb), vec![(0, mb - 1)]);
        assert_eq!(chunk_ranges(mb + 1, mb), vec![(0, mb - 1), (mb, mb)]);
        assert_eq!(
            chunk_ranges(2 * mb, mb),
            vec![(0, mb - 1), (mb, 2 * mb - 1)]
        );
        assert_eq!(
            chunk_ranges(2 * mb + 5, mb),
            vec![(0, mb - 1), (mb, 2 * mb - 1), (2 * mb, 2 * mb + 4)]
        );
        assert!(chunk_ranges(0, mb).is_empty());
    }

    #[test]
    fn md5_of_known_input() {
        assert_eq!(md5_hex(b"abc"), "900150983cd24fb0d6963f7d28e17f72");
    }

    #[test]
    fn file_names() {
        for ok in ["part.gcode", "part-12_a (1).gcode", "A+b.gcode"] {
            assert!(validate_file_name(ok).is_ok(), "{ok}");
        }
        for bad in [
            "",
            ".hidden",
            "a/b.gcode",
            "..\\x",
            "ä.gcode",
            "a\r\nX: y",
            "a\"b",
            " a",
            &"x".repeat(129),
        ] {
            assert!(validate_file_name(bad).is_err(), "{bad:?}");
        }
    }

    async fn run(len: usize, chunk: usize) -> (FakeHttp, Result<Receipt, DeviceError>) {
        let http = fake_http(None, 200, 0).await;
        let mut u = uploader(http.port);
        u.chunk_bytes = chunk;
        let r = u.upload("part.gcode", &data(len)).await;
        (http, r)
    }

    async fn check_ok(len: usize, chunk: usize) {
        let (http, r) = run(len, chunk).await;
        let receipt = r.unwrap();
        assert_eq!(receipt.bytes, len as u64);
        assert_eq!(receipt.md5, md5_hex(&data(len)));
        let seen = http.seen.lock().unwrap();
        let want = chunk_ranges(len, chunk);
        assert_eq!(seen.len(), want.len());
        for (s, (a, b)) in seen.iter().zip(&want) {
            assert_eq!(s.range, format!("bytes {a}-{b}/{len}"));
            assert_eq!(s.len, b - a + 1);
            assert_eq!(s.content_length, s.len.to_string());
            assert_eq!(s.name, "part.gcode");
            assert_eq!(s.md5, receipt.md5);
            assert_eq!(s.token, "SECRET-TOKEN");
        }
        // Every chunk on the same connection.
        assert!(
            seen.iter().all(|s| s.peer == seen[0].peer),
            "connection reused"
        );
        // The bytes arrived intact and in order.
        assert_eq!(*http.body.lock().unwrap(), data(len).to_vec());
    }

    #[tokio::test]
    async fn real_one_megabyte_chunks() {
        // exact multiple of 1 MB, one over, and a small file, with the production chunk size
        for len in [CHUNK_BYTES, 2 * CHUNK_BYTES, 2 * CHUNK_BYTES + 1, 17] {
            check_ok(len, CHUNK_BYTES).await;
        }
    }

    #[tokio::test]
    async fn small_chunks_exercise_many_requests_on_one_connection() {
        check_ok(1000, 100).await; // exact multiple, ten chunks
        check_ok(1001, 100).await;
        check_ok(1, 100).await;
    }

    #[tokio::test]
    async fn an_empty_file_is_refused_without_connecting() {
        let http = fake_http(None, 200, 0).await;
        let err = uploader(http.port)
            .upload("part.gcode", &Bytes::new())
            .await
            .unwrap_err();
        assert!(matches!(err, DeviceError::Refused(_)));
        assert!(http.seen.lock().unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_failed_chunk_ends_the_upload_and_is_never_retried() {
        for status in [500u16, 429, 401] {
            let http = fake_http(Some(1), status, 0).await;
            let mut u = uploader(http.port);
            u.chunk_bytes = 100;
            let err = u.upload("part.gcode", &data(450)).await.unwrap_err();
            let msg = err.to_string();
            assert!(matches!(err, DeviceError::Refused(_)), "{msg}");
            assert!(msg.contains("byte 100"), "{msg}");
            assert!(msg.contains(&status.to_string()), "{msg}");
            // chunk 0 ok, chunk 1 failed, nothing after, and no second attempt at chunk 1
            let seen = http.seen.lock().unwrap();
            assert_eq!(seen.len(), 2, "status {status}");
            assert_eq!(seen[1].range, "bytes 100-199/450");
            assert!(!msg.contains("SECRET-TOKEN"));
        }
    }

    #[tokio::test]
    async fn an_error_code_in_the_reply_ends_the_upload() {
        let http = fake_http(None, 200, 9004).await;
        let mut u = uploader(http.port);
        u.chunk_bytes = 100;
        let err = u.upload("part.gcode", &data(450)).await.unwrap_err();
        assert!(err.to_string().contains("MD5 check failed"), "{err}");
        assert_eq!(http.seen.lock().unwrap().len(), 1);
    }

    #[tokio::test]
    async fn an_unreachable_upload_port_is_unreachable_not_a_panic() {
        // Bind then drop to get a port nothing listens on.
        let l = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = l.local_addr().unwrap().port();
        drop(l);
        let err = uploader(port)
            .upload("a.gcode", &data(10))
            .await
            .unwrap_err();
        assert!(matches!(err, DeviceError::Unreachable(_)));
        assert!(!err.to_string().contains("SECRET-TOKEN"));
    }

    /// A raw server that answers the first chunk, then closes: the second chunk must fail, not reconnect.
    #[tokio::test]
    async fn a_dropped_connection_mid_upload_is_not_reopened() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let accepts = Arc::new(Mutex::new(0usize));
        let a = accepts.clone();
        tokio::spawn(async move {
            loop {
                let Ok((mut s, _)) = listener.accept().await else {
                    return;
                };
                *a.lock().unwrap() += 1;
                tokio::spawn(async move {
                    let mut buf = vec![0u8; 4096];
                    let _ = s.read(&mut buf).await; // the first chunk's head (and body, small)
                    let _ = s
                        .write_all(
                            b"HTTP/1.1 200 OK\r\nContent-Length: 16\r\n\r\n{\"error_code\":0}",
                        )
                        .await;
                    // hang up with the connection otherwise "keep-alive"
                });
            }
        });
        let mut u = uploader(port);
        u.chunk_bytes = 10;
        let err = u.upload("a.gcode", &data(30)).await.unwrap_err();
        assert!(err.to_string().contains("not retried"), "{err}");
        assert_eq!(*accepts.lock().unwrap(), 1, "no second connection");
    }

    #[tokio::test]
    async fn connection_close_between_chunks_is_an_error() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            let Ok((mut s, _)) = listener.accept().await else {
                return;
            };
            let mut buf = vec![0u8; 4096];
            let _ = s.read(&mut buf).await;
            let _ = s
                .write_all(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 16\r\n\r\n{\"error_code\":0}")
                .await;
            tokio::time::sleep(Duration::from_secs(2)).await;
        });
        let mut u = uploader(port);
        u.chunk_bytes = 10;
        let err = u.upload("a.gcode", &data(30)).await.unwrap_err();
        assert!(err.to_string().contains("closed the connection"), "{err}");
    }

    #[tokio::test]
    async fn chunked_and_empty_replies_are_understood() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            let Ok((mut s, _)) = listener.accept().await else {
                return;
            };
            let mut buf = vec![0u8; 4096];
            let _ = s.read(&mut buf).await;
            let _ = s
                .write_all(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10\r\n{\"error_code\":0}\r\n0\r\n\r\n")
                .await;
            let _ = s.read(&mut buf).await;
            let _ = s
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
                .await;
        });
        let mut u = uploader(port);
        u.chunk_bytes = 10;
        let r = u.upload("a.gcode", &data(20)).await.unwrap();
        assert_eq!(r.bytes, 20);
    }
}
