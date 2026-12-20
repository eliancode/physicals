//! Test doubles: a fake CC2 that speaks the printer's JSON, an in-process MQTT transport for it, and a minimal
//! real MQTT 3.1.1 broker on a local TCP port (so `rumqttc` itself is exercised).

use crate::mqtt::{ConnectError, Incoming, MqttConn, MqttConnector};
use async_trait::async_trait;
use bytes::BytesMut;
use rumqttc::ConnectReturnCode;
use rumqttc::mqttbytes::QoS;
use rumqttc::mqttbytes::v4::{ConnAck, Packet, PubAck, Publish, SubAck, SubscribeReasonCode, read};
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpListener;
use tokio::sync::mpsc;

pub(crate) fn idle_status() -> Value {
    json!({
        "machine_status": {"status": 1, "sub_status": 0, "exception_status": []},
        "print_status": {},
        "extruder": {"temperature": 25.0, "target": 0},
        "heater_bed": {"temperature": 24.0, "target": 0},
    })
}

pub(crate) fn printing_status(file: &str, progress: f64) -> Value {
    json!({
        "machine_status": {"status": 2, "sub_status": 2402, "exception_status": []},
        "print_status": {"filename": file, "progress": progress, "current_layer": 10,
                         "total_layer": 100, "remaining_time_sec": 1200, "state": "printing"},
        "extruder": {"temperature": 220.0, "target": 220},
        "heater_bed": {"temperature": 60.0, "target": 60},
    })
}

#[derive(Default)]
pub(crate) struct FakeState {
    pub status: Value,
    /// Every request the printer received: (method, params).
    pub requests: Vec<(u32, Value)>,
    /// `error_code` to answer a method with.
    pub errors: HashMap<u32, i64>,
    /// Methods the printer never answers.
    pub silent: HashSet<u32>,
    /// Stored files, answered by method 1046.
    pub files: HashMap<String, u64>,
    /// Override the file-detail reply to simulate incomplete firmware responses.
    pub file_detail: Option<Value>,
    /// The print history, answered by method 1036.
    pub history: Vec<Value>,
    pub register_error: Option<String>,
    /// How many registrations it accepted.
    pub registrations: usize,
    client: Option<String>,
}

/// A CC2 as seen over MQTT: feed it what a client publishes, get back what it publishes in answer.
pub(crate) struct FakeCc2 {
    pub sn: String,
    pub state: Mutex<FakeState>,
}

impl FakeCc2 {
    pub fn new(sn: &str) -> Arc<Self> {
        Arc::new(Self {
            sn: sn.to_string(),
            state: Mutex::new(FakeState {
                status: idle_status(),
                ..Default::default()
            }),
        })
    }

    pub fn requests(&self) -> Vec<(u32, Value)> {
        self.state.lock().unwrap().requests.clone()
    }

    pub fn requests_for(&self, method: u32) -> Vec<Value> {
        self.requests()
            .into_iter()
            .filter(|(m, _)| *m == method)
            .map(|(_, p)| p)
            .collect()
    }

    pub fn on_publish(&self, topic: &str, payload: &[u8]) -> Vec<(String, Vec<u8>)> {
        let Ok(v) = serde_json::from_slice::<Value>(payload) else {
            return vec![];
        };
        let base = format!("elegoo/{}", self.sn);
        let mut st = self.state.lock().unwrap();
        if topic == format!("{base}/api_register") {
            let (Some(client), Some(req)) = (
                v["client_id"].as_str().map(String::from),
                v["request_id"].as_str().map(String::from),
            ) else {
                return vec![];
            };
            let error = st.register_error.clone().unwrap_or_else(|| "ok".into());
            if error == "ok" {
                st.client = Some(client.clone());
                st.registrations += 1;
            }
            return vec![(
                format!("{base}/{req}/register_response"),
                json!({"client_id": client, "error": error})
                    .to_string()
                    .into_bytes(),
            )];
        }
        let Some(client) = st.client.clone() else {
            return vec![];
        };
        if topic != format!("{base}/{client}/api_request") {
            return vec![];
        }
        let (Some(id), Some(method)) = (v["id"].as_i64(), v["method"].as_u64()) else {
            return vec![];
        };
        let method = method as u32;
        let params = v["params"].clone();
        st.requests.push((method, params.clone()));
        if st.silent.contains(&method) {
            return vec![];
        }
        let code = st.errors.get(&method).copied().unwrap_or(0);
        let mut result = match method {
            1002 => st.status.clone(),
            1036 => json!({"history_task_list": st.history}),
            1046 => match params["filename"].as_str().and_then(|f| st.files.get(f)) {
                Some(size) => json!({"size": size}),
                None => json!({}),
            },
            _ => json!({}),
        };
        let code = if method == 1046 && result.get("size").is_none() && code == 0 {
            1021
        } else {
            code
        };
        if method == 1046
            && let Some(detail) = &st.file_detail
        {
            result = detail.clone();
        }
        result["error_code"] = json!(code);
        vec![(
            format!("{base}/{client}/api_response"),
            json!({"id": id, "method": method, "result": result})
                .to_string()
                .into_bytes(),
        )]
    }
}

