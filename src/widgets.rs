use crate::theme::*;
use eframe::egui::{
    self, Align, Align2, Color32, CursorIcon, FontId, Key, Layout, Margin, Pos2, Rect, Response,
    Role, Sense, Shape, Stroke, StrokeKind, TextEdit, Ui, UiBuilder, WidgetInfo, pos2, vec2,
};

#[derive(Clone, Copy, PartialEq)]
pub enum Tone {
    Main,
    Quiet,
    Bare,
    Danger,
}

const LIFT: egui::Vec2 = vec2(0.0, 1.0);

pub fn button(ui: &mut Ui, text: &str, tone: Tone) -> Response {
    let enabled = ui.is_enabled();
    let color = match tone {
        _ if !enabled => FAINT,
        Tone::Main => INK,
        Tone::Danger => WARN,
        _ => TEXT,
    };
    let galley = ui
        .painter()
        .layout_no_wrap(text.to_owned(), body(), Color32::PLACEHOLDER);
    let pad = if tone == Tone::Bare { 10.0 } else { 16.0 };
    let size = vec2(galley.size().x + pad * 2.0, 34.0);
    let (rect, response) = ui.allocate_exact_size(size, Sense::click());
    response.widget_info(|| WidgetInfo::labeled(Role::Button, enabled, text));
    let hot = enabled && (response.hovered() || response.has_focus());
    let fill = match (tone, hot) {
        (Tone::Main, _) if !enabled => RAISED,
        (Tone::Main, false) => LIGHT,
        (Tone::Main, true) => Color32::WHITE,
        (Tone::Bare, false) => Color32::TRANSPARENT,
        (_, true) => HOVER,
        _ => RAISED,
    };
    ui.painter().rect_filled(rect, ROUND, fill);
    focus_ring(ui, &response, rect, ROUND);
    ui.painter().galley(
        rect.center() - galley.size() / 2.0 - LIFT,
        galley,
        color,
    );
    response.on_hover_cursor(CursorIcon::PointingHand)
}

fn focus_ring(ui: &Ui, response: &Response, rect: Rect, round: u8) {
    if response.has_focus() && ui.input(|input| input.pointer.time_since_last_movement() > 0.6) {
        ui.painter().rect_stroke(
            rect.expand(2.0),
            round + 2,
            Stroke::new(1.5, DIM),
            StrokeKind::Outside,
        );
    }
}

pub fn toggle(ui: &mut Ui, on: &mut bool, label: &str) -> Response {
    let enabled = ui.is_enabled();
    let (rect, mut response) = ui.allocate_exact_size(vec2(40.0, 24.0), Sense::click());
    if response.clicked() {
        *on = !*on;
        response.mark_changed();
    }
    let state = *on;
    response.widget_info(|| WidgetInfo::selected(Role::Switch, enabled, state, label));
    let amount = ui.ctx().animate_bool_responsive(response.id, state);
    let track = rect.shrink2(vec2(0.0, 1.0));
    let mix = |from: Color32, to: Color32| from.lerp_to_gamma(to, amount);
    let fade = if enabled { 1.0 } else { 0.4 };
    ui.painter().rect_filled(
        track,
        11,
        mix(Color32::from_rgb(58, 58, 58), LIGHT).gamma_multiply(fade),
    );
    let knob = egui::lerp(track.left() + 11.0..=track.right() - 11.0, amount);
    ui.painter().circle_filled(
        pos2(knob, track.center().y),
        8.0,
        mix(Color32::from_rgb(190, 190, 190), INK).gamma_multiply(if enabled { 1.0 } else { 0.7 }),
    );
    focus_ring(ui, &response, track, 11);
    response.on_hover_cursor(CursorIcon::PointingHand)
}

pub fn text_at(ui: &Ui, at: Pos2, width: f32, text: &str, font: FontId, color: Color32) -> f32 {
    let galley = ui
        .painter()
        .layout(text.to_owned(), font, color, width.max(20.0));
    let height = galley.size().y;
    ui.painter().galley(at, galley, color);
    height
}

fn measure(ui: &Ui, text: &str, font: FontId, width: f32) -> f32 {
    if text.is_empty() {
        0.0
    } else {
        ui.painter()
            .layout(text.to_owned(), font, TEXT, width.max(20.0))
            .size()
            .y
    }
}

