// Shared design units are pixels on macOS and window-relative rems on Windows.
use gpui::*;

#[cfg(windows)]
pub fn ui(value: f32) -> Rems {
    rems(value / 16.)
}

#[cfg(not(windows))]
pub use gpui::px as ui;

pub fn scale(window: &Window) -> f32 {
    if cfg!(windows) {
        f32::from(window.rem_size()) / 16.
    } else {
        1.
    }
}

// Allow room for the taskbar, title bar and desktop. Below the readability
// floor, keep the existing vertical scroll areas instead of shrinking text.
#[cfg(windows)]
#[unsafe(no_mangle)]
pub extern "C" fn md_layout_scale(width: f32, height: f32) -> f32 {
    (width / 1480.).min(height / 840.).clamp(0.8, 1.)
}

#[cfg(windows)]
pub fn fit(role: u32, viewport: Size<Pixels>) -> f32 {
    let width = f32::from(viewport.width);
    match role {
        crate::CENTER => (width / 1110.).clamp(0.75, 1.),
        crate::PANEL => (width / 388.).clamp(0.75, 1.),
        _ => 1.,
    }
}

// The native popup must clip the same curve as the GPUI background.
#[cfg(windows)]
#[unsafe(no_mangle)]
pub extern "C" fn md_panel_radius(client_width: u32, dpi: u32) -> i32 {
    let scale = dpi.max(1) as f32 / 96.;
    let viewport = size(px(client_width as f32 / scale), px(0.));
    (crate::panel::CORNER_RADIUS * fit(crate::PANEL, viewport) * scale).ceil() as i32
}

#[cfg(all(test, windows))]
mod tests {
    use super::{fit, md_layout_scale};
    use gpui::{px, size};

    #[test]
    fn popup_clip_tracks_dpi_and_layout() {
        assert_eq!(super::md_panel_radius(388, 96), 31);
        assert_eq!(super::md_panel_radius(566, 168), 46);
        assert_eq!(super::md_panel_radius(776, 192), 62);
    }

    #[test]
    fn windows_layout_tracks_work_area_and_client_width() {
        let zoom = md_layout_scale(2160. / 1.75, 3756. / 1.75);
        assert!((1110. * zoom * 1.75 - 1620.).abs() < 0.01);
        for (role, width) in [(crate::CENTER, 1110.), (crate::PANEL, 388.)] {
            let viewport = size(px(width * zoom), px(800.));
            assert!((fit(role, viewport) - zoom).abs() < 0.001);
        }
        assert_eq!(md_layout_scale(1920., 1032.), 1.);
        assert_eq!(md_layout_scale(1280., 630.), 0.8);
        assert_eq!(fit(crate::RULERS, size(px(800.), px(600.))), 1.);
    }
}
