use serde::Deserialize;
use std::sync::LazyLock;

#[derive(Deserialize, Debug, Clone, Copy, PartialEq)]
#[serde(rename_all = "lowercase")]
pub enum Kind {
    Toggle,
    Choice,
    Number,
    Text,
    Steps,
    Commands,
    Remap,
}

#[derive(Deserialize, Debug)]
pub struct Choice {
    pub value: String,
    pub label: String,
    #[serde(default)]
    on: Vec<String>,
}

#[derive(Deserialize, Debug)]
pub struct Item {
    pub key: String,
    pub label: String,
    #[serde(default)]
    pub desc: String,
    #[serde(default)]
    pub more: String,
    pub kind: Kind,
    pub default: String,
    #[serde(default)]
    choices: Vec<Choice>,
    pub min: Option<f64>,
    pub max: Option<f64>,
    #[serde(default)]
    pub whole: bool,
    #[serde(default)]
    pub hint: String,
    #[serde(default)]
    pub when: Vec<(String, String)>,
    #[serde(default)]
    pub rare: bool,
    #[serde(default)]
    on: Vec<String>,
}

#[derive(Deserialize, Debug)]
pub struct Section {
    pub id: String,
    pub tab: String,
    pub name: String,
    pub items: Vec<Item>,
    #[serde(default)]
    on: Vec<String>,
}

fn fits(on: &[String], platform: &str) -> bool {
    on.is_empty() || on.iter().any(|name| name == platform)
}

impl Item {
    pub fn choices<'a>(&'a self, platform: &'a str) -> impl Iterator<Item = &'a Choice> {
        self.choices
            .iter()
            .filter(move |choice| fits(&choice.on, platform))
    }

    pub fn matches(&self, words: &[String]) -> bool {
        let text = format!(
            "{} {} {} {}",
            self.label, self.desc, self.more, self.key
        )
        .to_lowercase();
        words.iter().all(|word| text.contains(word.as_str()))
    }

    pub fn problem(&self, value: &str) -> Option<String> {
        let value = value.trim();
        if value.is_empty() {
            return None;
        }
        if self.kind == Kind::Number {
            let number = if self.whole {
                value.parse::<i64>().ok().map(|number| number as f64)
            } else {
                value.parse::<f64>().ok().filter(|number| number.is_finite())
            };
            let Some(number) = number else {
                return Some(if self.whole {
                    "Use a whole number.".into()
                } else {
                    "Use a number.".into()
                });
            };
            if let Some(min) = self.min.filter(|min| number < *min) {
                return Some(format!("The lowest is {min}."));
            }
            if let Some(max) = self.max.filter(|max| number > *max) {
                return Some(format!("The highest is {max}."));
            }
        }
        if value.contains(['\n', '\r']) {
            return Some("Use one line.".into());
        }
        if value.contains('#') {
            return Some("rzgs cannot store the # sign here.".into());
        }
        match self.key.as_str() {
            "fallback_mode" if !is_mode(value, 3) => Some("Write it like 1920x1080x60.".into()),
            "dd_manual_resolution" if !is_mode(value, 2) => {
                Some("Write it like 2560x1440.".into())
            }
            "dd_manual_refresh_rate" if value.parse::<f64>().is_err() => {
                Some("Write it like 59.95.".into())
            }
            _ => None,
        }
    }
}

pub fn is_mode(value: &str, parts: usize) -> bool {
    let pieces: Vec<&str> = value.split('x').collect();
    pieces.len() == parts
        && pieces.iter().enumerate().all(|(index, piece)| {
            let digits = |text: &str| !text.is_empty() && text.bytes().all(|b| b.is_ascii_digit());
            match piece.split_once('.') {
                Some((whole, part)) if index == 2 => digits(whole) && digits(part),
                _ => digits(piece),
            }
        })
}

static SECTIONS: LazyLock<Vec<Section>> = LazyLock::new(|| {
    serde_json::from_str(include_str!("../assets/settings.json")).expect("settings.json")
});

pub fn sections(platform: &str) -> impl Iterator<Item = &'static Section> {
    SECTIONS
        .iter()
        .filter(move |section| fits(&section.on, platform))
}

pub fn items<'a>(
    section: &'static Section,
    platform: &'a str,
) -> impl Iterator<Item = &'static Item> + 'a {
    section
        .items
        .iter()
        .filter(move |item| fits(&item.on, platform))
}

pub fn find(key: &str) -> Option<&'static Item> {
    SECTIONS
        .iter()
        .flat_map(|section| &section.items)
        .find(|item| item.key == key)
}