pub fn row<R>(
    ui: &mut Ui,
    title: &str,
    note: &str,
    room: f32,
    control: impl FnOnce(&mut Ui) -> R,
) -> R {
    let width = ui.available_width();
    let text_width = (width - room - 24.0).max(120.0);
    let title_height = measure(ui, title, body(), text_width);
    let note_height = measure(ui, note, small(), text_width);
    let gap = if note.is_empty() { 0.0 } else { 3.0 };
    let inner = (title_height + gap + note_height).max(34.0);
    let (rect, response) = ui.allocate_exact_size(vec2(width, inner + 10.0), Sense::hover());
    let spoken = if note.is_empty() {
        title.to_owned()
    } else {
        format!("{title}: {note}")
    };
    response.widget_info(|| WidgetInfo::labeled(Role::Label, true, spoken.as_str()));
    let used = title_height + gap + note_height;
    let top = rect.center().y - used / 2.0;
    let color = if ui.is_enabled() { TEXT } else { DIM };
    text_at(ui, pos2(rect.left(), top), text_width, title, body(), color);
    if !note.is_empty() {
        text_at(
            ui,
            pos2(rect.left(), top + title_height + gap),
            text_width,
            note,
            small(),
            DIM,
        );
    }
    let area = Rect::from_min_max(pos2(rect.right() - room, rect.top()), rect.max);
    control(
        &mut ui.new_child(
            UiBuilder::new()
                .id_salt(title)
                .max_rect(area)
                .layout(Layout::right_to_left(Align::Center)),
        ),
    )
}

pub fn switch_row(ui: &mut Ui, title: &str, note: &str, on: &mut bool) -> bool {
    row(ui, title, note, 44.0, |ui| toggle(ui, on, title).changed())
}

pub fn line(ui: &mut Ui) {
    let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 1.0), Sense::hover());
    ui.painter()
        .hline(rect.x_range(), rect.center().y, Stroke::new(1.0, LINE));
}

pub fn heading_text(ui: &mut Ui, text: &str) {
    ui.label(egui::RichText::new(text).font(heading()).color(TEXT));
}

pub fn title_text(ui: &mut Ui, text: &str) {
    ui.add(egui::Label::new(egui::RichText::new(text).font(title()).color(TEXT)).truncate());
}

pub fn note(ui: &mut Ui, text: &str) {
    ui.add(egui::Label::new(egui::RichText::new(text).font(small()).color(DIM)).wrap());
}

pub fn warn(ui: &mut Ui, text: &str) {
    ui.add(egui::Label::new(egui::RichText::new(text).font(small()).color(WARN)).wrap());
}

pub fn field(ui: &mut Ui, value: &mut String, name: &str, hint: &str, width: f32) -> Response {
    edit(ui, TextEdit::singleline(value), name, hint, width)
}

pub fn secret(ui: &mut Ui, value: &mut String, name: &str, width: f32) -> Response {
    edit(
        ui,
        TextEdit::singleline(value).password(true),
        name,
        name,
        width,
    )
}

fn edit(ui: &mut Ui, edit: TextEdit<'_>, name: &str, hint: &str, width: f32) -> Response {
    let response = ui.add(
        edit.hint_text(egui::RichText::new(hint).color(FAINT))
            .margin(Margin::symmetric(12, 8))
            .desired_width(width)
            .background_color(RAISED)
            .align(Align2::LEFT_CENTER),
    );
    let builder = name.to_owned();
    ui.ctx()
        .accesskit_node_builder(response.id, |node| node.set_label(builder));
    focus_line(ui, &response);
    response
}

fn focus_line(ui: &Ui, response: &Response) {
    if response.has_focus() {
        ui.painter().rect_stroke(
            response.rect,
            ROUND,
            Stroke::new(1.0, FAINT),
            StrokeKind::Inside,
        );
    }
}

pub fn entered(ui: &Ui, response: &Response) -> bool {
    response.lost_focus() && ui.input(|input| input.key_pressed(Key::Enter))
}

pub fn dot(ui: &Ui, center: Pos2, on: bool) {
    if on {
        ui.painter().circle_filled(center, 4.0, LIGHT);
    } else {
        ui.painter()
            .circle_stroke(center, 3.5, Stroke::new(1.5, FAINT));
    }
}

pub fn chevron(ui: &Ui, center: Pos2, color: Color32) {
    let size = 4.0;
    ui.painter().add(Shape::line(
        vec![
            center + vec2(-size / 2.0, -size),
            center + vec2(size / 2.0, 0.0),
            center + vec2(-size / 2.0, size),
        ],
        Stroke::new(1.5, color),
    ));
}

