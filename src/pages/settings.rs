use crate::app::{Act, App};
use crate::catalog::{self, Item, Kind};
use crate::config::{
    REMAP_FIELDS, Remap, line as as_line, read_remaps, read_steps, remap_list, truth, word, write_remaps,
    write_steps,
};
use crate::theme::*;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{Context, Ui, ViewportCommand};
use std::collections::BTreeMap;
use std::time::Duration;

const PAUSE: f64 = 0.4;

const RISKS: [(&str, &str, &str, &str); 3] = [
    (
        "mouse",
        "Turn off the mouse?",
        "This works right away. If you are using this PC from another device now, you can't turn the mouse on again from there.",
        "Turn off",
    ),
    (
        "keyboard",
        "Turn off the keyboard?",
        "This works right away. If you are using this PC from another device now, you can't type on it any more.",
        "Turn off",
    ),
    (
        "origin_web_ui_allowed",
        "Allow only the PC itself?",
        "You opened this app on another computer. It can't change these settings any more after this.",
        "Allow only the PC",
    ),
];

fn ready(app: &App) -> BTreeMap<String, String> {
    app.draft
        .iter()
        .filter(|(key, value)| catalog::find(key).is_none_or(|item| item.problem(value).is_none()))
        .map(|(key, value)| (key.clone(), value.clone()))
        .collect()
}

fn risky(app: &App, key: &str, value: &str) -> bool {
    match key {
        "mouse" | "keyboard" => {
            !truth(value, true) && app.devices.iter().any(|device| device.connected)
        }
        _ => value == "pc" && app.far(),
    }
}

pub fn keep(app: &mut App, ctx: &Context) {
    let (now, closing, away) = ctx.input(|input| {
        let window = input.viewport();
        (
            input.time,
            window.close_requested(),
            window.focused == Some(false),
        )
    });
    let changes = ready(app);
    let idle = changes.is_empty() || app.refused.as_ref() == Some(&changes);
    if closing && !app.leaving && !app.offline && !app.stopped && !idle {
        app.leaving = true;
        ctx.send_viewport_cmd(ViewportCommand::CancelClose);
    }
    if app.busy() || app.question.is_some() {
        return;
    }
    if idle || app.offline || app.stopped {
        app.hurry = false;
        if app.leaving {
            ctx.send_viewport_cmd(ViewportCommand::Close);
        }
        return;
    }
    if app.stirred.0 != app.draft {
        app.stirred = (app.draft.clone(), now);
    }
    if !app.hurry && !app.leaving {
        if ctx.text_edit_focused() && !away {
            return;
        }
        let left = PAUSE - (now - app.stirred.1);
        if left > 0.0 {
            ctx.request_repaint_after(Duration::from_secs_f64(left));
            return;
        }
    }
    let asks = RISKS.iter().find(|(key, ..)| {
        !app.sure.contains(key)
            && changes
                .get(*key)
                .is_some_and(|value| risky(app, key, value))
    });
    if let Some((key, title, text, yes)) = asks {
        app.confirm(*title, *text, yes, true, Act::Keep(key));
        return;
    }
    app.hurry = false;
    app.ask(Task::SaveConfig(changes));
}

pub fn sync(app: &mut App) {
    let App {
        lists,
        remaps,
        draft,
        config,
        ..
    } = app;
    let stored = |key: &str| {
        let item = catalog::find(key)?;
        let value = draft.get(key).cloned();
        Some((item, value.unwrap_or_else(|| config.value(item))))
    };
    lists.retain(|key, list| {
        stored(key).is_some_and(|(item, value)| {
            let (first, second) = fields(item);
            let read = |text: &str| {
                read_steps(serde_json::from_str(text).ok().as_ref(), first, second)
            };
            let named = item.kind == Kind::Commands;
            read(&as_line(&write_steps(list, first, second, named))) == read(&value)
        })
    });
    remaps.retain(|list, entries| {
        stored("dd_mode_remapping")
            .is_some_and(|(_, value)| filled(entries, list) == read_remaps(&value, list))
    });
}

pub fn waiting(app: &App) -> Option<String> {
    let mut names: Vec<String> = app
        .restart_needed()
        .into_iter()
        .map(|key| catalog::find(&key).map_or(key, |item| item.label.clone()))
        .collect();
    let more = names.len().saturating_sub(3);
    names.truncate(3);
    if more > 0 {
        names.push(format!("{more} more"));
    }
    let last = names.pop()?;
    let list = if names.is_empty() {
        last
    } else {
        format!("{} and {last}", names.join(", "))
    };
    Some(format!("Restart rzgs to use: {list}."))
}

