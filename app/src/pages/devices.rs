use crate::app::{Act, App, Page};
use crate::device::{ALL, GROUPS, USB, UsbDriver, WATCH};
use crate::theme::*;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{Align, Color32, FontId, Layout, OpenUrl, Rect, RichText, Sense, Ui, vec2};
use std::time::Duration;

const CODE_LIFE: Duration = Duration::from_secs(180);

pub fn list(app: &mut App, ui: &mut Ui) {
    ui.horizontal(|ui| {
        title_text(ui, "Devices");
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            if button(ui, "Pair a device", Tone::Main).clicked() {
                app.go(Page::Pair);
            }
        });
    });
    ui.add_space(8.0);
    if app.devices.is_empty() {
        note(
            ui,
            "No device is paired yet. Press Pair a device to add your phone or another computer.",
        );
        return;
    }
    let mut open = None;
    ui.scope(|ui| {
        ui.spacing_mut().item_spacing.y = 2.0;
        for device in &app.devices {
            let text = if device.connected {
                format!("Connected. {}", device.summary())
            } else {
                device.summary().to_owned()
            };
            ui.push_id(&device.uuid, |ui| {
                if list_row(ui, device.title(), &text, Some(device.connected), 0.0, |_| {})
                    .clicked()
                {
                    open = Some(device.clone());
                }
            });
        }
    });
    if let Some(device) = open {
        app.open_device(device);
    } else if app.devices.len() > 1 {
        super::gap(ui);
        if button(ui, "Unpair all", Tone::Danger).clicked() {
            app.confirm(
                "Unpair every device?",
                "All of them must pair again with a PIN.",
                "Unpair all",
                true,
                Act::Run(Task::UnpairAll),
            );
        }
    }
}

pub fn one(app: &mut App, ui: &mut Ui) {
    if back(ui, "Devices") {
        app.go(Page::Devices);
        return;
    }
    let windows = app.is_windows();
    let free = !app.busy();
    let driver = app.usb_driver.problem();
    let Some((device, was)) = &mut app.device else {
        app.enter(Page::Devices);
        return;
    };
    title_text(ui, was.title());
    let connected = app
        .devices
        .iter()
        .any(|other| other.uuid == device.uuid && other.connected);
    note(
        ui,
        if connected {
            "Connected now"
        } else {
            "Not connected"
        },
    );
    ui.add_space(8.0);
    let room = super::wide(ui);
    row(ui, "Name", "", room, |ui| {
        field(ui, &mut device.name, "Name", "Unnamed device", room);
    });
    line(ui);
    row(
        ui,
        "What it can do",
        device.summary(),
        250.0,
        |ui| {
            if button(ui, "Watch only", Tone::Quiet).clicked() {
                device.perm = WATCH;
            }
            if button(ui, "Everything", Tone::Quiet).clicked() {
                device.perm = ALL;
            }
        },
    );
    for part in &GROUPS {
        super::group(ui, part.name);
        for (index, right) in part.rights.iter().enumerate() {
            if index > 0 {
                line(ui);
            }
            let implied = right.is_implied(device.perm);
            let mut on = implied || device.perm & right.bit != 0;
            ui.add_enabled_ui(!implied, |ui| {
                if switch_row(ui, right.label, right.hint(device.perm), &mut on) {
                    device.perm ^= right.bit;
                }
            });
            if right.bit == USB
                && let Some(problem) = driver
            {
                row(ui, problem, "", 140.0, |ui| {
                    if button(ui, "Get the driver", Tone::Quiet).clicked() {
                        ui.ctx().open_url(OpenUrl::new_tab(UsbDriver::PAGE));
                    }
                });
            }
        }
    }
    super::group(ui, "Screen and commands");
    if windows {
        switch_row(
            ui,
            "Always use a virtual screen",
            "Streams a separate screen, so your real one is left alone.",
            &mut device.virtual_display,
        );
        line(ui);
    }
    row(
        ui,
        "Always use this screen size",
        "Width x height x frames per second. Leave empty to let the device choose.",
        room.min(220.0),
        |ui| {
            let width = room.min(220.0);
            field(
                ui,
                &mut device.display_mode,
                "Always use this screen size",
                "1920x1080x60",
                width,
            );
        },
    );
    line(ui);
    switch_row(
        ui,
        "Keep the order of apps",
        "Turn off if app names look odd on this device.",
        &mut device.legacy_ordering,
    );
    line(ui);
    switch_row(
        ui,
        "Run commands when it joins or leaves",
        "Your own commands, on this PC.",
        &mut device.client_commands,
    );
    if device.client_commands {
        note(ui, "When it joins");
        super::singles(ui, "When it joins", &mut device.on_connect, windows);
        note(ui, "When it leaves");
        super::singles(ui, "When it leaves", &mut device.on_disconnect, windows);
    }
    ui.add_space(20.0);
    let (uuid, name) = (device.uuid.clone(), was.title().to_owned());
    ui.add_enabled_ui(free, |ui| {
        ui.horizontal(|ui| {
            if connected && button(ui, "Disconnect", Tone::Quiet).clicked() {
                app.ask(Task::Disconnect(uuid.clone()));
            }
            if button(ui, "Unpair", Tone::Danger).clicked() {
                app.confirm(
                    format!("Unpair {name}?"),
                    "It must pair again with a PIN to connect.",
                    "Unpair",
                    true,
                    Act::Run(Task::Unpair(uuid.clone())),
                );
            }
        });
    });
}

