use eframe::egui::{Color32, Painter, Pos2, Rect, Shape, Stroke, Ui, pos2};

const NEAR: Color32 = Color32::from_rgb(244, 244, 244);
const FAR: Color32 = Color32::from_rgb(143, 143, 143);

fn half(painter: &Painter, rect: Rect, points: [(f32, f32); 3], color: Color32) {
    let scale = rect.width() / 256.0;
    let points: Vec<Pos2> = points
        .iter()
        .map(|(x, y)| {
            pos2(
                rect.left() + (256.0 - x) * scale,
                rect.top() + (256.0 - y) * scale,
            )
        })
        .collect();
    painter.add(Shape::convex_polygon(
        points,
        color,
        Stroke::new(10.0 * scale, color),
    ));
}

pub fn paint(ui: &Ui, rect: Rect) {
    let rect = rect.expand(rect.width() * 0.22);
    half(
        ui.painter(),
        rect,
        [(58.0, 58.0), (206.0, 112.0), (130.0, 130.0)],
        FAR,
    );
    half(
        ui.painter(),
        rect,
        [(58.0, 58.0), (130.0, 130.0), (112.0, 206.0)],
        NEAR,
    );
}
