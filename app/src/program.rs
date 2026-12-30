use crate::config::{Step, flag, read_steps, write_steps};
use serde_json::{Map, Value, json};

#[derive(Clone, Debug, PartialEq)]
pub struct Program {
    raw: Map<String, Value>,
    pub name: String,
    pub image: String,
    pub gamepad: String,
    pub command: String,
    pub elevated: bool,
    pub background: Vec<String>,
    pub client_commands: bool,
    pub shared_steps: bool,
    pub steps: Vec<Step>,
    pub shared_state_steps: bool,
    pub state_steps: Vec<Step>,
    pub folder: String,
    pub output: String,
    pub auto_detach: bool,
    pub wait_all: bool,
    pub end_on_pause: bool,
    pub exit_timeout: String,
    pub virtual_display: bool,
    pub own_identity: bool,
    pub identity_per_client: bool,
    pub scale: u32,
}

fn number(value: Option<&Value>, fallback: i64) -> i64 {
    match value {
        Some(Value::Number(number)) => number.as_i64().unwrap_or(fallback),
        Some(Value::String(text)) => text.trim().parse().unwrap_or(fallback),
        _ => fallback,
    }
}

impl Program {
    pub fn new() -> Self {
        Self::from(Map::new())
    }

    fn from(raw: Map<String, Value>) -> Self {
        let word = |key: &str| match raw.get(key) {
            Some(Value::String(text)) => text.clone(),
            _ => String::new(),
        };
        let on = |key: &str, fallback: bool| flag(raw.get(key), fallback);
        Self {
            name: word("name"),
            image: word("image-path"),
            gamepad: word("gamepad"),
            command: word("cmd"),
            elevated: on("elevated", false),
            background: raw
                .get("detached")
                .and_then(Value::as_array)
                .map(|all| {
                    all.iter()
                        .filter_map(Value::as_str)
                        .map(str::to_owned)
                        .collect()
                })
                .unwrap_or_default(),
            client_commands: on("allow-client-commands", true),
            shared_steps: !on("exclude-global-prep-cmd", false),
            steps: read_steps(raw.get("prep-cmd"), "do", "undo"),
            shared_state_steps: !on("exclude-global-state-cmd", false),
            state_steps: read_steps(raw.get("state-cmd"), "do", "undo"),
            folder: word("working-dir"),
            output: word("output"),
            auto_detach: on("auto-detach", true),
            wait_all: on("wait-all", true),
            end_on_pause: on("terminate-on-pause", false),
            exit_timeout: number(raw.get("exit-timeout"), 5).to_string(),
            virtual_display: on("virtual-display", false),
            own_identity: on("use-app-identity", false),
            identity_per_client: on("per-client-app-identity", false),
            scale: number(raw.get("scale-factor"), 100).clamp(20, 200) as u32,
            raw,
        }
    }

    pub fn read(entry: &Value) -> Option<Self> {
        let raw = entry.as_object()?.clone();
        raw.get("uuid")?.as_str().filter(|uuid| !uuid.is_empty())?;
        Some(Self::from(raw))
    }

    pub fn uuid(&self) -> &str {
        self.raw
            .get("uuid")
            .and_then(Value::as_str)
            .unwrap_or_default()
    }

    pub fn is_new(&self) -> bool {
        self.uuid().is_empty()
    }

    pub fn title(&self) -> &str {
        if self.name.trim().is_empty() {
            "Unnamed app"
        } else {
            &self.name
        }
    }

    pub fn problem(&self) -> Option<&'static str> {
        if self.name.trim().is_empty() {
            Some("Give the app a name.")
        } else if self.exit_timeout.trim().parse::<i32>().is_err() {
            Some("Closing time must be a whole number.")
        } else {
            None
        }
    }

    pub fn write(&self) -> Value {
        let mut out = self.raw.clone();
        out.remove("id");
        out.remove("launching");
        out.remove("dragover");
        let mut text = |key: &str, value: String| {
            if !value.is_empty() || out.contains_key(key) || !self.is_new() {
                out.insert(key.to_owned(), Value::String(value));
            }
        };
        text("name", self.name.trim().to_owned());
        text("image-path", self.image.trim().replace('"', ""));
        text("gamepad", self.gamepad.clone());
        text("cmd", self.command.trim().to_owned());
        text("working-dir", self.folder.trim().to_owned());
        text("output", self.output.trim().to_owned());
        for (key, value) in [
            ("elevated", self.elevated),
            ("allow-client-commands", self.client_commands),
            ("exclude-global-prep-cmd", !self.shared_steps),
            ("exclude-global-state-cmd", !self.shared_state_steps),
            ("auto-detach", self.auto_detach),
            ("wait-all", self.wait_all),
            ("terminate-on-pause", self.end_on_pause),
            ("virtual-display", self.virtual_display),
            ("use-app-identity", self.own_identity),
            ("per-client-app-identity", self.identity_per_client),
        ] {
            out.insert(key.into(), json!(value));
        }
        let timeout: i32 = self.exit_timeout.trim().parse().unwrap_or(5);
        out.insert("exit-timeout".into(), json!(timeout));
        out.insert("scale-factor".into(), json!(self.scale));
        out.insert(
            "detached".into(),
            json!(
                self.background
                    .iter()
                    .map(|command| command.trim())
                    .filter(|command| !command.is_empty())
                    .collect::<Vec<_>>()
            ),
        );
        out.insert(
            "prep-cmd".into(),
            write_steps(&self.steps, "do", "undo", false),
        );
        out.insert(
            "state-cmd".into(),
            write_steps(&self.state_steps, "do", "undo", false),
        );
        Value::Object(out)
    }

    pub fn shortcut(&self, host_name: &str, host_uuid: &str) -> String {
        format!(
            "# Artemis app entry\n# Exported by rzgs\n# https://github.com/ClassicOldSong/Apollo\n\n[host_uuid] {host_uuid}\n[host_name] {host_name}\n[app_uuid] {}\n[app_name] {}\n",
            self.uuid(),
            self.name
        )
    }
}

impl Default for Program {
    fn default() -> Self {
        Self::new()
    }
}
