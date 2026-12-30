use crate::app::{Act, App, Page};
use crate::program::Program;
use crate::theme::*;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{self, Align, Layout, Sense, Ui, vec2};

const VARIABLES: [(&str, &str); 14] = [
    ("APOLLO_APP_NAME", "App name"),
    ("APOLLO_APP_UUID", "App id"),
    ("APOLLO_APP_STATUS", "STARTING, RUNNING, PAUSING, RESUMING or TERMINATING"),
    ("APOLLO_CLIENT_NAME", "Device name"),
    ("APOLLO_CLIENT_UUID", "Device id"),
    ("APOLLO_CLIENT_WIDTH", "Width the device asked for"),
    ("APOLLO_CLIENT_HEIGHT", "Height the device asked for"),
    ("APOLLO_CLIENT_FPS", "Frame rate the device asked for"),
    ("APOLLO_CLIENT_HDR", "HDR is on (true or false)"),
    ("APOLLO_CLIENT_GCMAP", "Controllers, as a number"),
    ("APOLLO_CLIENT_HOST_AUDIO", "Sound stays on this PC (true or false)"),
    ("APOLLO_CLIENT_ENABLE_SOPS", "Optimise game settings (true or false)"),
    ("APOLLO_CLIENT_AUDIO_CONFIGURATION", "2.0, 5.1 or 7.1"),
    ("APOLLO_CLIENT_SCALE_FACTOR", "Screen scale in percent"),
];

pub fn list(app: &mut App, ui: &mut Ui) {
    let ordering = app.order.is_some();
    ui.horizontal(|ui| {
        title_text(ui, "Apps");
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            if ordering {
                if button(ui, "Sort A to Z", Tone::Quiet).clicked()
                    && let Some(order) = &mut app.order
                {
                    order.sort_by_key(|program| program.name.to_lowercase());
                }
                return;
            }
            if button(ui, "Add an app", Tone::Main).clicked() {
                app.open_program(Program::new());
            }
            if app.library.programs.len() > 1
                && button(ui, "Change order", Tone::Bare).clicked()
            {
                app.order = Some(app.library.programs.clone());
            }
        });
    });
    ui.add_space(8.0);
    if ordering {
        order(app, ui);
        return;
    }
    if app.library.programs.is_empty() {
        note(ui, "No apps yet. Press Add an app to choose what your devices can open.");
        return;
    }
    let free = !app.busy() && !app.offline;
    let running = app.library.running.clone();
    let mut open = None;
    let mut start = None;
    let mut stop = None;
    ui.spacing_mut().item_spacing.y = 2.0;
    for program in &app.library.programs {
        let on = program.uuid() == running;
        let text = if on {
            "Running".to_owned()
        } else if program.command.is_empty() {
            "Shows the desktop".to_owned()
        } else {
            program.command.clone()
        };
        ui.push_id(program.uuid(), |ui| {
            let row = list_row(ui, program.title(), &text, None, 90.0, |ui| {
                ui.add_enabled_ui(free, |ui| {
                    if on {
                        if button(ui, "Stop", Tone::Quiet).clicked() {
                            stop = Some(program.title().to_owned());
                        }
                    } else if button(ui, "Start", Tone::Quiet).clicked() {
                        start = Some((program.uuid().to_owned(), program.title().to_owned()));
                    }
                });
            });
            if row.clicked() {
                open = Some(program.clone());
            }
        });
    }
    if let Some(name) = stop {
        app.confirm(
            format!("Stop {name}?"),
            "Anything not saved in it is lost, and the stream ends.",
            "Stop",
            true,
            Act::Run(Task::CloseApp),
        );
    } else if let Some((uuid, name)) = start {
        let text = match app.running() {
            Some(other) => format!("{} stops first.", other.title()),
            None => "It starts on this PC, ready for your device to join.".into(),
        };
        app.confirm(
            format!("Start {name}?"),
            text,
            "Start",
            false,
            Act::Run(Task::Launch(uuid)),
        );
    } else if let Some(program) = open {
        app.open_program(program);
    }
}

fn order(app: &mut App, ui: &mut Ui) {
    let Some(order) = &mut app.order else { return };
    let last = order.len() - 1;
    let mut swap = None;
    for (index, program) in order.iter().enumerate() {
        ui.push_id(program.uuid(), |ui| {
            row(ui, program.title(), "", 160.0, |ui| {
                ui.add_enabled_ui(index < last, |ui| {
                    if button(ui, "Down", Tone::Quiet).clicked() {
                        swap = Some((index, index + 1));
                    }
                });
                ui.add_enabled_ui(index > 0, |ui| {
                    if button(ui, "Up", Tone::Quiet).clicked() {
                        swap = Some((index, index - 1));
                    }
                });
            });
        });
    }
    if let Some((from, to)) = swap {
        order.swap(from, to);
    }
}

