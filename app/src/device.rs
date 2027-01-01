use crate::config::flag;
use serde_json::{Value, json};

pub const ALL: u32 = 0x073F_1F00;
pub const USB: u32 = 0x0020_0000;
pub const WATCH: u32 = 0x0300_0000;
const LIST: u32 = 0x0100_0000;
const VIEW: u32 = 0x0200_0000;
const LAUNCH: u32 = 0x0400_0000;

pub struct Right {
    pub bit: u32,
    pub label: &'static str,
    note: &'static str,
    implied_by: u32,
}

pub struct Group {
    pub name: &'static str,
    pub rights: &'static [Right],
}

const fn right(bit: u32, label: &'static str, note: &'static str, implied_by: u32) -> Right {
    Right {
        bit,
        label,
        note,
        implied_by,
    }
}

pub const GROUPS: [Group; 3] = [
    Group {
        name: "Files and copied text",
        rights: &[
            right(
                0x0008_0000,
                "Open and download files from this PC",
                "Shows this PC's folders on the device.",
                0,
            ),
            right(
                0x0004_0000,
                "Send files to this PC",
                "Copies files from the device into a folder here.",
                0,
            ),
            right(
                0x0002_0000,
                "Copy here, paste on the device",
                "Text you copy on this PC.",
                0,
            ),
            right(
                0x0001_0000,
                "Copy on the device, paste here",
                "Text you copy on the device.",
                0,
            ),
        ],
    },
    Group {
        name: "Control",
        rights: &[
            right(0x0000_0800, "Mouse", "", 0),
            right(0x0000_1000, "Keyboard", "", 0),
            right(0x0000_0200, "Touch", "", 0),
            right(0x0000_0400, "Pen", "", 0),
            right(0x0000_0100, "Controller", "", 0),
            right(
                0x0010_0000,
                "Run your commands",
                "The ones for your devices in Settings.",
                0,
            ),
            right(
                USB,
                "Plug its USB devices into this PC",
                "It can then act as any USB device here, even a keyboard. Only for devices you trust.",
                0,
            ),
        ],
    },
    Group {
        name: "Stream",
        rights: &[
            right(LAUNCH, "Start and stop apps", "", 0),
            right(
                VIEW,
                "Watch the stream",
                "Always on when it can start apps.",
                LAUNCH,
            ),
            right(
                LIST,
                "See the list of apps",
                "Always on when it can watch or start apps.",
                VIEW | LAUNCH,
            ),
        ],
    },
];

pub const FILES: u32 = 0x000C_0000;

impl Right {
    pub fn is_implied(&self, perm: u32) -> bool {
        perm & self.implied_by != 0
    }

    pub fn hint(&self, perm: u32) -> &'static str {
        if self.implied_by == 0 || self.is_implied(perm) {
            self.note
        } else {
            ""
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub enum UsbDriver {
    #[default]
    Unknown,
    Ready,
    Missing,
    Broken,
}

impl UsbDriver {
    pub const PAGE: &str = "https://github.com/vadimgrn/usbip-win2/releases/latest";

    pub fn read(reply: &Value) -> Self {
        match reply.get("usb_driver").and_then(Value::as_str) {
            Some("ready") => Self::Ready,
            Some("missing") => Self::Missing,
            Some("broken") => Self::Broken,
            _ => Self::Unknown,
        }
    }

    pub fn problem(self) -> Option<&'static str> {
        match self {
            Self::Unknown | Self::Ready => None,
            Self::Missing => Some("USB devices need the free USB driver on this PC."),
            Self::Broken => Some("The USB driver on this PC is too old or not installed right."),
        }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Device {
    pub uuid: String,
    pub name: String,
    pub display_mode: String,
    pub perm: u32,
    pub connected: bool,
    pub legacy_ordering: bool,
    pub client_commands: bool,
    pub virtual_display: bool,
    pub on_connect: Vec<(String, bool)>,
    pub on_disconnect: Vec<(String, bool)>,
}

fn commands(entry: &Value, key: &str) -> Vec<(String, bool)> {
    entry
        .get(key)
        .and_then(Value::as_array)
        .map(|all| {
            all.iter()
                .map(|one| {
                    (
                        one.get("cmd")
                            .and_then(Value::as_str)
                            .unwrap_or_default()
                            .to_owned(),
                        flag(one.get("elevated"), false),
                    )
                })
                .collect()
        })
        .unwrap_or_default()
}

fn pack(commands: &[(String, bool)]) -> Value {
    Value::Array(
        commands
            .iter()
            .filter(|(command, _)| !command.trim().is_empty())
            .map(|(command, elevated)| json!({"cmd": command.trim(), "elevated": elevated}))
            .collect(),
    )
}

impl Device {
    pub fn read(entry: &Value) -> Option<Self> {
        let word = |key: &str| {
            entry
                .get(key)
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_owned()
        };
        let perm = match entry.get("perm")? {
            Value::Number(number) => number.as_u64().and_then(|perm| u32::try_from(perm).ok())?,
            Value::String(text) => text.parse().ok()?,
            _ => return None,
        };
        let uuid = word("uuid");
        if uuid.is_empty() {
            return None;
        }
        Some(Self {
            uuid,
            name: word("name"),
            display_mode: word("display_mode"),
            perm,
            connected: flag(entry.get("connected"), false),
            legacy_ordering: flag(entry.get("enable_legacy_ordering"), true),
            client_commands: flag(entry.get("allow_client_commands"), true),
            virtual_display: flag(entry.get("always_use_virtual_display"), false),
            on_connect: commands(entry, "do"),
            on_disconnect: commands(entry, "undo"),
        })
    }

    pub fn write(&self) -> Value {
        json!({
            "uuid": self.uuid,
            "name": self.name.trim(),
            "display_mode": self.display_mode.trim(),
            "allow_client_commands": self.client_commands,
            "enable_legacy_ordering": self.legacy_ordering,
            "always_use_virtual_display": self.virtual_display,
            "perm": self.perm & ALL,
            "do": pack(&self.on_connect),
            "undo": pack(&self.on_disconnect),
        })
    }

    pub fn title(&self) -> &str {
        if self.name.trim().is_empty() {
            "Unnamed device"
        } else {
            &self.name
        }
    }

    pub fn summary(&self) -> &'static str {
        let perm = self.perm & ALL;
        if perm == ALL {
            "Can do everything"
        } else if perm & (LIST | VIEW | LAUNCH) == 0 {
            "Blocked"
        } else if perm & (VIEW | LAUNCH) == 0 {
            "Can only see the list of apps"
        } else if perm & 0x1F00 == 0 {
            "Can only watch"
        } else if perm & FILES == FILES {
            "Can control and open files"
        } else {
            "Can control, but not open files"
        }
    }

    pub fn problem(&self) -> Option<&'static str> {
        let mode = self.display_mode.trim();
        if !mode.is_empty() && !crate::catalog::is_mode(mode, 3) {
            Some("Write the screen mode like 1920x1080x60.")
        } else {
            None
        }
    }
}
