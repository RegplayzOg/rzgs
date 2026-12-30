#![cfg_attr(windows, windows_subsystem = "windows")]

use rzgs::app::App;
use rzgs::single::{self, Place};
use rzgs::store::Disk;
use eframe::egui::{IconData, ViewportBuilder};

fn icon() -> IconData {
    image::load_from_memory(include_bytes!("../assets/icon.png"))
        .map(|picture| {
            let picture = picture.to_rgba8();
            IconData {
                width: picture.width(),
                height: picture.height(),
                rgba: picture.into_raw(),
            }
        })
        .unwrap_or_default()
}

fn main() -> eframe::Result {
    let pair = std::env::args().nth(1).is_some_and(|word| word == "pair");
    let disk = Disk::new();
    let place = disk
        .folder()
        .map_or(Place::Alone, |folder| {
            single::claim(folder, if pair { "pair" } else { "show" })
        });
    if matches!(place, Place::Handed) {
        return Ok(());
    }
    let options = eframe::NativeOptions {
        viewport: ViewportBuilder::default()
            .with_title("rzgs")
            .with_app_id("rzgs")
            .with_inner_size([1020.0, 720.0])
            .with_min_inner_size([760.0, 520.0])
            .with_icon(icon()),
        centered: true,
        ..Default::default()
    };
    eframe::run_native(
        "rzgs",
        options,
        Box::new(move |context| {
            let mut app = App::new(&context.egui_ctx, Box::new(disk));
            app.wants_pair = pair;
            if let Place::First(seat) = place {
                let (send, calls) = std::sync::mpsc::channel();
                let wake = context.egui_ctx.clone();
                seat.listen(send, move || wake.request_repaint());
                app.hear(calls);
            }
            Ok(Box::new(app))
        }),
    )
}