pub fn list_row(
    ui: &mut Ui,
    title: &str,
    note: &str,
    lit: Option<bool>,
    room: f32,
    extra: impl FnOnce(&mut Ui),
) -> Response {
    let width = ui.available_width();
    let (rect, response) = ui.allocate_exact_size(vec2(width, 60.0), Sense::click());
    let enabled = ui.is_enabled();
    response.widget_info(|| WidgetInfo::labeled(Role::Button, enabled, title));
    let shape = rect.expand2(vec2(12.0, 0.0));
    if response.hovered() || response.has_focus() {
        ui.painter().rect_filled(shape, 10, CARD);
    }
    focus_ring(ui, &response, shape, 10);
    let mut left = rect.left();
    if let Some(on) = lit {
        dot(ui, pos2(left + 5.0, rect.center().y), on);
        left += 24.0;
    }
    let text_width = rect.right() - left - room - 28.0;
    let short = |text: &str, font: FontId, color: Color32| {
        let mut job = egui::text::LayoutJob::simple_singleline(text.to_owned(), font, color);
        job.wrap = egui::text::TextWrapping::truncate_at_width(text_width.max(40.0));
        ui.painter().layout_job(job)
    };
    let first = short(title, body(), TEXT);
    let second = short(note, small(), DIM);
    let total = if note.is_empty() {
        first.size().y
    } else {
        first.size().y + 2.0 + second.size().y
    };
    let top = rect.center().y - total / 2.0;
    let below = top + first.size().y + 2.0;
    ui.painter().galley(pos2(left, top), first, TEXT);
    if !note.is_empty() {
        ui.painter().galley(pos2(left, below), second, DIM);
    }
    chevron(ui, pos2(rect.right() - 6.0, rect.center().y), FAINT);
    if room > 0.0 {
        let area = Rect::from_min_max(
            pos2(rect.right() - 24.0 - room, rect.top()),
            pos2(rect.right() - 24.0, rect.bottom()),
        );
        extra(
            &mut ui.new_child(
                UiBuilder::new()
                    .id_salt((title, "extra"))
                    .max_rect(area)
                    .layout(Layout::right_to_left(Align::Center)),
            ),
        );
    }
    response.on_hover_cursor(CursorIcon::PointingHand)
}

pub fn back(ui: &mut Ui, text: &str) -> bool {
    let galley = ui
        .painter()
        .layout_no_wrap(text.to_owned(), small(), Color32::PLACEHOLDER);
    let (rect, response) =
        ui.allocate_exact_size(vec2(galley.size().x + 18.0, 24.0), Sense::click());
    response.widget_info(|| {
        WidgetInfo::labeled(Role::Button, true, format!("Back to {text}"))
    });
    let color = if response.hovered() || response.has_focus() {
        TEXT
    } else {
        DIM
    };
    let center = pos2(rect.left() + 5.0, rect.center().y);
    ui.painter().add(Shape::line(
        vec![
            center + vec2(2.5, -4.5),
            center + vec2(-2.0, 0.0),
            center + vec2(2.5, 4.5),
        ],
        Stroke::new(1.5, color),
    ));
    ui.painter().galley(
        pos2(rect.left() + 18.0, rect.center().y - galley.size().y / 2.0),
        galley,
        color,
    );
    response
        .on_hover_cursor(CursorIcon::PointingHand)
        .clicked()
}

#[derive(Clone, Copy, PartialEq)]
pub enum Icon {
    Home,
    Devices,
    Apps,
    Settings,
    Log,
    Account,
}

