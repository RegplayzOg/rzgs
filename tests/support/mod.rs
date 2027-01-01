#![allow(dead_code)]

use rustls::pki_types::{PrivateKeyDer, PrivatePkcs8KeyDer};
use rustls::{ServerConfig, ServerConnection, StreamOwned};
use serde_json::{Map, Value, json};
use std::collections::BTreeMap;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};
use std::time::Duration;

const RESTART: [&str; 2] = ["port", "address_family"];
const NEXT: [&str; 2] = ["nvenc_preset", "qp"];

pub struct State {
    pub file: String,
    pub active: BTreeMap<String, String>,
    pub old: bool,
    pub stubborn: bool,
    pub user: String,
    pub password: String,
    pub cookie: Option<String>,
    pub devices: Vec<Value>,
    pub apps: Vec<Value>,
    pub running: String,
    pub log: String,
    pub restarts: usize,
    pub quits: usize,
    pub logins: usize,
    pub calls: Vec<(String, Value)>,
    pub silent: bool,
    pub forbidden: bool,
    pub pin: String,
    pub restored: usize,
    pub usb_driver: Option<&'static str>,
}

#[derive(Clone)]
pub struct Fake {
    pub port: u16,
    pub state: Arc<Mutex<State>>,
}

fn is_end(letter: char) -> bool {
    letter == '\r' || letter == '\n'
}

fn uncomment(text: &str) -> String {
    let mut out = String::new();
    let mut rest = text;
    while let Some(at) = rest.find('#') {
        out.push_str(&rest[..at]);
        rest = match rest[at..].find(is_end) {
            Some(end) => &rest[at + end..],
            None => "",
        };
    }
    out + rest
}

pub fn parse(file: &str) -> BTreeMap<String, String> {
    let mut out = BTreeMap::new();
    let mut rest = file;
    loop {
        rest = rest.trim_start_matches([' ', '\t', '\r', '\n']);
        if rest.is_empty() {
            return out;
        }
        let end = rest.find(is_end).unwrap_or(rest.len());
        let line = &rest[..end];
        let bare = line.split('#').next().unwrap_or_default().trim_end();
        let mut next = end;
        if let Some((name, value)) = bare.split_once('=')
            && !name.is_empty()
            && !value.trim_start_matches([' ', '\t']).is_empty()
        {
            let start = name.len() + 1 + (value.len() - value.trim_start_matches([' ', '\t']).len());
            let mut stop = end;
            if rest[start..].starts_with('[') {
                let mut depth = 0;
                stop = rest.len();
                for (at, letter) in rest[start..].char_indices() {
                    match letter {
                        '[' => depth += 1,
                        ']' => depth -= 1,
                        _ => {}
                    }
                    if depth == 0 {
                        stop = start + at + 1;
                        break;
                    }
                }
            }
            out.insert(
                uncomment(name.trim_end_matches([' ', '\t'])),
                uncomment(&rest[start..stop]),
            );
            next = stop;
        }
        rest = &rest[next..];
    }
}

fn write(settings: &Value) -> String {
    let mut out = String::new();
    for (key, value) in settings.as_object().unwrap() {
        match value {
            Value::Null => {}
            Value::String(text) if text.is_empty() => {}
            Value::String(text) => out.push_str(&format!("{key} = {text}\n")),
            other => out.push_str(&format!("{key} = {other}\n")),
        }
    }
    out
}

struct Answer {
    status: u16,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
}

fn good(body: Value) -> Answer {
    Answer {
        status: 200,
        headers: vec![("Content-Type".into(), "application/json".into())],
        body: body.to_string().into_bytes(),
    }
}

fn bad(status: u16, why: &str) -> Answer {
    Answer {
        status,
        ..good(json!({"status": false, "status_code": status, "error": why}))
    }
}

fn plain(status: u16, headers: Vec<(String, String)>) -> Answer {
    Answer {
        status,
        headers,
        body: Vec::new(),
    }
}

