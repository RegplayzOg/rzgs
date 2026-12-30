use crate::app::App;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{OpenUrl, Ui};

pub fn show(app: &mut App, ui: &mut Ui) {
    title_text(ui, "Account");
    note(
        ui,
        &format!("Signed in to {} as {}.", app.door.address, app.door.user),
    );
    super::group(ui, "Change your login");
    note(ui, "The web page uses the same login.");
    ui.add_space(4.0);
    let width = 280.0;
    let free = !app.busy();
    let form = &mut app.account;
    field(ui, &mut form.old_user, "Current username", "Current username", width);
    secret(ui, &mut form.old_password, "Current password", width);
    field(
        ui,
        &mut form.user,
        "New username",
        "New username, or leave empty",
        width,
    );
    secret(ui, &mut form.password, "New password", width);
    secret(ui, &mut form.again, "New password again", width);
    let same = form.password == form.again;
    if !form.again.is_empty() && !same {
        warn(ui, "The two new passwords are different.");
    }
    let ready = free
        && same
        && !form.old_user.trim().is_empty()
        && !form.old_password.is_empty()
        && !form.password.is_empty();
    let task = Task::ChangeLogin {
        old_user: form.old_user.trim().to_owned(),
        old_password: form.old_password.clone(),
        user: form.user.trim().to_owned(),
        password: form.password.clone(),
    };
    ui.add_space(4.0);
    ui.add_enabled_ui(ready, |ui| {
        if button(ui, "Change login", Tone::Main).clicked() {
            app.ask(task);
        }
    });
    super::group(ui, "This app");
    row(
        ui,
        "Sign out",
        "Forgets the saved password. Do this to use another PC.",
        120.0,
        |ui| {
            if button(ui, "Sign out", Tone::Quiet).clicked() {
                app.forget();
            }
        },
    );
    line(ui);
    row(
        ui,
        "The web page",
        "The same settings in your browser. This app waits while you use it.",
        120.0,
        |ui| {
            if button(ui, "Open", Tone::Quiet).clicked()
                && let Some(address) = crate::http::Address::parse(&app.door.address)
            {
                ui.ctx().open_url(OpenUrl::new_tab(address.url()));
            }
        },
    );
}