pub fn port(app: &App) -> u16 {
    app.config
        .stored("port")
        .and_then(|port| port.trim().parse().ok())
        .unwrap_or(47989)
}

fn fields(item: &Item) -> (&'static str, &'static str) {
    if item.kind == Kind::Commands {
        ("name", "cmd")
    } else {
        ("do", "undo")
    }
}

fn shown(list: &str) -> &'static [usize] {
    match list {
        "resolution_only" => &[0, 2],
        "refresh_rate_only" => &[1, 3],
        _ => &[0, 1, 2, 3],
    }
}

fn filled(entries: &[Remap], list: &str) -> Vec<Remap> {
    entries
        .iter()
        .filter(|entry| shown(list).iter().any(|index| !entry[*index].trim().is_empty()))
        .cloned()
        .collect()
}

fn current(app: &App, item: &Item) -> String {
    app.draft
        .get(&item.key)
        .cloned()
        .unwrap_or_else(|| app.config.value(item))
}

fn put(app: &mut App, item: &Item, value: String) {
    let was = app.config.value(item);
    let blank = value.trim().is_empty() && was == item.default && item.kind != Kind::Text;
    if value == was || (blank && item.kind != Kind::Number) {
        app.draft.remove(&item.key);
    } else {
        app.draft.insert(item.key.clone(), value);
    }
}

fn visible(app: &App, item: &Item) -> bool {
    item.when.iter().all(|(key, wanted)| {
        let Some(other) = catalog::find(key) else {
            return true;
        };
        let value = current(app, other);
        match wanted.strip_prefix('!') {
            Some(unwanted) => value != unwanted,
            None => value == *wanted,
        }
    })
}

pub fn show(app: &mut App, ui: &mut Ui) {
    title_text(ui, "Settings");
    ui.add_space(4.0);
    let width = ui.available_width();
    field(ui, &mut app.search, "Search settings", "Search settings", width);
    let platform = app.config.platform.clone();
    let words: Vec<String> = app
        .search
        .split_whitespace()
        .map(str::to_lowercase)
        .collect();
    if !words.is_empty() {
        let mut any = false;
        for section in catalog::sections(&platform) {
            let found: Vec<&Item> = catalog::items(section, &platform)
                .filter(|item| item.matches(&words) && visible(app, item))
                .collect();
            if found.is_empty() {
                continue;
            }
            any = true;
            super::group(
                ui,
                &if section.name == section.tab {
                    section.tab.clone()
                } else {
                    format!("{}: {}", section.tab, section.name)
                },
            );
            rows(app, ui, &found, &platform);
        }
        if !any {
            ui.add_space(12.0);
            note(ui, "No setting matches.");
        }
        return;
    }
    ui.add_space(4.0);
    let sections: Vec<&catalog::Section> = catalog::sections(&platform).collect();
    ui.horizontal_wrapped(|ui| {
        ui.spacing_mut().item_spacing = eframe::egui::vec2(2.0, 4.0);
        let mut last = "";
        for section in &sections {
            if section.tab == last {
                continue;
            }
            last = &section.tab;
            if tab(ui, &section.tab, app.tab == section.tab) {
                app.tab = section.tab.clone();
                app.more = false;
            }
        }
    });
    ui.add_space(8.0);
    let mut hidden = false;
    let mut first = true;
    let here = app.tab.clone();
    for section in sections.iter().filter(|section| section.tab == here) {
        let mut shown = Vec::new();
        for item in catalog::items(section, &platform).filter(|item| visible(app, item)) {
            if item.rare && !changed(app, item) {
                hidden = true;
                if !app.more {
                    continue;
                }
            }
            shown.push(item);
        }
        if shown.is_empty() {
            continue;
        }
        if section.name != section.tab {
            if first {
                heading_text(ui, &section.name);
            } else {
                super::group(ui, &section.name);
            }
        }
        first = false;
        rows(app, ui, &shown, &platform);
    }
    if hidden {
        ui.add_space(12.0);
        let text = if app.more { "Fewer options" } else { "More options" };
        if button(ui, text, Tone::Quiet).clicked() {
            app.more = !app.more;
        }
    }
}

fn changed(app: &App, item: &Item) -> bool {
    app.draft.contains_key(&item.key) || app.config.value(item) != item.default
}

