use crate::app::App;
use crate::theme::*;
use crate::widgets::*;
use crate::worker::Task;
use eframe::egui::{Align, FontId, Label, Layout, RichText, ScrollArea, TextWrapMode, Ui};

pub fn is_problem(line: &str) -> bool {
    ["]: Fatal: ", "]: Error: ", "]: Warning: "]
        .iter()
        .any(|mark| line.contains(mark))
}

pub fn filter<'a>(log: &'a str, find: &str, problems: bool) -> Vec<&'a str> {
    let find = find.trim().to_lowercase();
    log.lines()
        .filter(|line| !line.trim().is_empty())
        .filter(|line| !problems || is_problem(line))
        .filter(|line| find.is_empty() || line.to_lowercase().contains(&find))
        .collect()
}

pub fn show(app: &mut App, ui: &mut Ui) {
    let free = !app.busy();
    ui.horizontal(|ui| {
        title_text(ui, "Log");
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            if button(ui, "Copy", Tone::Quiet).clicked() {
                let text = filter(&app.log, &app.log_find, app.log_problems).join("\n");
                ui.ctx().copy_text(text);
                app.say("Copied.");
            }
            ui.add_enabled_ui(free, |ui| {
                if button(ui, "Refresh", Tone::Bare).clicked() {
                    app.ask(Task::ReadLog);
                }
            });
        });
    });
    note(ui, "What rzgs has been doing. Look here when something goes wrong.");
    ui.horizontal(|ui| {
        let width = (ui.available_width() - 190.0).max(160.0);
        field(ui, &mut app.log_find, "Find in the log", "Find", width);
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            toggle(ui, &mut app.log_problems, "Only problems");
            ui.label(RichText::new("Only problems").color(DIM));
        });
    });
    ui.add_space(4.0);
    let lines = filter(&app.log, &app.log_find, app.log_problems);
    if lines.is_empty() {
        note(
            ui,
            if app.log.is_empty() {
                "The log is empty."
            } else {
                "Nothing matches."
            },
        );
        return;
    }
    let font = FontId::monospace(12.0);
    let height = ui.fonts_mut(|fonts| fonts.row_height(&font));
    ui.spacing_mut().item_spacing.y = 3.0;
    ui.style_mut().interaction.selectable_labels = true;
    ScrollArea::both()
        .auto_shrink(false)
        .stick_to_bottom(true)
        .show_rows(ui, height, lines.len(), |ui, range| {
            for line in &lines[range] {
                let color = if is_problem(line) { WARN } else { DIM };
                ui.add(
                    Label::new(RichText::new(*line).font(font.clone()).color(color))
                        .wrap_mode(TextWrapMode::Extend),
                );
            }
        });
}
