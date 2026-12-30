use crate::http::{Address, Fingerprint};
use serde::{Deserialize, Serialize};
use std::path::{Path, PathBuf};

#[derive(Serialize, Deserialize, Clone, Debug, Default, PartialEq)]
pub struct Saved {
    #[serde(default)]
    pub address: String,
    #[serde(default)]
    pub user: String,
    #[serde(default)]
    pub remember: bool,
    #[serde(default)]
    pub known: Vec<(String, String)>,
}

pub trait Vault: Send {
    fn read(&self) -> Saved;
    fn write(&self, saved: &Saved);
    fn password(&self, address: &str, user: &str) -> Option<String>;
    fn keep_password(&self, address: &str, user: &str, password: Option<&str>) -> bool;
}

impl Saved {
    pub fn trusted(&self, address: &Address) -> Option<Fingerprint> {
        let name = address.to_string();
        let text = &self.known.iter().find(|(known, _)| *known == name)?.1;
        unhex(text)
    }

    pub fn trust(&mut self, address: &Address, found: Fingerprint) {
        let name = address.to_string();
        self.known.retain(|(known, _)| *known != name);
        self.known.push((name, hex(&found)));
    }
}

pub fn hex(data: &[u8]) -> String {
    data.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn unhex(text: &str) -> Option<Fingerprint> {
    if text.len() != 64 || !text.is_ascii() {
        return None;
    }
    let mut out = [0u8; 32];
    for (index, byte) in out.iter_mut().enumerate() {
        *byte = u8::from_str_radix(&text[index * 2..index * 2 + 2], 16).ok()?;
    }
    Some(out)
}

pub struct Disk {
    file: Option<PathBuf>,
}

impl Disk {
    pub fn new() -> Self {
        let folder = if cfg!(windows) {
            std::env::var_os("APPDATA").map(PathBuf::from)
        } else {
            std::env::var_os("XDG_CONFIG_HOME")
                .map(PathBuf::from)
                .or_else(|| std::env::var_os("HOME").map(|home| PathBuf::from(home).join(".config")))
        };
        Self {
            file: folder.map(|folder| folder.join("rzgs").join("host.json")),
        }
    }
}

impl Disk {
    pub fn folder(&self) -> Option<&Path> {
        self.file.as_deref()?.parent()
    }
}

impl Default for Disk {
    fn default() -> Self {
        Self::new()
    }
}

impl Vault for Disk {
    fn read(&self) -> Saved {
        self.file
            .as_ref()
            .and_then(|file| std::fs::read(file).ok())
            .and_then(|data| serde_json::from_slice(&data).ok())
            .unwrap_or_default()
    }

    fn write(&self, saved: &Saved) {
        let Some(file) = &self.file else { return };
        if let Some(folder) = file.parent() {
            let _ = std::fs::create_dir_all(folder);
        }
        let Ok(data) = serde_json::to_vec_pretty(saved) else {
            return;
        };
        let draft = file.with_extension("tmp");
        if std::fs::write(&draft, data).is_ok() {
            let _ = std::fs::rename(&draft, file);
        }
    }

    #[cfg(windows)]
    fn password(&self, address: &str, user: &str) -> Option<String> {
        keyring::Entry::new(&format!("rzgs {address}"), user)
            .ok()?
            .get_password()
            .ok()
    }

    #[cfg(windows)]
    fn keep_password(&self, address: &str, user: &str, password: Option<&str>) -> bool {
        let Ok(entry) = keyring::Entry::new(&format!("rzgs {address}"), user) else {
            return false;
        };
        match password {
            Some(password) => entry.set_password(password).is_ok(),
            None => matches!(
                entry.delete_credential(),
                Ok(()) | Err(keyring::Error::NoEntry)
            ),
        }
    }

    #[cfg(not(windows))]
    fn password(&self, _: &str, _: &str) -> Option<String> {
        None
    }

    #[cfg(not(windows))]
    fn keep_password(&self, _: &str, _: &str, password: Option<&str>) -> bool {
        password.is_none()
    }
}