fn rows(app: &mut App, ui: &mut Ui, items: &[&'static Item], platform: &str) {
    for (index, item) in items.iter().enumerate() {
        if index > 0 {
            line(ui);
        }
        ui.push_id(&item.key, |ui| one(app, ui, item, platform));
    }
}

fn one(app: &mut App, ui: &mut Ui, item: &'static Item, platform: &str) {
    let value = current(app, item);
    let windows = app.is_windows();
    match item.kind {
        Kind::Toggle => {
            let mut on = truth(&value, item.default == "enabled");
            if row(ui, &item.label, &item.desc, 44.0, |ui| {
                toggle(ui, &mut on, &item.label).changed()
            }) {
                put(app, item, word(on).into());
            }
        }
        Kind::Choice => {
            let choices: Vec<(String, String)> = item
                .choices(platform)
                .map(|choice| (choice.value.clone(), choice.label.clone()))
                .collect();
            let mut chosen = value;
            let room = super::wide(ui).min(260.0);
            if row(ui, &item.label, &item.desc, room, |ui| {
                pick(ui, &item.label, &mut chosen, &choices, room)
            }) {
                put(app, item, chosen);
            }
        }
        Kind::Number | Kind::Text => {
            let mut text = value;
            let room = if item.kind == Kind::Number {
                110.0
            } else {
                super::wide(ui)
            };
            let hint = if item.kind == Kind::Number {
                &item.default
            } else {
                &item.hint
            };
            let changed = row(ui, &item.label, &item.desc, room, |ui| {
                field(ui, &mut text, &item.label, hint, room).changed()
            });
            if changed {
                put(app, item, text.clone());
            }
            if let Some(trouble) = item.problem(&text) {
                warn(ui, &trouble);
            }
        }
        Kind::Steps | Kind::Commands => {
            let named = item.kind == Kind::Commands;
            let keys = fields(item);
            let labels = match item.key.as_str() {
                "server_cmd" => ("Name", "Command"),
                "global_state_cmd" => ("On joining", "On leaving"),
                _ => ("Before", "After"),
            };
            row(ui, &item.label, &item.desc, 0.0, |_| {});
            let read = |text: &str| {
                read_steps(
                    serde_json::from_str(text).ok().as_ref(),
                    keys.0,
                    keys.1,
                )
            };
            let mut list = app
                .lists
                .get(&item.key)
                .cloned()
                .unwrap_or_else(|| read(&value));
            if super::steps(ui, &item.label, &mut list, labels, windows) {
                let text = as_line(&write_steps(&list, keys.0, keys.1, named));
                let was = app.config.value(item);
                if read(&text) == read(&was) {
                    app.draft.remove(&item.key);
                } else {
                    app.draft.insert(item.key.clone(), text);
                }
                app.lists.insert(item.key.clone(), list);
            }
        }
        Kind::Remap => remap(app, ui, item, &value),
    }
}

fn remap(app: &mut App, ui: &mut Ui, item: &'static Item, value: &str) {
    let look = |app: &App, key: &str| catalog::find(key).map(|other| current(app, other));
    let resolution = look(app, "dd_resolution_option").unwrap_or_default();
    let refresh = look(app, "dd_refresh_rate_option").unwrap_or_default();
    let Some(list) = remap_list(&resolution, &refresh) else {
        return;
    };
    row(ui, &item.label, &item.desc, 0.0, |_| {});
    let mut entries: Vec<Remap> = app
        .remaps
        .get(list)
        .cloned()
        .unwrap_or_else(|| read_remaps(value, list));
    let before = entries.clone();
    let shown = shown(list);
    let hints = ["1920x1080", "60", "2560x1440", "120"];
    let names = ["Asked size", "Asked rate", "Used size", "Used rate"];
    let mut gone = None;
    for (row, entry) in entries.iter_mut().enumerate() {
        ui.push_id((list, row), |ui| {
            ui.horizontal(|ui| {
                let width =
                    ((ui.available_width() - 90.0) / shown.len() as f32 - 10.0).clamp(70.0, 180.0);
                for index in shown {
                    let name = format!("{} {}", names[*index], row + 1);
                    field(ui, &mut entry[*index], &name, hints[*index], width)
                        .on_hover_text(names[*index]);
                }
                if button(ui, "Remove", Tone::Bare).clicked() {
                    gone = Some(row);
                }
            });
        });
    }
    if let Some(index) = gone {
        entries.remove(index);
    }
    if !entries.is_empty() {
        note(
            ui,
            "First what the device asks for, then what the screen uses.",
        );
    }
    ui.push_id("remap add", |ui| {
        if button(ui, "Add a swap", Tone::Quiet).clicked() {
            entries.push(<[String; REMAP_FIELDS.len()]>::default());
        }
    });
    ui.add_space(PAD.y / 4.0);
    if entries != before {
        put(app, item, write_remaps(value, list, &filled(&entries, list)));
        app.remaps.insert(list.into(), entries);
    }
}