pub fn one(app: &mut App, ui: &mut Ui) {
    if back(ui, "Apps") {
        app.go(Page::Apps);
        return;
    }
    let windows = app.is_windows();
    let platform = app.config.platform.clone();
    let free = !app.busy();
    let Some((program, was)) = &mut app.program else {
        app.enter(Page::Apps);
        return;
    };
    let fresh = program.is_new();
    title_text(ui, if fresh { "New app" } else { was.title() });
    ui.add_space(8.0);
    let room = super::wide(ui);
    row(ui, "Name", "", room, |ui| {
        field(ui, &mut program.name, "Name", "Name", room);
    });
    line(ui);
    row(
        ui,
        "Program",
        "The file to open. Put quotes around it if it has spaces. Leave empty to show the desktop.",
        room,
        |ui| {
            field(ui, &mut program.command, "Program", "", room);
        },
    );
    line(ui);
    row(
        ui,
        "Start in folder",
        "Leave empty for the program's own folder.",
        room,
        |ui| {
            field(ui, &mut program.folder, "Start in folder", "", room);
        },
    );
    line(ui);
    if windows {
        switch_row(
            ui,
            "Run as administrator",
            "Only if the program needs it. Steam links may stop working.",
            &mut program.elevated,
        );
        line(ui);
    }
    let mut find = false;
    row(ui, "Picture", "A PNG file, shown on your device.", room, |ui| {
        ui.add_enabled_ui(!program.name.trim().is_empty() && !app.covers.busy, |ui| {
            find = button(ui, "Find", Tone::Quiet)
                .on_hover_text("Search for a cover online by the app's name")
                .clicked();
        });
        let width = ui.available_width();
        field(ui, &mut program.image, "Picture", "", width);
    });
    let mut chosen = None;
    if app.covers.open {
        chosen = covers(&mut app.covers, ui, free);
    }

    super::group(ui, "While it runs");
    switch_row(
        ui,
        "Keep streaming if it closes right away",
        "For launchers that start the real game and then close.",
        &mut program.auto_detach,
    );
    line(ui);
    switch_row(
        ui,
        "Wait for everything it opened",
        "The stream ends once all of it is closed.",
        &mut program.wait_all,
    );
    line(ui);
    switch_row(
        ui,
        "Close it when everyone leaves",
        "When off, it keeps running and you can come back.",
        &mut program.end_on_pause,
    );
    line(ui);
    row(
        ui,
        "Time to close",
        "Seconds it gets to close by itself. 0 closes it at once.",
        100.0,
        |ui| {
            field(ui, &mut program.exit_timeout, "Time to close", "5", 100.0);
        },
    );
    line(ui);
    let gamepads: Vec<(String, String)> = [
        (String::new(), "Same as Settings".to_owned()),
        ("disabled".into(), "Off".into()),
    ]
    .into_iter()
    .chain(
        crate::catalog::find("gamepad")
            .into_iter()
            .flat_map(|item| item.choices(&platform))
            .map(|choice| (choice.value.clone(), choice.label.clone())),
    )
    .collect();
    row(ui, "Controller type", "", 180.0, |ui| {
        pick(ui, "Controller type", &mut program.gamepad, &gamepads, 180.0);
    });

    if windows {
        super::group(ui, "Screen");
        switch_row(
            ui,
            "Always use a virtual screen",
            "Streams a separate screen, so your real one is left alone.",
            &mut program.virtual_display,
        );
        line(ui);
        switch_row(
            ui,
            "Remember screen settings for this app",
            "Windows remembers the size of text and the layout.",
            &mut program.own_identity,
        );
        if program.own_identity {
            line(ui);
            switch_row(
                ui,
                "Separately for each device",
                "",
                &mut program.identity_per_client,
            );
        }
        line(ui);
        row(
            ui,
            "Screen size",
            "Compared with what the device asks for.",
            100.0,
            |ui| {
                let widget = egui::DragValue::new(&mut program.scale)
                    .range(20..=200)
                    .suffix("%");
                ui.add_sized(vec2(100.0, 34.0), widget);
            },
        );
    }

    super::group(ui, "Commands");
    switch_row(
        ui,
        "Run the commands for every app",
        "The ones in Settings.",
        &mut program.shared_steps,
    );
    line(ui);
    row(
        ui,
        "Before it starts and after it ends",
        "If the first one fails, the app does not start.",
        0.0,
        |_| {},
    );
    super::steps(
        ui,
        "Start and end",
        &mut program.steps,
        ("Before", "After"),
        windows,
    );
    line(ui);
    switch_row(
        ui,
        "Run the commands for joining and leaving",
        "The ones in Settings.",
        &mut program.shared_state_steps,
    );
    line(ui);
    row(
        ui,
        "When someone joins and leaves",
        "The first runs when a device joins, the second when the last one leaves.",
        0.0,
        |_| {},
    );
    super::steps(
        ui,
        "Joining and leaving",
        &mut program.state_steps,
        ("On joining", "On leaving"),
        windows,
    );
    line(ui);
    switch_row(
        ui,
        "Run the device's own commands",
        "The ones on the page of the device.",
        &mut program.client_commands,
    );
    line(ui);
    row(
        ui,
        "Also open in the background",
        "Programs that start along with this app.",
        0.0,
        |_| {},
    );
    background(ui, &mut program.background);
    line(ui);
    row(
        ui,
        "Save what it prints to a file",
        "For finding a problem. Leave empty to skip.",
        room,
        |ui| {
            field(ui, &mut program.output, "Save what it prints to a file", "", room);
        },
    );
    egui::CollapsingHeader::new("Names you can use in commands")
        .id_salt("names")
        .show(ui, |ui| {
            egui::Grid::new("variables")
                .num_columns(2)
                .spacing(vec2(20.0, 4.0))
                .show(ui, |ui| {
                    for (name, meaning) in VARIABLES {
                        ui.monospace(name);
                        note(ui, meaning);
                        ui.end_row();
                    }
                });
        });

    let name = program.title().to_owned();
    let uuid = program.uuid().to_owned();
    let shortcut = was.shortcut(&app.library.host_name, &app.library.host_uuid);
    if let Some((key, url)) = chosen {
        app.ask(Task::UseCover { key, url });
    }
    if find {
        app.covers.open = true;
        app.covers.busy = true;
        app.covers.searched = false;
        app.covers.found.clear();
        app.ask(Task::FindCovers(name.clone()));
    }
    if fresh {
        return;
    }
    ui.add_space(20.0);
    ui.horizontal(|ui| {
        if button(ui, "Save a shortcut for Artemis", Tone::Quiet)
            .on_hover_text("A file that opens this app straight from Artemis")
            .clicked()
        {
            match export(&name, &shortcut) {
                Some(place) => app.say(format!("Saved to {place}")),
                None => app.say("The file could not be saved."),
            }
        }
        ui.add_enabled_ui(free, |ui| {
            if button(ui, "Delete", Tone::Danger).clicked() {
                app.confirm(
                    format!("Delete {name}?"),
                    "It disappears from your devices. The program itself stays on the PC. An app that is running now stops.",
                    "Delete",
                    true,
                    Act::Run(Task::DeleteProgram(uuid)),
                );
            }
        });
    });
}

