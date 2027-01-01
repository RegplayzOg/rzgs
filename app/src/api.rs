use crate::config::{Applied, Config};
use crate::device::{Device, UsbDriver};
use crate::http::{self, Address, Fault, Fingerprint, Reply, Request};
use crate::program::Program;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::time::Duration;

const PATIENCE: Duration = Duration::from_secs(12);
const LONG_PATIENCE: Duration = Duration::from_secs(40);

#[derive(Clone, Debug, PartialEq)]
pub enum Problem {
    Unreachable,
    Silent,
    IdentityChanged(Fingerprint),
    WrongLogin,
    SignedOut,
    NeedsLogin,
    NotAllowed,
    Refused(String),
    Odd(String),
}

impl Problem {
    pub fn text(&self) -> String {
        match self {
            Self::Unreachable => "rzgs is not answering. Check that it is running.".into(),
            Self::Silent => "rzgs stopped answering. Try again.".into(),
            Self::IdentityChanged(_) => {
                "This PC's identity changed since last time. That is normal after reinstalling rzgs. If you did not, do not sign in.".into()
            }
            Self::WrongLogin => "Wrong username or password.".into(),
            Self::SignedOut => "You were signed out. Sign in again.".into(),
            Self::NeedsLogin => "This rzgs has no login yet.".into(),
            Self::NotAllowed => {
                "rzgs does not let this device manage it. Change \"Who can manage rzgs\" on the PC itself.".into()
            }
            Self::Refused(why) => why.clone(),
            Self::Odd(why) => format!("rzgs sent an unexpected answer ({why})."),
        }
    }
}

