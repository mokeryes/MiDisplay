use gpui::*;
// Keep one set of design dimensions. Monitor DPI is applied by GPUI afterwards.
pub const PANEL_WIDTH: f32 = 348.;
pub const PANEL_HEIGHT: f32 = 556.;
pub const WINDOWS_UI_SCALE: f32 = 0.85;

#[cfg(windows)]
#[unsafe(no_mangle)]
pub extern "C" fn md_ui_scale() -> f32 {
    WINDOWS_UI_SCALE
}

pub fn ui(value: f32) -> Rems {
    rems(value / 16.)
}
pub fn scale(window: &Window) -> f32 {
    f32::from(window.rem_size()) / 16.
}

#[cfg_attr(not(windows), allow(dead_code))]
pub(crate) fn layout_scale(width: f32, height: f32) -> f32 {
    if !width.is_finite() || !height.is_finite() || width <= 0.0 || height <= 0.0 {
        return WINDOWS_UI_SCALE;
    }
    // A compact desktop may already require a smaller layout. Don't apply
    // the reduction twice or let a resize change the chosen font size.
    (width / 1480.)
        .min(height / 840.)
        .clamp(0.8, WINDOWS_UI_SCALE)
}

// Allow room for the taskbar, title bar and desktop. Below the readability
// floor, keep the existing vertical scroll areas instead of shrinking text.
#[cfg(windows)]
#[unsafe(no_mangle)]
pub extern "C" fn md_layout_scale(width: f32, height: f32) -> f32 {
    crate::ffi_guard(WINDOWS_UI_SCALE, || layout_scale(width, height))
}

// The center keeps the density selected at creation for its entire lifetime.
// GPUI applies the current monitor DPI separately, including across displays.
pub fn center_minimum(work: Size<Pixels>, density: f32) -> Size<Pixels> {
    // Round up so a fractional DPI conversion cannot push the logical width
    // past the narrowest supported layout. Respect unusually small desktops.
    size(
        px((962. * density).ceil()).min(work.width),
        px((570. * density).ceil()).min(work.height),
    )
}

// Only the non-resizable popup is drawn to fit its host's clipped bounds.
pub fn panel_scale(width: Pixels) -> f32 {
    (f32::from(width) / PANEL_WIDTH).clamp(0.75, 1.)
}

// The native popup must clip the same curve as the GPUI background.
#[cfg(windows)]
#[unsafe(no_mangle)]
pub extern "C" fn md_panel_radius(client_width: u32, dpi: u32) -> i32 {
    crate::ffi_guard(31, || {
        let scale = dpi.max(1) as f32 / 96.;
        let width = px(client_width as f32 / scale);
        (crate::panel::CORNER_RADIUS * panel_scale(width) * scale).ceil() as i32
    })
}

#[cfg(test)]
mod scale_tests {
    use super::{center_minimum, layout_scale, panel_scale};
    use gpui::{px, size};

    #[test]
    fn layout_scale_uses_app_default_for_non_finite_and_non_positive_inputs() {
        for (w, h) in [
            (f32::NAN, 1080.0),
            (1920.0, f32::NAN),
            (f32::INFINITY, 1080.0),
            (1920.0, f32::NEG_INFINITY),
            (0.0, 1080.0),
            (1920.0, 0.0),
            (-1280.0, 720.0),
            (1280.0, -720.0),
        ] {
            assert_eq!(layout_scale(w, h), 0.85, "w={w} h={h}");
        }
        assert_eq!(layout_scale(1920.0, 1032.0), 0.85);
        assert_eq!(layout_scale(1280.0, 630.0), 0.8);
    }

    #[test]
    fn center_limits_use_the_opening_density_and_fit_small_work_areas() {
        for (width, height, min_w, min_h) in [
            (1920., 1032., 818., 485.),
            (1280., 630., 770., 456.),
            (1024., 728., 770., 456.),
            (750., 420., 750., 420.),
        ] {
            let density = layout_scale(width, height);
            let minimum = center_minimum(size(px(width), px(height)), density);
            assert_eq!(minimum, size(px(min_w), px(min_h)));
            assert!(min_w <= (1110. * density).min(width));
            assert!(min_h <= (744. * density).min(height));
        }
    }

    #[test]
    fn popup_follows_clipped_width_independently() {
        assert_eq!(panel_scale(px(super::PANEL_WIDTH)), 1.);
        assert!((panel_scale(px(super::PANEL_WIDTH * 0.85)) - 0.85).abs() < 0.001);
        assert_eq!(panel_scale(px(194.)), 0.75);
        assert_eq!(panel_scale(px(392.)), 1.);
    }
}

#[cfg(all(test, windows))]
mod tests {
    use super::{md_layout_scale, panel_scale};
    use gpui::px;

    #[test]
    fn popup_clip_tracks_dpi_and_layout() {
        assert_eq!(super::md_panel_radius(348, 96), 31);
        assert_eq!(super::md_panel_radius(518, 168), 47);
        assert_eq!(super::md_panel_radius(696, 192), 62);
    }

    #[test]
    fn windows_opening_density_tracks_logical_work_area() {
        let zoom = md_layout_scale(2160. / 1.75, 3756. / 1.75);
        assert!((1110. * zoom * 1.75 - 1620.).abs() < 0.01);
        assert!((panel_scale(px(348. * zoom)) - zoom).abs() < 0.001);
        let desktop = md_layout_scale(3840. / 1.75, 2076. / 1.75);
        assert_eq!(desktop, 0.85);
        assert_eq!((super::PANEL_WIDTH * desktop * 1.75).round(), 518.);
        assert_eq!((super::PANEL_HEIGHT * desktop * 1.75).round(), 827.);
        assert_eq!(md_layout_scale(1920., 1032.), 0.85);
        assert_eq!(md_layout_scale(1280., 630.), 0.8);
    }
}
