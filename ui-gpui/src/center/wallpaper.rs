//! The Swift gallery's preview backdrop is a radial gradient, independent of
//! the panorama used by physical displays. Sample it once in unit coordinates.
use gpui::{Image, ImageFormat};
use std::sync::{Arc, OnceLock};

fn color(x: f32, y: f32) -> [u8; 3] {
    // The IPR layer goes from (0.28, -0.45) to (1.20, 1.23).
    let t = ((x - 0.28) / 0.92).hypot((y + 0.45) / 1.68).min(1.);
    const STOPS: [(f32, [f32; 3]); 5] = [
        (0., [0.14, 0.16, 0.18]),
        (0.38, [0.29, 0.34, 0.35]),
        (0.56, [0.78, 0.86, 0.86]),
        (0.70, [0.14, 0.17, 0.18]),
        (1., [0.08, 0.10, 0.12]),
    ];
    let i = STOPS
        .partition_point(|&(p, _)| p < t)
        .clamp(1, STOPS.len() - 1);
    let (a, first) = STOPS[i - 1];
    let (b, last) = STOPS[i];
    let u = (t - a) / (b - a);
    std::array::from_fn(|n| ((first[n] + u * (last[n] - first[n])) * 255.).round() as u8)
}

pub(super) fn background() -> Arc<Image> {
    static IMAGE: OnceLock<Arc<Image>> = OnceLock::new();
    IMAGE
        .get_or_init(|| {
            const W: u32 = 512;
            const H: u32 = 256;
            let pixels = (0..H)
                .flat_map(|y| {
                    (0..W).flat_map(move |x| {
                        color(x as f32 / (W - 1) as f32, y as f32 / (H - 1) as f32)
                    })
                })
                .collect::<Vec<_>>();
            let mut bytes = Vec::new();
            let mut encoder = png::Encoder::new(&mut bytes, W, H);
            encoder.set_color(png::ColorType::Rgb);
            encoder
                .write_header()
                .unwrap()
                .write_image_data(&pixels)
                .unwrap();
            Arc::new(Image::from_bytes(ImageFormat::Png, bytes))
        })
        .clone()
}

#[cfg(test)]
mod tests {
    #[test]
    fn preview_gradient_keeps_the_silver_band_above_the_hud() {
        assert_eq!(super::color(0.28, 0.56 * 1.68 - 0.45), [199, 219, 219]);
        assert_eq!(super::color(1., 1.), [20, 26, 31]);
        let first = super::background();
        assert!(std::sync::Arc::ptr_eq(&first, &super::background()));
    }
}