pub fn pair(app: &mut App, ui: &mut Ui) {
    if back(ui, "Devices") {
        app.go(Page::Devices);
        return;
    }
    title_text(ui, "Pair a device");
    ui.add_space(4.0);
    ui.horizontal(|ui| {
        if tab(ui, "With a PIN", !app.pairing.by_code) {
            app.pairing.by_code = false;
        }
        if tab(ui, "With a QR code", app.pairing.by_code) {
            app.pairing.by_code = true;
        }
    });
    ui.add_space(8.0);
    if app.pairing.by_code {
        by_code(app, ui);
    } else {
        by_pin(app, ui);
    }
    ui.add_space(12.0);
    note(ui, "A paired device can control this PC. Only pair your own.");
}

fn by_pin(app: &mut App, ui: &mut Ui) {
    let free = !app.busy();
    let form = &mut app.pairing;
    note(
        ui,
        "1. Open rzgc on your device and choose this PC.\n2. Type the PIN it shows here.",
    );
    ui.add_space(4.0);
    let mut send = false;
    let pin = field(ui, &mut form.pin, "PIN", "PIN", 240.0);
    send |= entered(ui, &pin);
    let name = field(ui, &mut form.name, "Device name", "A name, for example My phone", 240.0);
    send |= entered(ui, &name);
    form.pin.retain(|letter| letter.is_ascii_digit());
    let ready = form.pin.len() == 4 && free;
    let task = Task::Pair {
        pin: form.pin.clone(),
        name: form.name.clone(),
    };
    ui.add_enabled_ui(ready, |ui| {
        if button(ui, "Pair", Tone::Main).clicked() || (send && ready) {
            app.ask(task);
        }
    });
}

fn by_code(app: &mut App, ui: &mut Ui) {
    let expired = app
        .pairing
        .code
        .as_ref()
        .is_some_and(|(_, since)| since.elapsed() >= CODE_LIFE);
    if let Some((code, since)) = app.pairing.code.as_ref().filter(|_| !expired) {
        ui.horizontal_top(|ui| {
            qr(ui, &code.link());
            ui.add_space(12.0);
            ui.vertical(|ui| {
                ui.label(
                    RichText::new(&code.code)
                        .font(FontId::new(44.0, strong()))
                        .color(TEXT),
                );
                note(ui, &format!("{}:{}", code.address, code.port));
                let left = CODE_LIFE.saturating_sub(since.elapsed()).as_secs();
                note(ui, &format!("Works for {}:{:02}", left / 60, left % 60));
                ui.add_space(8.0);
                if button(ui, "Copy the link", Tone::Quiet).clicked() {
                    ui.ctx().copy_text(code.link());
                }
            });
        });
        ui.ctx().request_repaint_after(Duration::from_secs(1));
        return;
    }
    let free = !app.busy();
    let form = &mut app.pairing;
    note(
        ui,
        "Only works with the Artemis app. rzgc and rzgc-m pair with a PIN.",
    );
    if expired {
        warn(ui, "That code has run out. Make a new one.");
    }
    ui.add_space(4.0);
    let mut send = false;
    let phrase = field(
        ui,
        &mut form.passphrase,
        "Password for this code",
        "Password for this code",
        240.0,
    );
    send |= entered(ui, &phrase);
    let name = field(ui, &mut form.name, "Device name", "A name, for example My phone", 240.0);
    send |= entered(ui, &name);
    form.passphrase.retain(|letter| letter.is_ascii_alphanumeric());
    if !form.passphrase.is_empty() && form.passphrase.len() < 4 {
        note(ui, "At least 4 letters or numbers.");
    }
    let ready = form.passphrase.len() >= 4 && free;
    let task = Task::OneTimeCode {
        passphrase: form.passphrase.clone(),
        name: form.name.clone(),
    };
    ui.add_enabled_ui(ready, |ui| {
        if button(ui, "Make a code", Tone::Main).clicked() || (send && ready) {
            app.ask(task);
        }
    });
}

fn qr(ui: &mut Ui, text: &str) {
    let Ok(code) = qrcode::QrCode::new(text.as_bytes()) else {
        return;
    };
    let count = code.width();
    let cell = (200.0 / (count + 4) as f32).floor().max(3.0);
    let side = cell * (count + 4) as f32;
    let (rect, response) = ui.allocate_exact_size(vec2(side, side), Sense::hover());
    response.widget_info(|| {
        eframe::egui::WidgetInfo::labeled(eframe::egui::Role::Image, true, "Pairing QR code")
    });
    ui.painter().rect_filled(rect, 6, Color32::WHITE);
    for (index, color) in code.to_colors().iter().enumerate() {
        if *color == qrcode::Color::Dark {
            let at = vec2((index % count + 2) as f32, (index / count + 2) as f32) * cell;
            ui.painter().rect_filled(
                Rect::from_min_size(rect.min + at, vec2(cell, cell)),
                0,
                Color32::BLACK,
            );
        }
    }
}