/// In-process transport to a [`FakeCc2`].
pub(crate) struct FakeConnector {
    pub fake: Arc<FakeCc2>,
    /// Make the next connects fail: `(refused, message)`.
    pub fail: Mutex<Option<(bool, String)>>,
    pub connects: AtomicUsize,
    live: Mutex<Vec<mpsc::UnboundedSender<Incoming>>>,
}

impl FakeConnector {
    pub fn new(fake: Arc<FakeCc2>) -> Arc<Self> {
        Arc::new(Self {
            fake,
            fail: Mutex::new(None),
            connects: AtomicUsize::new(0),
            live: Mutex::new(vec![]),
        })
    }

    /// Cut every live connection, as a printer rebooting or the network dropping would.
    pub fn kill_connections(&self) {
        for tx in self.live.lock().unwrap().drain(..) {
            let _ = tx.send(Incoming::Closed("network is gone".into()));
        }
    }
}

struct FakeConn {
    fake: Arc<FakeCc2>,
    tx: mpsc::UnboundedSender<Incoming>,
    rx: mpsc::UnboundedReceiver<Incoming>,
    subs: HashSet<String>,
}

#[async_trait]
impl MqttConnector for Arc<FakeConnector> {
    async fn connect(&self, _client_id: &str) -> Result<Box<dyn MqttConn>, ConnectError> {
        self.connects.fetch_add(1, Ordering::SeqCst);
        if let Some((refused, msg)) = self.fail.lock().unwrap().clone() {
            return Err(if refused {
                ConnectError::Refused(msg)
            } else {
                ConnectError::Unreachable(msg)
            });
        }
        let (tx, rx) = mpsc::unbounded_channel();
        self.live.lock().unwrap().push(tx.clone());
        Ok(Box::new(FakeConn {
            fake: self.fake.clone(),
            tx,
            rx,
            subs: HashSet::new(),
        }))
    }
}

#[async_trait]
impl MqttConn for FakeConn {
    async fn subscribe(&mut self, topic: &str) -> Result<(), String> {
        self.subs.insert(topic.to_string());
        let _ = self.tx.send(Incoming::SubAck);
        Ok(())
    }

    async fn publish(&mut self, topic: &str, payload: Vec<u8>) -> Result<(), String> {
        for (t, p) in self.fake.on_publish(topic, &payload) {
            // A real broker only delivers to subscribers of the topic.
            if self.subs.contains(&t) {
                let _ = self.tx.send(Incoming::Message {
                    topic: t,
                    payload: p,
                });
            }
        }
        Ok(())
    }

    async fn next(&mut self) -> Incoming {
        self.rx
            .recv()
            .await
            .unwrap_or_else(|| Incoming::Closed("closed".into()))
    }
}

/// A minimal MQTT 3.1.1 broker for one fake CC2: checks the login (`elegoo` / `code`), acknowledges
/// subscriptions and QoS-1 publishes, and routes the fake's answers to subscribers. Returns its port.
pub(crate) async fn mini_broker(fake: Arc<FakeCc2>, access_code: &str) -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let code = access_code.to_string();
    tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = listener.accept().await else {
                return;
            };
            let (fake, code) = (fake.clone(), code.clone());
            tokio::spawn(async move {
                let mut inbuf = BytesMut::new();
                let mut subs: HashSet<String> = HashSet::new();
                let mut tmp = vec![0u8; 8192];
                loop {
                    // parse every complete packet we have
                    let mut out = BytesMut::new();
                    loop {
                        match read(&mut inbuf, 1 << 20) {
                            Ok(Packet::Connect(c)) => {
                                let ok = c
                                    .login
                                    .as_ref()
                                    .is_some_and(|l| l.username == "elegoo" && l.password == code);
                                let rc = if ok {
                                    ConnectReturnCode::Success
                                } else {
                                    ConnectReturnCode::BadUserNamePassword
                                };
                                ConnAck::new(rc, false).write(&mut out).unwrap();
                            }
                            Ok(Packet::Subscribe(s)) => {
                                for f in &s.filters {
                                    subs.insert(f.path.clone());
                                }
                                let codes = s
                                    .filters
                                    .iter()
                                    .map(|_| SubscribeReasonCode::Success(QoS::AtLeastOnce))
                                    .collect();
                                SubAck::new(s.pkid, codes).write(&mut out).unwrap();
                            }
                            Ok(Packet::Publish(p)) => {
                                if p.qos == QoS::AtLeastOnce {
                                    PubAck::new(p.pkid).write(&mut out).unwrap();
                                }
                                for (t, payload) in fake.on_publish(&p.topic, &p.payload) {
                                    if subs.contains(&t) {
                                        Publish::new(t, QoS::AtMostOnce, payload)
                                            .write(&mut out)
                                            .unwrap();
                                    }
                                }
                            }
                            Ok(Packet::PingReq) => {
                                out.extend_from_slice(&[0xD0, 0x00]);
                            }
                            Ok(Packet::Disconnect) => return,
                            Ok(_) => {}
                            Err(rumqttc::mqttbytes::Error::InsufficientBytes(_)) => break,
                            Err(_) => return,
                        }
                    }
                    if !out.is_empty() && sock.write_all(&out).await.is_err() {
                        return;
                    }
                    match sock.read(&mut tmp).await {
                        Ok(0) | Err(_) => return,
                        Ok(n) => inbuf.extend_from_slice(&tmp[..n]),
                    }
                }
            });
        }
    });
    port
}