fn differing(one: &BTreeMap<String, String>, two: &BTreeMap<String, String>) -> Vec<String> {
    let mut keys: Vec<String> = one.keys().chain(two.keys()).cloned().collect();
    keys.sort();
    keys.dedup();
    keys.retain(|key| one.get(key) != two.get(key));
    keys
}

impl State {
    fn restart_needed(&self) -> Vec<String> {
        let mut keys = differing(&self.active, &parse(&self.file));
        keys.retain(|key| RESTART.contains(&key.as_str()));
        keys
    }

    fn answer(&mut self, method: &str, path: &str, cookie: Option<&str>, body: &[u8]) -> Option<Answer> {
        if self.forbidden {
            return Some(plain(403, vec![]));
        }
        let sent: Value = if body.is_empty() {
            Value::Null
        } else {
            match serde_json::from_slice(body) {
                Ok(value) => value,
                Err(_) => return Some(bad(400, "parse error")),
            }
        };
        self.calls.push((path.to_owned(), sent.clone()));
        let word = |key: &str| {
            sent.get(key)
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_owned()
        };
        let allowed = cookie.is_some() && cookie == self.cookie.as_deref();
        if path == "/api/login" {
            if word("username").eq_ignore_ascii_case(&self.user)
                && word("password") == self.password
                && !self.user.is_empty()
            {
                self.logins += 1;
                let cookie = format!("Session{}", self.logins);
                self.cookie = Some(cookie.clone());
                return Some(plain(
                    200,
                    vec![(
                        "Set-Cookie".into(),
                        format!("auth={cookie}; Secure; SameSite=Strict; Max-Age=2592000; Path=/"),
                    )],
                ));
            }
            return Some(plain(401, vec![]));
        }
        if path == "/api/password" {
            if !self.user.is_empty() && !allowed {
                return Some(bad(401, "Unauthorized"));
            }
            let name = match word("newUsername") {
                name if name.is_empty() => word("currentUsername"),
                name => name,
            };
            if name.is_empty() {
                return Some(bad(400, "Invalid Username"));
            }
            if !self.user.is_empty()
                && (!word("currentUsername").eq_ignore_ascii_case(&self.user)
                    || word("currentPassword") != self.password)
            {
                return Some(bad(400, "Invalid Current Credentials"));
            }
            if word("newPassword").is_empty() || word("newPassword") != word("confirmNewPassword") {
                return Some(bad(400, "Password Mismatch"));
            }
            self.user = name;
            self.password = word("newPassword");
            self.cookie = None;
            return Some(good(json!({"status": true})));
        }
        if self.user.is_empty() {
            return Some(plain(307, vec![("Location".into(), "/welcome".into())]));
        }
        if !allowed {
            return Some(bad(401, "Unauthorized"));
        }
        let uuid = word("uuid");
        Some(match (method, path) {
            ("GET", "/api/config") => {
                let mut out = Map::new();
                out.insert("status".into(), json!(true));
                out.insert("platform".into(), json!("windows"));
                out.insert("version".into(), json!("0.4.7.test"));
                out.insert("vdisplayStatus".into(), json!(0));
                if !self.old {
                    out.insert("restart_needed".into(), json!(self.restart_needed()));
                }
                for (key, value) in parse(&self.file) {
                    out.insert(key, json!(value));
                }
                good(Value::Object(out))
            }
            ("POST", "/api/config") => {
                assert!(sent.get("restart_needed").is_none());
                if self.stubborn {
                    return Some(bad(400, "The disk is full"));
                }
                let before = parse(&self.file);
                self.file = write(&sent);
                if self.old {
                    return Some(good(json!({"status": true})));
                }
                let streaming = self.devices.iter().any(|device| device["connected"] == true);
                let (next, live): (Vec<String>, Vec<String>) = differing(&before, &parse(&self.file))
                    .into_iter()
                    .filter(|key| !RESTART.contains(&key.as_str()))
                    .partition(|key| streaming && NEXT.contains(&key.as_str()));
                good(json!({
                    "status": true, "live": live, "next": next, "restart": self.restart_needed()
                }))
            }
            ("GET", "/api/clients/list") => {
                let mut reply = json!({
                    "named_certs": self.devices, "platform": "windows", "status": true
                });
                if let Some(driver) = self.usb_driver {
                    reply["usb_driver"] = json!(driver);
                    reply["usb_driver_version"] = json!("");
                }
                good(reply)
            }
            ("POST", "/api/clients/update") => {
                let commands = |key: &str| -> Value {
                    json!(
                        sent.get(key)
                            .and_then(Value::as_array)
                            .cloned()
                            .unwrap_or_default()
                    )
                };
                let found = self.devices.iter_mut().find(|device| device["uuid"] == uuid);
                let status = found.is_some();
                if let Some(device) = found {
                    device["name"] = json!(word("name"));
                    device["display_mode"] = json!(word("display_mode"));
                    device["perm"] = json!(
                        sent.get("perm").and_then(Value::as_u64).unwrap_or(0) & 0x073F_1F00
                    );
                    device["enable_legacy_ordering"] =
                        json!(sent.get("enable_legacy_ordering").and_then(Value::as_bool).unwrap_or(true));
                    device["allow_client_commands"] =
                        json!(sent.get("allow_client_commands").and_then(Value::as_bool).unwrap_or(true));
                    device["always_use_virtual_display"] = json!(
                        sent.get("always_use_virtual_display").and_then(Value::as_bool).unwrap_or(false)
                    );
                    let device = device.as_object_mut().unwrap();
                    for key in ["do", "undo"] {
                        device.remove(key);
                        let all = commands(key);
                        if !all.as_array().unwrap().is_empty() {
                            device.insert(key.into(), all);
                        }
                    }
                }
                good(json!({"status": status}))
            }
            ("POST", "/api/clients/disconnect") => {
                for device in &mut self.devices {
                    if device["uuid"] == uuid {
                        device["connected"] = json!(false);
                    }
                }
                good(json!({"status": true}))
            }
            ("POST", "/api/clients/unpair") => {
                self.devices.retain(|device| device["uuid"] != uuid);
                good(json!({"status": true}))
            }
            ("POST", "/api/clients/unpair-all") => {
                self.devices.clear();
                good(json!({"status": true}))
            }
            ("POST", "/api/pin") => {
                let right = word("pin") == self.pin;
                if right {
                    self.devices.push(device("new", &word("name"), 0x0300_0000, false));
                }
                good(json!({"status": right}))
            }
            ("POST", "/api/otp") => {
                if word("passphrase").len() < 4 {
                    bad(400, "Passphrase too short!")
                } else {
                    good(json!({
                        "otp": "4821", "ip": "192.168.1.20", "name": "Test PC",
                        "status": true, "message": "OTP created, effective within 3 minutes."
                    }))
                }
            }
            ("GET", "/api/apps") => good(json!({
                "apps": self.apps, "env": {}, "version": 2, "current_app": self.running,
                "host_uuid": "host-1", "host_name": "Test PC"
            })),
            ("POST", "/api/apps") => {
                self.running.clear();
                let mut app = sent.clone();
                if uuid.is_empty() {
                    app["uuid"] = json!(format!("made-{}", self.apps.len()));
                    self.apps.push(app);
                } else if let Some(old) = self.apps.iter_mut().find(|app| app["uuid"] == uuid) {
                    *old = app;
                } else {
                    self.apps.push(app);
                }
                good(json!({"status": true}))
            }
            ("POST", "/api/apps/delete") => {
                self.running.clear();
                self.apps.retain(|app| app["uuid"] != uuid);
                good(json!({"status": true}))
            }
            ("POST", "/api/apps/reorder") => {
                self.running.clear();
                let order: Vec<Value> = sent["order"].as_array().unwrap().clone();
                self.apps.sort_by_key(|app| {
                    order
                        .iter()
                        .position(|uuid| *uuid == app["uuid"])
                        .unwrap_or(usize::MAX)
                });
                good(json!({"status": true}))
            }
            ("POST", "/api/apps/launch") => {
                if self.apps.iter().any(|app| app["uuid"] == uuid) {
                    self.running = uuid;
                    good(json!({"status": true}))
                } else {
                    bad(400, "Cannot find requested application")
                }
            }
            ("POST", "/api/apps/close") => {
                self.running.clear();
                good(json!({"status": true}))
            }
            ("POST", "/api/covers/upload") => {
                if word("url").starts_with("https://images.igdb.com/") {
                    good(json!({"status": true, "path": format!("C:/covers/{}.png", word("key"))}))
                } else {
                    bad(400, "Only images.igdb.com is allowed")
                }
            }
            ("POST", "/api/reset-display-device-persistence") => {
                self.restored += 1;
                good(json!({"status": true}))
            }
            ("GET", "/api/logs") => Answer {
                status: 200,
                headers: vec![("Content-Type".into(), "text/plain; charset=windows-1252".into())],
                body: self.log.clone().into_bytes(),
            },
            ("POST", "/api/restart") => {
                self.restarts += 1;
                self.active = parse(&self.file);
                self.running.clear();
                self.cookie = None;
                return None;
            }
            ("POST", "/api/quit") => {
                self.quits += 1;
                self.silent = true;
                return None;
            }
            _ => plain(404, vec![]),
        })
    }
}

