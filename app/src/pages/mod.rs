pub mod account;
pub mod apps;
pub mod devices;
pub mod home;
pub mod log;
pub mod settings;

use crate::app::{Act, App, Page};
use crate::config::Step;
use crate::theme::*;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{Align, Layout, Ui};

pub fn show(app: &mut App, ui: &mut Ui) {
    match app.page {
        Page::Home => home::show(app, ui),
        Page::Devices => devices::list(app, ui),
        Page::Pair => devices::pair(app, ui),
        Page::Device => devices::one(app, ui),
        Page::Apps => apps::list(app, ui),
        Page::Program => apps::one(app, ui),
        Page::Settings => settings::show(app, ui),
        Page::Log => log::show(app, ui),
        Page::Account => account::show(app, ui),
    }
}

fn problem(app: &App) -> Option<String> {
    match app.page {
        Page::Device => app.device.as_ref()?.0.problem().map(str::to_owned),
        Page::Program => app.program.as_ref()?.0.problem().map(str::to_owned),
        _ => None,
    }
}

pub fn restart(app: &mut App) {
    let port = app
        .restart_needed()
        .iter()
        .any(|key| key == "port")
        .then(|| settings::port(app).saturating_add(1));
    let task = Task::Restart(port);
    if app.devices.iter().any(|device| device.connected) || !app.library.running.is_empty() {
        app.confirm(
            "Restart rzgs?",
            "The stream stops, and comes back in a few seconds.",
            "Restart",
            false,
            Act::Run(task),
        );
    } else {
        app.ask(task);
    }
}

pub fn save(app: &mut App) {
    if app.busy() || problem(app).is_some() {
        return;
    }
    match app.page {
        Page::Device if app.unsaved() => {
            if let Some((device, _)) = &app.device {
                app.ask(Task::SaveDevice(device.clone()));
            }
        }
        Page::Program if app.unsaved() => {
            if let Some((program, _)) = &app.program {
                let task = Task::SaveProgram(program.clone());
                stop_first(app, "Save this app?", "Save", task);
            }
        }
        Page::Apps => {
            if let Some(order) = &app.order {
                let order = order
                    .iter()
                    .map(|program| program.uuid().to_owned())
                    .collect();
                stop_first(app, "Save the order?", "Save", Task::Reorder(order));
            }
        }
        _ => {}
    }
}

fn stop_first(app: &mut App, title: &str, yes: &'static str, task: Task) {
    match app.running().map(|program| program.title().to_owned()) {
        Some(name) => app.confirm(
            title,
            format!("rzgs stops {name}, which is running now, when the list of apps changes."),
            yes,
            false,
            Act::Run(task),
        ),
        None => app.ask(task),
    }
}

pub fn save_bar(app: &mut App, ui: &mut Ui) {
    let trouble = problem(app);
    ui.horizontal_centered(|ui| {
        match &trouble {
            Some(text) => warn(ui, text),
            None => note(ui, "Not saved yet"),
        }
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            let ready = trouble.is_none() && !app.busy();
            ui.add_enabled_ui(ready, |ui| {
                if button(ui, "Save", Tone::Main).clicked() {
                    save(app);
                }
            });
            if button(ui, "Undo", Tone::Bare).clicked() {
                undo(app);
            }
        });
    });
}

fn undo(app: &mut App) {
    match app.page {
        Page::Device => {
            if let Some((now, was)) = &mut app.device {
                *now = was.clone();
            }
        }
        Page::Program => {
            if let Some((now, was)) = &mut app.program {
                *now = was.clone();
            }
        }
        _ => app.order = None,
    }
}

pub fn group(ui: &mut Ui, name: &str) {
    ui.add_space(20.0);
    heading_text(ui, name);
    ui.add_space(2.0);
}

pub fn steps(
    ui: &mut Ui,
    name: &str,
    list: &mut Vec<Step>,
    labels: (&str, &str),
    windows: bool,
) -> bool {
    let before = list.clone();
    let mut gone = None;
    for (index, step) in list.iter_mut().enumerate() {
        ui.push_id((name, index), |ui| {
            ui.horizontal(|ui| {
                let spare = if windows { 208.0 } else { 100.0 };
                let width = ((ui.available_width() - spare) / 2.0).max(90.0);
                let count = index + 1;
                field(
                    ui,
                    &mut step.first,
                    &format!("{name} {count} {}", labels.0),
                    labels.0,
                    width,
                );
                field(
                    ui,
                    &mut step.second,
                    &format!("{name} {count} {}", labels.1),
                    labels.1,
                    width,
                );
                if windows {
                    toggle(
                        ui,
                        &mut step.elevated,
                        &format!("{name} {count} as administrator"),
                    )
                    .on_hover_text("Run as administrator");
                    note(ui, "Admin");
                }
                if button(ui, "Remove", Tone::Bare).clicked() {
                    gone = Some(index);
                }
            });
        });
    }
    if let Some(index) = gone {
        list.remove(index);
    }
    ui.push_id((name, "add"), |ui| {
        if button(ui, "Add a command", Tone::Quiet).clicked() {
            list.push(Step::default());
        }
    });
    ui.add_space(6.0);
    *list != before
}

pub fn singles(
    ui: &mut Ui,
    name: &str,
    list: &mut Vec<(String, bool)>,
    windows: bool,
) {
    let mut gone = None;
    for (index, (command, elevated)) in list.iter_mut().enumerate() {
        ui.push_id((name, index), |ui| {
            ui.horizontal(|ui| {
                let spare = if windows { 200.0 } else { 92.0 };
                let width = (ui.available_width() - spare).max(120.0);
                let label = format!("{name} {}", index + 1);
                field(ui, command, &label, "Command", width);
                if windows {
                    toggle(ui, elevated, &format!("{label} as administrator"))
                        .on_hover_text("Run as administrator");
                    note(ui, "Admin");
                }
                if button(ui, "Remove", Tone::Bare).clicked() {
                    gone = Some(index);
                }
            });
        });
    }
    if let Some(index) = gone {
        list.remove(index);
    }
    ui.push_id((name, "add"), |ui| {
        if button(ui, "Add a command", Tone::Quiet).clicked() {
            list.push((String::new(), false));
        }
    });
    ui.add_space(6.0);
}

pub fn wide(ui: &mut Ui) -> f32 {
    (ui.available_width() * 0.5).clamp(180.0, 340.0)
}

pub fn gap(ui: &mut Ui) {
    ui.add_space(PAD.y / 2.0);
}