fn background(ui: &mut Ui, list: &mut Vec<String>) {
    let mut gone = None;
    for (index, command) in list.iter_mut().enumerate() {
        ui.push_id(("background", index), |ui| {
            ui.horizontal(|ui| {
                let width = (ui.available_width() - 92.0).max(120.0);
                field(
                    ui,
                    command,
                    &format!("Background {}", index + 1),
                    "Command",
                    width,
                );
                if button(ui, "Remove", Tone::Bare).clicked() {
                    gone = Some(index);
                }
            });
        });
    }
    if let Some(index) = gone {
        list.remove(index);
    }
    ui.push_id("background add", |ui| {
        if button(ui, "Add a command", Tone::Quiet).clicked() {
            list.push(String::new());
        }
    });
    ui.add_space(6.0);
}

fn covers(covers: &mut crate::app::Covers, ui: &mut Ui, free: bool) -> Option<(String, String)> {
    let mut chosen = None;
    if covers.busy {
        note(ui, "Searching.");
    } else if covers.found.is_empty() && covers.searched {
        note(ui, "No cover found for this name.");
    }
    ui.horizontal_wrapped(|ui| {
        for (cover, picture) in &covers.found {
            let (rect, response) = ui.allocate_exact_size(vec2(90.0, 128.0), Sense::click());
            response.widget_info(|| {
                egui::WidgetInfo::labeled(
                    egui::Role::Button,
                    free,
                    format!("Use the cover of {}", cover.name),
                )
            });
            match picture {
                Some(picture) => {
                    egui::Image::new(picture)
                        .corner_radius(6)
                        .paint_at(ui, rect);
                }
                None => {
                    ui.painter().rect_filled(rect, 6, RAISED);
                }
            }
            if response.hovered() {
                ui.painter().rect_stroke(
                    rect,
                    6,
                    egui::Stroke::new(2.0, LIGHT),
                    egui::StrokeKind::Inside,
                );
            }
            if response.on_hover_text(&cover.name).clicked() && free {
                chosen = Some((cover.key.clone(), cover.url.clone()));
            }
        }
    });
    if !covers.busy {
        ui.push_id("covers close", |ui| {
            if button(ui, "Close", Tone::Bare).clicked() {
                covers.open = false;
            }
        });
    }
    chosen
}

pub fn file_name(name: &str) -> String {
    let safe: String = name
        .chars()
        .map(|letter| {
            if letter.is_control() || "<>:\"/\\|?*".contains(letter) {
                '_'
            } else {
                letter
            }
        })
        .collect();
    let safe = safe.trim().trim_matches('.').to_owned();
    format!("{}.art", if safe.is_empty() { "app" } else { &safe })
}

fn export(name: &str, text: &str) -> Option<String> {
    let home = std::env::var_os(if cfg!(windows) { "USERPROFILE" } else { "HOME" })?;
    let folder = std::path::PathBuf::from(home).join("Downloads");
    let file = folder.join(file_name(name));
    std::fs::write(&file, text).ok()?;
    Some(format!("Downloads as {}", file.file_name()?.to_string_lossy()))
}