pub fn device(uuid: &str, name: &str, perm: u32, connected: bool) -> Value {
    json!({
        "name": name, "uuid": uuid, "display_mode": "", "perm": perm,
        "enable_legacy_ordering": true, "allow_client_commands": true,
        "always_use_virtual_display": false, "connected": connected
    })
}

impl Fake {
    pub fn start() -> Self {
        Self::at(0)
    }

    pub fn at(port: u16) -> Self {
        let made = rcgen::generate_simple_self_signed(vec!["Sunshine Gamestream Host".into()]).unwrap();
        let key = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(made.key_pair.serialize_der()));
        #[allow(deprecated)]
        let provider = Arc::new(rustls::crypto::ring::default_provider());
        let config = Arc::new(
            ServerConfig::builder_with_provider(provider)
                .with_safe_default_protocol_versions()
                .unwrap()
                .with_no_client_auth()
                .with_single_cert(vec![made.cert.der().clone()], key)
                .unwrap(),
        );
        let listener = TcpListener::bind(("127.0.0.1", port)).unwrap();
        let fake = Self {
            port: listener.local_addr().unwrap().port(),
            state: Arc::new(Mutex::new(State {
                file: concat!(
                    "# my own note\n",
                    "sunshine_name = Test PC\n",
                    "min_log_level = 1\n",
                    "global_prep_cmd = [{\"do\":\"one.exe\",\n  \"undo\":\"two.exe\",\"elevated\":\"true\"}]\n",
                    "nvenc_preset = 3\n",
                    "gamepad = x360\n",
                    "some_future_key = keep me\n",
                    "upnp = on\n",
                )
                .into(),
                user: "owner".into(),
                password: "p\"ass wörd".into(),
                cookie: None,
                devices: vec![
                    device("phone-1", "My Phone", 0x0713_1F00, true),
                    device("laptop-1", "Laptop", 0x073F_1F00, false),
                    device("tv-1", "", 0x0300_0000, false),
                ],
                apps: vec![
                    json!({"name": "Desktop", "uuid": "app-1", "image-path": "desktop.png"}),
                    json!({
                        "name": "Steam Big Picture", "uuid": "app-2", "cmd": "steam://open/bigpicture",
                        "auto-detach": true, "wait-all": true, "image-path": "steam.png",
                        "elevated": "false", "some-future-key": 7,
                        "prep-cmd": [{"do": "", "undo": "steam://close/bigpicture", "elevated": false}]
                    }),
                    json!({"name": "Blender", "uuid": "app-3", "cmd": "\"C:\\Program Files\\Blender\\blender.exe\""}),
                ],
                running: "app-1".into(),
                log: concat!(
                    "[2026-12-30 20:43:30.031]: Info: Sunshine version: 0.4.7\n",
                    "[2026-12-30 20:43:31.120]: Info: Found H.264 encoder: h264_nvenc [nvenc]\n",
                    "[2026-12-30 20:44:02.004]: Warning: Timed out waiting for a packet\n",
                    "[2026-12-30 20:44:05.500]: Info: CLIENT CONNECTED\n",
                )
                .into(),
                active: BTreeMap::new(),
                old: false,
                stubborn: false,
                restarts: 0,
                quits: 0,
                logins: 0,
                calls: Vec::new(),
                silent: false,
                forbidden: false,
                pin: "1234".into(),
                restored: 0,
                usb_driver: Some("ready"),
            })),
        };
        fake.change(|state| state.active = parse(&state.file));
        let state = fake.state.clone();
        std::thread::spawn(move || {
            for socket in listener.incoming().flatten() {
                let (state, config) = (state.clone(), config.clone());
                std::thread::spawn(move || serve(socket, config, state));
            }
        });
        fake
    }

    pub fn change(&self, action: impl FnOnce(&mut State)) {
        action(&mut self.state.lock().unwrap());
    }

    pub fn look<T>(&self, action: impl FnOnce(&State) -> T) -> T {
        action(&self.state.lock().unwrap())
    }
}

