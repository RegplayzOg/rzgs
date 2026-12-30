use crate::app::{Act, App, Page};
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::Ui;

pub fn fatal(log: &str) -> Vec<String> {
    let mut found: Vec<String> = Vec::new();
    for line in log.lines() {
        if let Some((_, text)) = line.split_once("]: Fatal: ") {
            let text = text.trim().to_owned();
            if !text.is_empty() && !found.contains(&text) {
                found.push(text);
            }
        }
    }
    found.truncate(5);
    found
}

fn screen_driver(state: i64) -> Option<&'static str> {
    match state {
        0 => None,
        -2 => Some("The driver is too old for this rzgs. Install the newer one."),
        -3 => Some("The driver stopped answering. Restart the PC."),
        -1 => Some("The driver did not start. Virtual screens will not work."),
        _ => Some("The driver's state is unknown."),
    }
}

pub fn show(app: &mut App, ui: &mut Ui) {
    let connected: Vec<(String, String)> = app
        .devices
        .iter()
        .filter(|device| device.connected)
        .map(|device| (device.uuid.clone(), device.title().to_owned()))
        .collect();
    let title = match connected.as_slice() {
        [] => "Nobody is connected".to_owned(),
        [(_, name)] => format!("{name} is connected"),
        many => format!("{} devices are connected", many.len()),
    };
    title_text(ui, &title);
    let running = app.running().map(|program| program.title().to_owned());
    match &running {
        Some(name) => note(ui, &format!("{name} is running.")),
        None => note(ui, "Nothing is running."),
    }
    ui.add_space(12.0);
    let free = !app.busy() && !app.offline;
    for (uuid, name) in &connected {
        row(ui, name, "Connected", 120.0, |ui| {
            ui.add_enabled_ui(free, |ui| {
                if button(ui, "Disconnect", Tone::Quiet).clicked() {
                    app.ask(Task::Disconnect(uuid.clone()));
                }
            });
        });
        line(ui);
    }
    if let Some(name) = &running {
        row(
            ui,
            name,
            "The app keeps running when you disconnect.",
            120.0,
            |ui| {
                ui.add_enabled_ui(free, |ui| {
                    if button(ui, "Stop", Tone::Quiet).clicked() {
                        app.confirm(
                            format!("Stop {name}?"),
                            "Anything not saved in it is lost, and the stream ends.",
                            "Stop",
                            true,
                            Act::Run(Task::CloseApp),
                        );
                    }
                });
            },
        );
        line(ui);
    }
    row(
        ui,
        "Pair a phone or computer",
        "Lets a new device connect to this PC.",
        120.0,
        |ui| {
            if button(ui, "Pair", Tone::Main).clicked() {
                app.go(Page::Pair);
            }
        },
    );

    let trouble = fatal(&app.log);
    let driver = app.config.virtual_display.and_then(screen_driver);
    if !trouble.is_empty() || driver.is_some() {
        super::group(ui, "Problems");
        if let Some(text) = driver {
            row(ui, "Virtual screen", text, 0.0, |_| {});
        }
        for text in &trouble {
            warn(ui, text);
        }
        if !trouble.is_empty() && button(ui, "Open the log", Tone::Quiet).clicked() {
            app.go(Page::Log);
        }
    }

    super::group(ui, "This PC");
    row(
        ui,
        "Restart rzgs",
        "Helps when something is stuck. A running stream stops for a few seconds.",
        120.0,
        |ui| {
            ui.add_enabled_ui(free, |ui| {
                if button(ui, "Restart", Tone::Quiet).clicked() {
                    super::restart(app);
                }
            });
        },
    );
    line(ui);
    if app.is_windows() {
        row(
            ui,
            "Reset the screens",
            "Use this if your screens stay wrong after a stream.",
            120.0,
            |ui| {
                ui.add_enabled_ui(free, |ui| {
                    if button(ui, "Reset", Tone::Quiet).clicked() {
                        app.confirm(
                            "Reset the screens?",
                            "rzgs leaves your screens as they are now. You can then set them yourself in Windows.",
                            "Reset",
                            false,
                            Act::Run(Task::ResetScreens),
                        );
                    }
                });
            },
        );
        line(ui);
    }
    row(
        ui,
        "Close rzgs",
        "No device can connect until it is started again on this PC.",
        120.0,
        |ui| {
            ui.add_enabled_ui(free, |ui| {
                if button(ui, "Close", Tone::Quiet).clicked() {
                    app.confirm(
                        "Close rzgs?",
                        "If you are using this PC from somewhere else, you will lose it until someone starts rzgs again on the PC.",
                        "Close rzgs",
                        true,
                        Act::Run(Task::Quit),
                    );
                }
            });
        },
    );
    ui.add_space(20.0);
    note(
        ui,
        &format!("rzgs {}, built on Apollo", env!("CARGO_PKG_VERSION")),
    );
}
