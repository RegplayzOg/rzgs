use crate::catalog::{self, Item, Kind};
use serde_json::{Map, Value, json};
use std::collections::BTreeMap;

const REPORTED: [&str; 5] = [
    "status",
    "platform",
    "version",
    "vdisplayStatus",
    "restart_needed",
];

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Applied {
    pub live: Vec<String>,
    pub next: Vec<String>,
    pub restart: Vec<String>,
}

impl Applied {
    pub fn read(reply: &Value) -> Option<Self> {
        Some(Self {
            live: names(reply.get("live"))?,
            next: names(reply.get("next"))?,
            restart: names(reply.get("restart"))?,
        })
    }
}

fn names(list: Option<&Value>) -> Option<Vec<String>> {
    Some(
        list?
            .as_array()?
            .iter()
            .filter_map(Value::as_str)
            .map(str::to_owned)
            .collect(),
    )
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Config {
    pub platform: String,
    pub version: String,
    pub virtual_display: Option<i64>,
    pub restart_needed: Option<Vec<String>>,
    stored: BTreeMap<String, String>,
}

impl Config {
    pub fn read(reply: &Value) -> Option<Self> {
        let all = reply.as_object()?;
        if all.get("status")?.as_bool() != Some(true) {
            return None;
        }
        let word = |key: &str| {
            all.get(key)
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_owned()
        };
        Some(Self {
            platform: word("platform"),
            version: word("version"),
            virtual_display: all.get("vdisplayStatus").and_then(Value::as_i64),
            restart_needed: names(all.get("restart_needed")),
            stored: all
                .iter()
                .filter(|(key, _)| !REPORTED.contains(&key.as_str()))
                .map(|(key, value)| {
                    let text = match value {
                        Value::String(text) => text.clone(),
                        other => other.to_string(),
                    };
                    (key.clone(), text)
                })
                .collect(),
        })
    }

    pub fn stored(&self, key: &str) -> Option<&str> {
        self.stored.get(key).map(String::as_str)
    }

    pub fn value(&self, item: &Item) -> String {
        match (self.stored(&item.key), item.kind) {
            (None, _) => item.default.clone(),
            (Some(text), Kind::Toggle) => word(truth(text, item.default == "enabled")).into(),
            (Some(text), _) => text.to_owned(),
        }
    }

    pub fn with(&self, changes: &BTreeMap<String, String>) -> Value {
        let mut out = self.stored.clone();
        for (key, value) in changes {
            let value = value.trim();
            let default = catalog::find(key).map(|item| item.default.as_str());
            if value.is_empty() || default == Some(value) {
                out.remove(key);
            } else {
                out.insert(key.clone(), value.to_owned());
            }
        }
        Value::Object(
            out.into_iter()
                .map(|(key, value)| (key, Value::String(value)))
                .collect(),
        )
    }
}

pub fn truth(text: &str, fallback: bool) -> bool {
    match text.trim().to_ascii_lowercase().as_str() {
        "enabled" | "enable" | "true" | "yes" | "on" | "1" => true,
        "disabled" | "disable" | "false" | "no" | "off" | "0" => false,
        _ => fallback,
    }
}

pub fn word(on: bool) -> &'static str {
    if on { "enabled" } else { "disabled" }
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Step {
    pub first: String,
    pub second: String,
    pub elevated: bool,
}

pub fn flag(value: Option<&Value>, fallback: bool) -> bool {
    match value {
        Some(Value::Bool(on)) => *on,
        Some(Value::String(text)) => truth(text, fallback),
        Some(Value::Number(number)) => number.as_f64() != Some(0.0),
        _ => fallback,
    }
}

fn text(entry: &Value, key: &str) -> String {
    entry
        .get(key)
        .and_then(Value::as_str)
        .unwrap_or_default()
        .to_owned()
}

pub fn read_steps(list: Option<&Value>, first: &str, second: &str) -> Vec<Step> {
    list.and_then(Value::as_array)
        .map(|entries| {
            entries
                .iter()
                .map(|entry| Step {
                    first: text(entry, first),
                    second: text(entry, second),
                    elevated: flag(entry.get("elevated"), false),
                })
                .collect()
        })
        .unwrap_or_default()
}

pub fn write_steps(steps: &[Step], first: &str, second: &str, both: bool) -> Value {
    Value::Array(
        steps
            .iter()
            .filter(|step| {
                let (one, two) = (!step.first.trim().is_empty(), !step.second.trim().is_empty());
                if both { one && two } else { one || two }
            })
            .map(|step| {
                let mut entry = Map::new();
                entry.insert(first.into(), json!(step.first.trim()));
                entry.insert(second.into(), json!(step.second.trim()));
                entry.insert("elevated".into(), json!(step.elevated));
                Value::Object(entry)
            })
            .collect(),
    )
}

pub fn line(value: &Value) -> String {
    let plain = value.to_string();
    let mut out = String::with_capacity(plain.len());
    let (mut inside, mut escaped) = (false, false);
    for letter in plain.chars() {
        if inside && !escaped && matches!(letter, '#' | '[' | ']') {
            out.push_str(&format!("\\u{:04x}", letter as u32));
            continue;
        }
        if letter == '"' && !escaped {
            inside = !inside;
        }
        escaped = inside && letter == '\\' && !escaped;
        out.push(letter);
    }
    out
}

pub const REMAP_FIELDS: [&str; 4] = [
    "requested_resolution",
    "requested_fps",
    "final_resolution",
    "final_refresh_rate",
];

pub type Remap = [String; 4];

pub fn remap_list(resolution: &str, refresh: &str) -> Option<&'static str> {
    match (resolution == "auto", refresh == "auto") {
        (true, true) => Some("mixed"),
        (true, false) => Some("resolution_only"),
        (false, true) => Some("refresh_rate_only"),
        (false, false) => None,
    }
}

pub fn read_remaps(stored: &str, list: &str) -> Vec<Remap> {
    let all: Value = serde_json::from_str(stored).unwrap_or(Value::Null);
    all.get(list)
        .and_then(Value::as_array)
        .map(|entries| {
            entries
                .iter()
                .map(|entry| REMAP_FIELDS.map(|field| text(entry, field)))
                .collect()
        })
        .unwrap_or_default()
}

pub fn write_remaps(stored: &str, list: &str, entries: &[Remap]) -> String {
    let mut all = match serde_json::from_str(stored) {
        Ok(Value::Object(all)) => all,
        _ => Map::new(),
    };
    for name in ["mixed", "resolution_only", "refresh_rate_only"] {
        all.entry(name).or_insert_with(|| json!([]));
    }
    let used: &[usize] = match list {
        "resolution_only" => &[0, 2],
        "refresh_rate_only" => &[1, 3],
        _ => &[0, 1, 2, 3],
    };
    let entries = entries
        .iter()
        .map(|entry| {
            Value::Object(
                used.iter()
                    .map(|index| (REMAP_FIELDS[*index].to_owned(), json!(entry[*index].trim())))
                    .collect(),
            )
        })
        .collect();
    all.insert(list.into(), Value::Array(entries));
    let empty = all
        .values()
        .all(|value| value.as_array().is_some_and(Vec::is_empty));
    if empty {
        String::new()
    } else {
        line(&Value::Object(all))
    }
}