fn serve(socket: TcpStream, config: Arc<ServerConfig>, state: Arc<Mutex<State>>) {
    if state.lock().unwrap().silent {
        return;
    }
    let _ = socket.set_read_timeout(Some(Duration::from_secs(5)));
    let connection = ServerConnection::new(config).unwrap();
    let mut stream = StreamOwned::new(connection, socket);
    let mut data = Vec::new();
    let mut block = [0u8; 4096];
    let split = loop {
        if let Some(at) = data.windows(4).position(|part| part == b"\r\n\r\n") {
            break at;
        }
        match stream.read(&mut block) {
            Ok(0) | Err(_) => return,
            Ok(count) => data.extend_from_slice(&block[..count]),
        }
    };
    let head = String::from_utf8(data[..split].to_vec()).unwrap();
    let mut body = data[split + 4..].to_vec();
    let mut lines = head.split("\r\n");
    let mut first = lines.next().unwrap().split(' ');
    let (method, path) = (first.next().unwrap(), first.next().unwrap());
    let headers: BTreeMap<String, String> = lines
        .filter_map(|line| line.split_once(": "))
        .map(|(key, value)| (key.to_lowercase(), value.to_owned()))
        .collect();
    let length = headers
        .get("content-length")
        .map_or(0, |value| value.parse().unwrap());
    while body.len() < length {
        match stream.read(&mut block) {
            Ok(0) | Err(_) => return,
            Ok(count) => body.extend_from_slice(&block[..count]),
        }
    }
    let cookie = headers
        .get("cookie")
        .and_then(|line| line.strip_prefix("auth="));
    let typed = method != "POST"
        || headers
            .get("content-type")
            .is_some_and(|kind| kind.starts_with("application/json"));
    let answer = if typed {
        state.lock().unwrap().answer(method, path, cookie, &body)
    } else {
        Some(bad(400, "Content type mismatch"))
    };
    let Some(answer) = answer else { return };
    let mut out = format!("HTTP/1.1 {} X\r\n", answer.status);
    for (key, value) in &answer.headers {
        out.push_str(&format!("{key}: {value}\r\n"));
    }
    out.push_str(&format!("Content-Length: {}\r\n\r\n", answer.body.len()));
    let _ = stream.write_all(out.as_bytes());
    let _ = stream.write_all(&answer.body);
    let _ = stream.flush();
    stream.conn.send_close_notify();
    let _ = stream.flush();
}