impl From<Fault> for Problem {
    fn from(fault: Fault) -> Self {
        match fault {
            Fault::Unreachable => Self::Unreachable,
            Fault::Silent => Self::Silent,
            Fault::IdentityChanged(found) => Self::IdentityChanged(found),
            Fault::Broken(why) => Self::Odd(why),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Library {
    pub programs: Vec<Program>,
    pub running: String,
    pub host_name: String,
    pub host_uuid: String,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Code {
    pub code: String,
    pub address: String,
    pub host_name: String,
    pub passphrase: String,
    pub port: u16,
}

impl Code {
    pub fn link(&self) -> String {
        format!(
            "art://{}:{}?pin={}&passphrase={}&name={}",
            self.address,
            self.port,
            self.code,
            escape(&self.passphrase),
            escape(&self.host_name)
        )
    }
}

fn escape(text: &str) -> String {
    text.bytes()
        .map(|byte| match byte {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => {
                (byte as char).to_string()
            }
            other => format!("%{other:02X}"),
        })
        .collect()
}

#[derive(Clone)]
pub struct Host {
    pub address: Address,
    pub trusted: Option<Fingerprint>,
    cookie: Option<String>,
    login: Option<(String, String)>,
    pub usb_driver: UsbDriver,
}

type Outcome<T> = Result<T, Problem>;

impl Host {
    pub fn new(address: Address, trusted: Option<Fingerprint>) -> Self {
        Self {
            address,
            trusted,
            cookie: None,
            login: None,
            usb_driver: UsbDriver::default(),
        }
    }

    fn call(
        &self,
        method: &str,
        path: &str,
        body: Option<&Value>,
        patience: Duration,
    ) -> Result<(Reply, Fingerprint), Fault> {
        let body = body.map(|value| value.to_string().into_bytes());
        http::send(
            &self.address,
            self.trusted,
            &Request {
                method,
                path,
                cookie: self.cookie.as_deref(),
                body: body.as_deref(),
                patience,
            },
        )
    }

    pub fn identity(&self) -> Outcome<Fingerprint> {
        Ok(self.call("GET", "/api/config", None, PATIENCE)?.1)
    }

    pub fn needs_login(&self) -> Outcome<bool> {
        let (reply, _) = self.call("GET", "/api/config", None, PATIENCE)?;
        Ok(asks_for_first_login(&reply))
    }

    pub fn sign_in(&mut self, name: &str, password: &str) -> Outcome<()> {
        if self.trusted.is_none() {
            return Err(Problem::Odd("unknown identity".into()));
        }
        if self.needs_login()? {
            return Err(Problem::NeedsLogin);
        }
        let (reply, _) = self.call(
            "POST",
            "/api/login",
            Some(&json!({"username": name, "password": password})),
            PATIENCE,
        )?;
        match reply.status {
            200 => {
                let cookie = reply
                    .header("set-cookie")
                    .and_then(|line| line.split(';').next())
                    .and_then(|pair| pair.trim().strip_prefix("auth="))
                    .filter(|value| {
                        !value.is_empty() && value.bytes().all(|b| b.is_ascii_graphic())
                    })
                    .ok_or_else(|| Problem::Odd("no session".into()))?;
                self.cookie = Some(cookie.to_owned());
                self.login = Some((name.to_owned(), password.to_owned()));
                Ok(())
            }
            401 => Err(Problem::WrongLogin),
            403 => Err(Problem::NotAllowed),
            other => Err(Problem::Odd(other.to_string())),
        }
    }

    pub fn create_login(&mut self, name: &str, password: &str) -> Outcome<()> {
        self.change_login("", "", name, password)?;
        self.sign_in(name, password)
    }

    pub fn change_login(
        &mut self,
        old_name: &str,
        old_password: &str,
        name: &str,
        password: &str,
    ) -> Outcome<()> {
        let body = json!({
            "currentUsername": old_name,
            "currentPassword": old_password,
            "newUsername": name,
            "newPassword": password,
            "confirmNewPassword": password,
        });
        match self.post("/api/password", &body) {
            Err(Problem::Refused(why)) if why.contains("Current") => Err(Problem::Refused(
                "Your current username or password is wrong.".into(),
            )),
            other => other.map(|_| ()),
        }
    }

    fn signed(
        &mut self,
        method: &str,
        path: &str,
        body: Option<&Value>,
        patience: Duration,
    ) -> Outcome<Reply> {
        let (reply, _) = self.call(method, path, body, patience)?;
        if reply.status != 401 {
            return Ok(reply);
        }
        let Some((name, password)) = self.login.clone() else {
            return Err(Problem::SignedOut);
        };
        self.cookie = None;
        match self.sign_in(&name, &password) {
            Ok(()) => {}
            Err(Problem::WrongLogin) => {
                self.login = None;
                return Err(Problem::SignedOut);
            }
            Err(other) => return Err(other),
        }
        let (reply, _) = self.call(method, path, body, patience)?;
        if reply.status == 401 {
            return Err(Problem::SignedOut);
        }
        Ok(reply)
    }

    fn get(&mut self, path: &str) -> Outcome<Value> {
        let reply = self.signed("GET", path, None, PATIENCE)?;
        understand(&reply)
    }

    fn post(&mut self, path: &str, body: &Value) -> Outcome<Value> {
        self.post_slowly(path, body, PATIENCE)
    }

    fn post_slowly(&mut self, path: &str, body: &Value, patience: Duration) -> Outcome<Value> {
        let reply = self.signed("POST", path, Some(body), patience)?;
        understand(&reply)
    }

    pub fn config(&mut self) -> Outcome<Config> {
        let reply = self.get("/api/config")?;
        Config::read(&reply).ok_or_else(|| Problem::Odd("settings".into()))
    }

    pub fn save_config(
        &mut self,
        changes: &BTreeMap<String, String>,
    ) -> Outcome<(Config, Option<Applied>)> {
        let now = self.config()?;
        let reply = self.post_slowly("/api/config", &now.with(changes), LONG_PATIENCE)?;
        let after = self.config()?;
        let expected = now.with(changes);
        if after.with(&BTreeMap::new()) != expected {
            return Err(Problem::Odd("the settings did not save completely".into()));
        }
        Ok((after, Applied::read(&reply)))
    }

    pub fn devices(&mut self) -> Outcome<Vec<Device>> {
        let reply = self.get("/api/clients/list")?;
        self.usb_driver = UsbDriver::read(&reply);
        Ok(reply
            .get("named_certs")
            .and_then(Value::as_array)
            .map(|all| all.iter().filter_map(Device::read).collect())
            .unwrap_or_default())
    }

    pub fn watch(&mut self) -> Outcome<(Vec<Device>, Library)> {
        let login = self.login.take();
        let found = self
            .devices()
            .and_then(|devices| Ok((devices, self.library()?)));
        self.login = login;
        found
    }

    pub fn save_device(&mut self, device: &Device) -> Outcome<()> {
        self.post("/api/clients/update", &device.write())
            .map(drop)
            .map_err(|problem| match problem {
                Problem::Refused(_) => Problem::Refused("That device is not paired any more.".into()),
                other => other,
            })
    }

    pub fn disconnect(&mut self, uuid: &str) -> Outcome<()> {
        self.post("/api/clients/disconnect", &json!({"uuid": uuid}))
            .map(drop)
    }

    pub fn unpair(&mut self, uuid: &str) -> Outcome<()> {
        self.post("/api/clients/unpair", &json!({"uuid": uuid}))
            .map(drop)
    }

    pub fn unpair_all(&mut self) -> Outcome<()> {
        self.post("/api/clients/unpair-all", &json!({})).map(drop)
    }

    pub fn pair(&mut self, pin: &str, name: &str) -> Outcome<()> {
        self.post("/api/pin", &json!({"pin": pin.trim(), "name": name.trim()}))
            .map(drop)
            .map_err(|problem| match problem {
                Problem::Refused(_) => Problem::Refused(
                    "That did not work. Check the PIN, and keep the pairing window open on your device.".into(),
                ),
                other => other,
            })
    }

    pub fn one_time_code(&mut self, passphrase: &str, name: &str) -> Outcome<Code> {
        let reply = self.post(
            "/api/otp",
            &json!({"passphrase": passphrase, "deviceName": name.trim()}),
        )?;
        let word = |key: &str| {
            reply
                .get(key)
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_owned()
        };
        let address = if self.address.is_local() {
            word("ip")
        } else {
            self.address.host.clone()
        };
        Ok(Code {
            code: word("otp"),
            address,
            host_name: word("name"),
            passphrase: passphrase.to_owned(),
            port: self.address.port.saturating_sub(1),
        })
    }

    pub fn library(&mut self) -> Outcome<Library> {
        let reply = self.get("/api/apps")?;
        let word = |key: &str| {
            reply
                .get(key)
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_owned()
        };
        Ok(Library {
            programs: reply
                .get("apps")
                .and_then(Value::as_array)
                .map(|all| all.iter().filter_map(Program::read).collect())
                .unwrap_or_default(),
            running: word("current_app"),
            host_name: word("host_name"),
            host_uuid: word("host_uuid"),
        })
    }

    pub fn save_program(&mut self, program: &Program) -> Outcome<()> {
        self.post("/api/apps", &program.write()).map(drop)
    }

    pub fn delete_program(&mut self, uuid: &str) -> Outcome<()> {
        self.post("/api/apps/delete", &json!({"uuid": uuid}))
            .map(drop)
    }

    pub fn reorder(&mut self, order: &[String]) -> Outcome<()> {
        self.post("/api/apps/reorder", &json!({"order": order}))
            .map(drop)
    }

    pub fn launch(&mut self, uuid: &str) -> Outcome<()> {
        self.post_slowly("/api/apps/launch", &json!({"uuid": uuid}), LONG_PATIENCE)
            .map(drop)
    }

    pub fn close_app(&mut self) -> Outcome<()> {
        self.post_slowly("/api/apps/close", &json!({}), LONG_PATIENCE)
            .map(drop)
    }

    pub fn reset_screens(&mut self) -> Outcome<()> {
        self.post("/api/reset-display-device-persistence", &json!({}))
            .map(drop)
    }

    pub fn save_cover(&mut self, key: &str, url: &str) -> Outcome<String> {
        let reply = self.post_slowly(
            "/api/covers/upload",
            &json!({"key": key, "url": url}),
            LONG_PATIENCE,
        )?;
        reply
            .get("path")
            .and_then(Value::as_str)
            .map(str::to_owned)
            .ok_or_else(|| Problem::Odd("cover".into()))
    }

    pub fn log(&mut self) -> Outcome<String> {
        let reply = self.signed("GET", "/api/logs", None, PATIENCE)?;
        if reply.status != 200 {
            return Err(refusal(&reply));
        }
        Ok(String::from_utf8_lossy(&reply.body).into_owned())
    }

    pub fn restart(&mut self) -> Outcome<()> {
        self.stop("/api/restart")
    }

    pub fn quit(&mut self) -> Outcome<()> {
        self.stop("/api/quit")
    }

    fn stop(&mut self, path: &str) -> Outcome<()> {
        self.config()?;
        match self.signed("POST", path, Some(&json!({})), LONG_PATIENCE) {
            Ok(reply) if reply.status == 200 => Ok(()),
            Ok(reply) => Err(refusal(&reply)),
            Err(Problem::Silent | Problem::Unreachable) => Ok(()),
            Err(other) => Err(other),
        }
    }
}

fn asks_for_first_login(reply: &Reply) -> bool {
    (300..400).contains(&reply.status)
        && reply
            .header("location")
            .is_some_and(|place| place.contains("welcome"))
}

fn refusal(reply: &Reply) -> Problem {
    if asks_for_first_login(reply) {
        return Problem::NeedsLogin;
    }
    if reply.status == 403 {
        return Problem::NotAllowed;
    }
    let told: Option<String> = serde_json::from_slice::<Value>(&reply.body)
        .ok()
        .and_then(|value| {
            ["error", "message"]
                .iter()
                .find_map(|key| value.get(*key).and_then(Value::as_str).map(str::to_owned))
        })
        .filter(|text| !text.trim().is_empty());
    match told {
        Some(text) => Problem::Refused(text),
        None => Problem::Odd(reply.status.to_string()),
    }
}

fn understand(reply: &Reply) -> Outcome<Value> {
    if reply.status != 200 {
        return Err(refusal(reply));
    }
    let value: Value = serde_json::from_slice(&reply.body)
        .map_err(|_| Problem::Odd("it could not be read".into()))?;
    match value.get("status") {
        Some(Value::Bool(false)) => Err(match refusal(reply) {
            Problem::Odd(_) => Problem::Refused("rzgs said no.".into()),
            other => other,
        }),
        Some(Value::String(text)) if text == "false" => Err(match refusal(reply) {
            Problem::Odd(_) => Problem::Refused("rzgs said no.".into()),
            other => other,
        }),
        _ => Ok(value),
    }
}