pub fn icon(ui: &Ui, center: Pos2, icon: Icon, color: Color32) {
    let painter = ui.painter();
    let stroke = Stroke::new(1.5, color);
    let at = |x: f32, y: f32| center + vec2(x, y);
    let path = |points: &[(f32, f32)], closed: bool| {
        let points = points.iter().map(|(x, y)| at(*x, *y)).collect();
        painter.add(if closed {
            Shape::closed_line(points, stroke)
        } else {
            Shape::line(points, stroke)
        });
    };
    let block = |x: f32, y: f32, w: f32, h: f32, round: u8| {
        painter.rect_stroke(
            Rect::from_min_size(at(x, y), vec2(w, h)),
            round,
            stroke,
            StrokeKind::Middle,
        );
    };
    match icon {
        Icon::Home => path(
            &[
                (-6.5, -0.5),
                (0.0, -6.5),
                (6.5, -0.5),
                (6.5, 6.5),
                (-6.5, 6.5),
            ],
            true,
        ),
        Icon::Devices => {
            block(-7.0, -5.5, 10.0, 8.0, 2);
            path(&[(-5.0, 5.5), (0.5, 5.5)], false);
            block(3.0, -1.5, 5.0, 8.0, 1);
        }
        Icon::Apps => {
            for (x, y) in [(-6.5, -6.5), (1.5, -6.5), (-6.5, 1.5), (1.5, 1.5)] {
                block(x, y, 5.0, 5.0, 1);
            }
        }
        Icon::Settings => {
            for (y, knob) in [(-4.5, 2.5), (0.0, -2.5), (4.5, 1.0)] {
                path(&[(-7.0, y), (knob - 2.0, y)], false);
                path(&[(knob + 2.0, y), (7.0, y)], false);
                painter.circle_stroke(at(knob, y), 2.0, stroke);
            }
        }
        Icon::Log => {
            for (y, end) in [(-5.0, 6.5), (-1.7, 3.0), (1.7, 6.5), (5.0, 0.0)] {
                path(&[(-6.5, y), (end, y)], false);
            }
        }
        Icon::Account => {
            painter.circle_stroke(at(0.0, -3.0), 3.2, stroke);
            path(
                &[
                    (-6.0, 6.5),
                    (-5.0, 3.8),
                    (-2.5, 2.4),
                    (2.5, 2.4),
                    (5.0, 3.8),
                    (6.0, 6.5),
                ],
                false,
            );
        }
    }
}

pub fn nav(ui: &mut Ui, picture: Icon, text: &str, on: bool) -> bool {
    let (rect, response) =
        ui.allocate_exact_size(vec2(ui.available_width(), 38.0), Sense::click());
    response.widget_info(|| {
        WidgetInfo::selected(Role::Tab, true, on, text)
    });
    if on {
        ui.painter().rect_filled(rect, ROUND, RAISED);
    } else if response.hovered() {
        ui.painter().rect_filled(rect, ROUND, CARD);
    }
    focus_ring(ui, &response, rect, ROUND);
    let color = if on || response.hovered() { TEXT } else { DIM };
    icon(
        ui,
        pos2(rect.left() + 20.0, rect.center().y),
        picture,
        color,
    );
    ui.painter().text(
        pos2(rect.left() + 40.0, rect.center().y),
        Align2::LEFT_CENTER,
        text,
        body(),
        color,
    );
    response
        .on_hover_cursor(CursorIcon::PointingHand)
        .clicked()
}

pub fn tab(ui: &mut Ui, text: &str, on: bool) -> bool {
    let galley = ui
        .painter()
        .layout_no_wrap(text.to_owned(), body(), Color32::PLACEHOLDER);
    let (rect, response) =
        ui.allocate_exact_size(vec2(galley.size().x + 24.0, 32.0), Sense::click());
    response.widget_info(|| {
        WidgetInfo::selected(Role::Tab, true, on, text)
    });
    if on {
        ui.painter().rect_filled(rect, 16, RAISED);
    }
    focus_ring(ui, &response, rect, 16);
    let color = if on || response.hovered() { TEXT } else { DIM };
    ui.painter()
        .galley(rect.center() - galley.size() / 2.0 - LIFT, galley, color);
    response
        .on_hover_cursor(CursorIcon::PointingHand)
        .clicked()
}

pub fn pick(
    ui: &mut Ui,
    name: &str,
    value: &mut String,
    choices: &[(String, String)],
    width: f32,
) -> bool {
    let shown = choices
        .iter()
        .find(|(key, _)| key == value)
        .map(|(_, label)| label.as_str())
        .unwrap_or(value.as_str())
        .to_owned();
    let mut changed = false;
    let response = egui::ComboBox::from_id_salt((name, "pick"))
        .width(width)
        .selected_text(egui::RichText::new(shown).font(body()).color(TEXT))
        .truncate()
        .show_ui(ui, |ui| {
            for (key, label) in choices {
                if ui.selectable_label(key == value, label.as_str()).clicked() && key != value {
                    *value = key.clone();
                    changed = true;
                }
            }
        })
        .response;
    let label = name.to_owned();
    ui.ctx()
        .accesskit_node_builder(response.id, |node| node.set_label(label));
    changed
}
