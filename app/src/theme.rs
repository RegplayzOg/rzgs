use eframe::egui::{
    self, Color32, CornerRadius, FontData, FontDefinitions, FontFamily, FontId, Margin, Shadow,
    Stroke, TextStyle, Vec2, vec2,
};
use std::sync::Arc;

pub const BASE: Color32 = Color32::from_rgb(10, 10, 10);
pub const CARD: Color32 = Color32::from_rgb(22, 22, 22);
pub const RAISED: Color32 = Color32::from_rgb(34, 34, 34);
pub const HOVER: Color32 = Color32::from_rgb(46, 46, 46);
pub const LINE: Color32 = Color32::from_rgb(32, 32, 32);
pub const TEXT: Color32 = Color32::from_rgb(242, 242, 242);
pub const DIM: Color32 = Color32::from_rgb(160, 160, 160);
pub const FAINT: Color32 = Color32::from_rgb(120, 120, 120);
pub const LIGHT: Color32 = Color32::from_rgb(237, 237, 237);
pub const INK: Color32 = Color32::from_rgb(14, 14, 14);
pub const WARN: Color32 = Color32::from_rgb(255, 164, 135);

pub const ROUND: u8 = 8;

pub fn strong() -> FontFamily {
    FontFamily::Name("strong".into())
}

pub fn title() -> FontId {
    FontId::new(24.0, strong())
}

pub fn heading() -> FontId {
    FontId::new(15.0, strong())
}

pub fn body() -> FontId {
    FontId::proportional(14.0)
}

pub fn small() -> FontId {
    FontId::proportional(12.5)
}

fn fonts() -> FontDefinitions {
    let mut fonts = FontDefinitions::default();
    let mut names = [None, None];
    if let Some(root) = std::env::var_os("WINDIR") {
        let folder = std::path::PathBuf::from(root).join("Fonts");
        for (slot, file) in ["segoeui.ttf", "seguisb.ttf"].iter().enumerate() {
            if let Ok(data) = std::fs::read(folder.join(file)) {
                fonts
                    .font_data
                    .insert((*file).into(), Arc::new(FontData::from_owned(data)));
                names[slot] = Some((*file).to_owned());
            }
        }
        for (name, file) in [("mono", "CascadiaMono.ttf"), ("mono", "consola.ttf")] {
            if fonts.font_data.contains_key(name) {
                continue;
            }
            if let Ok(data) = std::fs::read(folder.join(file)) {
                fonts
                    .font_data
                    .insert(name.into(), Arc::new(FontData::from_owned(data)));
                if let Some(family) = fonts.families.get_mut(&FontFamily::Monospace) {
                    family.insert(0, name.into());
                }
            }
        }
    }
    let plain = fonts
        .families
        .get(&FontFamily::Proportional)
        .cloned()
        .unwrap_or_default();
    let with = |first: &Option<String>| -> Vec<String> {
        first.iter().cloned().chain(plain.iter().cloned()).collect()
    };
    fonts
        .families
        .insert(FontFamily::Proportional, with(&names[0]));
    let bold = if names[1].is_some() {
        &names[1]
    } else {
        &names[0]
    };
    fonts.families.insert(strong(), with(bold));
    fonts
}

pub fn apply(ctx: &egui::Context) {
    ctx.set_fonts(fonts());
    ctx.set_theme(egui::Theme::Dark);
    ctx.all_styles_mut(|style| {
        style.text_styles = [
            (TextStyle::Heading, title()),
            (TextStyle::Body, body()),
            (TextStyle::Button, body()),
            (TextStyle::Small, small()),
            (TextStyle::Monospace, FontId::monospace(12.5)),
        ]
        .into();
        style.interaction.selectable_labels = false;
        style.interaction.tooltip_delay = 0.35;
        style.animation_time = 0.12;
        let spacing = &mut style.spacing;
        spacing.item_spacing = vec2(8.0, 8.0);
        spacing.button_padding = vec2(14.0, 7.0);
        spacing.interact_size = vec2(36.0, 32.0);
        spacing.menu_margin = Margin::same(6);
        spacing.combo_width = 120.0;
        spacing.combo_height = 320.0;
        spacing.icon_width = 14.0;
        spacing.tooltip_width = 420.0;
        spacing.scroll = egui::style::ScrollStyle::floating();
        let visuals = &mut style.visuals;
        *visuals = egui::Visuals::dark();
        visuals.override_text_color = None;
        visuals.disabled_alpha = 0.8;
        visuals.weak_text_color = Some(DIM);
        visuals.panel_fill = BASE;
        visuals.window_fill = CARD;
        visuals.window_stroke = Stroke::NONE;
        visuals.window_corner_radius = CornerRadius::same(14);
        visuals.menu_corner_radius = CornerRadius::same(10);
        visuals.extreme_bg_color = RAISED;
        visuals.text_edit_bg_color = Some(CARD);
        visuals.faint_bg_color = CARD;
        visuals.hyperlink_color = TEXT;
        visuals.warn_fg_color = WARN;
        visuals.error_fg_color = WARN;
        visuals.selection.bg_fill = Color32::from_rgb(78, 78, 78);
        visuals.selection.stroke = Stroke::new(1.0, TEXT);
        let shadow = Shadow {
            offset: [0, 8],
            blur: 28,
            spread: 0,
            color: Color32::from_black_alpha(140),
        };
        visuals.window_shadow = shadow;
        visuals.popup_shadow = shadow;
        let widgets = &mut visuals.widgets;
        for (look, fill, text) in [
            (&mut widgets.noninteractive, CARD, TEXT),
            (&mut widgets.inactive, RAISED, TEXT),
            (&mut widgets.hovered, HOVER, TEXT),
            (&mut widgets.active, HOVER, TEXT),
            (&mut widgets.open, HOVER, TEXT),
        ] {
            look.bg_fill = fill;
            look.weak_bg_fill = fill;
            look.bg_stroke = Stroke::NONE;
            look.fg_stroke = Stroke::new(1.0, text);
            look.corner_radius = CornerRadius::same(ROUND);
            look.expansion = 0.0;
        }
        widgets.noninteractive.bg_stroke = Stroke::new(1.0, LINE);
    });
}

pub const CONTENT: f32 = 720.0;
pub const SIDE: f32 = 196.0;
pub const PAD: Vec2 = vec2(40.0, 32.0);
