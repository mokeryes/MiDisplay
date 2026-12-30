//! MiDisplay's control layer. Geometry and hit testing stay in GPUI.
//! Only the two pinned GPU backends interpret the reserved HSLA values.
//! An unmodified renderer still displays an ordinary light or dark surface.
use crate::{kit::Kit, layout::ui};
use gpui::{prelude::*, *};
use std::{
    sync::{Arc, OnceLock},
    time::Instant,
};

#[derive(Default, Clone, Copy, Debug)]
pub(crate) struct Comfort {
    pub opaque: bool,
    pub contrast: bool,
    pub still: bool,
}

impl Comfort {
    pub fn current() -> Self {
        // Freeze only the synthetic comparison run. Normal windows and the
        // accessibility checks below always honor the operating system.
        #[cfg(feature = "snapshots")]
        if std::env::var_os("MIDISPLAY_TONE_CHECK").is_some() {
            return Self::default();
        }
        // Recheck on interaction, never run a timer while the menu is hidden.
        thread_local! {static CACHED: std::cell::Cell<Option<(Instant,Comfort)>>=const{std::cell::Cell::new(None)};}
        CACHED.with(|cell| {
            if let Some((t, c)) = cell.get()
                && t.elapsed().as_millis() < 500
            {
                return c;
            }
            let c = Self::read();
            cell.set(Some((Instant::now(), c)));
            c
        })
    }
    #[cfg(target_os = "macos")]
    fn read() -> Self {
        let w = objc2_app_kit::NSWorkspace::sharedWorkspace();
        let contrast = w.accessibilityDisplayShouldIncreaseContrast();
        Self {
            contrast,
            opaque: contrast || w.accessibilityDisplayShouldReduceTransparency(),
            still: w.accessibilityDisplayShouldReduceMotion(),
        }
    }
    #[cfg(windows)]
    fn read() -> Self {
        use windows_sys::Win32::{
            System::Registry::*,
            UI::{Accessibility::*, WindowsAndMessaging::*},
        };
        let mut hc = HIGHCONTRASTW {
            cbSize: std::mem::size_of::<HIGHCONTRASTW>() as u32,
            ..Default::default()
        };
        let mut animate = 1i32;
        let mut transparent = 1u32;
        let mut len = 4;
        // The operating system fills fixed-size values synchronously. No key is opened for write.
        let contrast = unsafe {
            SystemParametersInfoW(SPI_GETHIGHCONTRAST, hc.cbSize, (&raw mut hc).cast(), 0);
            SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, (&raw mut animate).cast(), 0);
            RegGetValueW(
                HKEY_CURRENT_USER,
                windows_sys::w!(
                    "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"
                ),
                windows_sys::w!("EnableTransparency"),
                RRF_RT_REG_DWORD,
                std::ptr::null_mut(),
                (&raw mut transparent).cast(),
                &mut len,
            );
            hc.dwFlags & HCF_HIGHCONTRASTON != 0
        };
        Self {
            contrast,
            opaque: contrast || transparent == 0,
            still: animate == 0,
        }
    }
    #[cfg(not(any(target_os = "macos", windows)))]
    fn read() -> Self {
        Self {
            opaque: true,
            ..Self::default()
        }
    }
}

/// Semantic roles shared by the two themes. Only the glass backend interprets
/// the per-role discriminant as an optics index (third_party/glass/optics.inc).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum Finish {
    Control = 0,
    Track = 1,
    Selection = 2,
    Pressed = 3,
    Sidebar = 4,
    Toolbar = 5,
    Popover = 6,
    Badge = 7,
    Primary = 8,
    Highlight = 9,
    Overlay = 10,
}

// Keep the persisted bit and the two render paths separate. Only Glass can
// produce the reserved shader values shared by Metal and Direct3D.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Theme {
    Glass,
    Relief,
}

impl Theme {
    pub fn for_soft(soft: bool) -> Self {
        if soft { Self::Relief } else { Self::Glass }
    }

    // The two materials share neutral ink and a jade feedback channel.
    // Keep the accessibility palette independent of the normal surfaces.
    // ink, secondary ink, window, recessed surface, content, separator, accent, fill
    pub fn colors(self, dark: bool, contrast: bool) -> [u32; 8] {
        match (self, dark, contrast) {
            (Self::Relief, false, false) => [
                0x1a1d21, 0x4f565e, 0xf6f7f9, 0xe4e8eb, 0xf3f5f7, 0xdadddf, 0x0b644a, 0x11865f,
            ],
            (Self::Relief, true, false) => [
                0xf4f5f7, 0xb8bfc7, 0x1a1c20, 0x1c1e22, 0x25282d, 0x41454a, 0x72e1b9, 0x22ac7c,
            ],
            (Self::Glass, false, false) => [
                0x1a1d21, 0x4f565e, 0xf1f3f5, 0xe6e9ec, 0xfefefe, 0xe1e4e6, 0x0b644a, 0x11865f,
            ],
            (Self::Glass, true, false) => [
                0xf4f5f7, 0xb8bfc7, 0x16181b, 0x191b20, 0x27292d, 0x434549, 0x72e1b9, 0x22ac7c,
            ],
            (_, false, true) => [
                0x111114, 0x30383a, 0xeef1f2, 0xdce4e3, 0xffffff, 0x697575, 0x004a31, 0x076648,
            ],
            (_, true, true) => [
                0xffffff, 0xf1f5f4, 0x0c1012, 0x23292b, 0x171b1e, 0xa7b9b3, 0x8fffd7, 0x67edbc,
            ],
        }
    }

    fn resolve(self, kind: Finish, dark: bool, comfort: Comfort) -> Hsla {
        if self == Self::Glass {
            return glass_surface(kind, dark, comfort.opaque || comfort.contrast);
        }
        // The soft theme never depends on the user's transparency preference.
        // High contrast uses hard edges rather than relying on a shadow pair.
        let [_, _, canvas, pad, face, _, _, _] = self.colors(dark, comfort.contrast);
        let tone = |light, night| if dark { night } else { light };
        rgb(match kind {
            Finish::Control if comfort.contrast => face,
            Finish::Control => tone(0xedf0f3, 0x2d3035),
            Finish::Track => pad,
            Finish::Selection => face,
            Finish::Highlight => tone(0xe8ebef, 0x30343a),
            Finish::Pressed => tone(0xe0e4e9, 0x202327),
            Finish::Sidebar => {
                if comfort.contrast {
                    canvas
                } else {
                    tone(0xedf0f3, 0x202327)
                }
            }
            Finish::Toolbar => canvas,
            Finish::Popover | Finish::Overlay => face,
            Finish::Badge => 0x121820,
            Finish::Primary => tone(0x076648, 0x67edbc),
        })
        .into()
    }
}

#[cfg(feature = "snapshots")]
thread_local! { static GLASS_REQUESTS: std::cell::Cell<usize> = const {std::cell::Cell::new(0)}; }
#[cfg(feature = "snapshots")]
pub(crate) fn take_glass_requests() -> usize {
    GLASS_REQUESTS.replace(0)
}

fn glass_surface(kind: Finish, dark: bool, opaque: bool) -> Hsla {
    // Same kind numbers as third_party/glass. Fractions are exactly representable
    // and remain stable through GPUI opacity multiplication and clipping.
    if opaque {
        let (light, night) = match kind {
            Finish::Track => (0xe6e9ec, 0x191b20),
            Finish::Selection | Finish::Pressed => (0xffffff, 0x42454b),
            Finish::Sidebar | Finish::Toolbar => (0xedf1f5, 0x272a30),
            Finish::Badge => (0x182029, 0x121820),
            Finish::Primary => (0x076648, 0x67edbc),
            Finish::Highlight => (0xf0f2f4, 0x31353b),
            Finish::Control | Finish::Popover | Finish::Overlay => (0xfefefe, 0x303339),
        };
        return rgb(if dark { night } else { light }).into();
    }
    #[cfg(feature = "snapshots")]
    GLASS_REQUESTS.set(GLASS_REQUESTS.get() + 1);
    // A standalone notification has no in-window scene to refract. Leave room
    // for its native blurred backdrop without fading text or controls.
    let alpha = match (kind, dark) {
        (Finish::Overlay, false) => 0.80,
        (Finish::Overlay, true) => 0.84,
        _ => 0.999,
    };
    hsla(
        (432. + kind as u8 as f32) / 1024.,
        137. / 1024.,
        if dark { 0.375 } else { 0.875 },
        alpha,
    )
}
impl Kit {
    pub fn liquid(&self) -> bool {
        self.theme == Theme::Glass && !self.comfort.opaque && !self.comfort.contrast
    }

    // Preserve the same semantic marker on both GPUs. The lightness channel
    // carries independent lift progress, never a thresholded press flag.
    pub(crate) fn lens_material(&self, lift: f32, white: bool) -> Hsla {
        if !self.liquid() {
            return if white {
                self.handle_material(false)
            } else {
                self.surface(Finish::Selection)
            };
        }
        let dark = self.m.dark && !white;
        if lift <= 0.0 {
            return glass_surface(Finish::Selection, dark, false);
        }
        let mut lens = glass_surface(Finish::Pressed, dark, false);
        lens.l = (if dark { 0.125 } else { 0.625 }) + lift.clamp(0., 1.) * 0.25;
        lens
    }

    pub(crate) fn native_control(
        &self,
        id: &str,
        kind: crate::gallery::ControlKind,
        value: f32,
        pressed: bool,
    ) -> Option<Div> {
        self.gallery.control(id, kind, value, pressed)
    }
    // The quick panel has its own opaque sheet and track in Gallery.
    // Set these once per render so its menus and secondary tabs agree too.
    pub(crate) fn use_panel_palette(&mut self) {
        if self.theme != Theme::Relief || self.comfort.contrast {
            return;
        }
        self.quick_panel = true;
        let [bg, face, pad, sub, line] = if self.m.dark {
            [0x25282d, 0x25282d, 0x3a3f46, 0xb8bfc7, 0x41454a]
        } else {
            [0xf3f5f7, 0xf3f5f7, 0xe3e6e9, 0x4f565e, 0xdadddf]
        }
        .map(rgb);
        self.bg = bg;
        self.face = face;
        self.pad = pad;
        self.sub = sub;
        self.line = line;
    }

    pub fn surface(&self, kind: Finish) -> Hsla {
        if self.quick_panel {
            match kind {
                Finish::Control | Finish::Track => return self.pad.into(),
                Finish::Toolbar => return self.bg.into(),
                Finish::Selection => {
                    return rgb(if self.m.dark { 0x373a40 } else { 0xf9fafc }).into();
                }
                _ => {}
            }
        }
        self.theme.resolve(kind, self.m.dark, self.comfort)
    }
    pub(crate) fn handle_material(&self, raised: bool) -> Hsla {
        if self.theme == Theme::Relief {
            // The light face remains legible on both a graphite groove and a green track.
            return rgb(0xffffff).into();
        }
        self.theme.resolve(
            if raised {
                Finish::Pressed
            } else {
                Finish::Selection
            },
            false,
            self.comfort,
        )
    }
    pub fn primary_ink(&self) -> Rgba {
        rgb(if self.m.dark { 0x042a1c } else { 0xffffff })
    }
    pub fn backdrop(&self, panel: bool) -> Div {
        let radius = if panel {
            crate::panel::CORNER_RADIUS
        } else {
            0.
        };
        let mut d = div()
            .absolute()
            .inset_0()
            .size_full()
            .rounded(ui(radius))
            .overflow_hidden()
            .bg(self.bg);
        if self.theme == Theme::Glass && !self.comfort.opaque && !self.comfort.contrast {
            d = d.child(self.ambient_image(panel).size_full().rounded(ui(radius)));
        }
        d
    }

    pub(crate) fn ambient_image(&self, panel: bool) -> Img {
        img(ambient(self.m.dark, panel)).object_fit(ObjectFit::Fill)
    }
}

// Normalized radial lights, sampled once. Only the window background is
// tinted here. Text, feedback and user thumbnails retain their own colors.
fn ambient_pixel(dark: bool, panel: bool, x: f32, y: f32) -> [u8; 3] {
    let [_, _, bg, ..] = Theme::Glass.colors(dark, false);
    let channels = |c: u32| [(c >> 16) as f32, ((c >> 8) & 255) as f32, (c & 255) as f32];
    let mut pixel = channels(bg);
    let mut light = |cx: f32, cy: f32, rx: f32, ry: f32, tint, strength| {
        let distance = ((x - cx) / rx).hypot((y - cy) / ry);
        let alpha = (1. - distance).max(0.) * strength;
        for (p, c) in pixel.iter_mut().zip(channels(tint)) {
            *p += (c - *p) * alpha;
        }
    };
    if panel {
        light(
            0.14,
            0.,
            0.75,
            0.60,
            if dark { 0x72839f } else { 0xacc0d1 },
            if dark { 0.11 } else { 0.19 },
        );
        light(
            0.92,
            1.,
            0.80,
            0.56,
            if dark { 0x649986 } else { 0x8acbb1 },
            0.12,
        );
    } else {
        let top = if dark { 0x202b2b } else { 0xe2eee9 };
        light(0.87, 1.13, 0.464, 0.384, top, 1.);
        light(
            0.03,
            0.98,
            0.3034,
            0.7844,
            if dark { 0x1e2a2b } else { 0xdce9e7 },
            1.,
        );
        light(0.85, 0., 0.315, 0.3225, top, 1.);
        light(
            0.08,
            0.07,
            0.315,
            0.525,
            if dark { 0x30353e } else { 0xd4dbe4 },
            1.,
        );
    }
    pixel.map(|n| n.round() as u8)
}

// A small continuous field in normalized view coordinates provides an actual
// backdrop on Windows and macOS. This never samples other windows or the desktop.
fn ambient(dark: bool, panel: bool) -> Arc<Image> {
    static IMAGES: [OnceLock<Arc<Image>>; 4] = [const { OnceLock::new() }; 4];
    IMAGES[dark as usize + 2 * panel as usize]
        .get_or_init(|| {
            let mut data = Vec::with_capacity(288 * 208 * 3);
            for y in 0..208 {
                for x in 0..288 {
                    data.extend(ambient_pixel(dark, panel, x as f32 / 287., y as f32 / 207.));
                }
            }
            let mut buf = Vec::new();
            {
                let mut writer = png::Encoder::new(&mut buf, 288, 208);
                writer.set_color(png::ColorType::Rgb);
                writer.set_depth(png::BitDepth::Eight);
                writer
                    .write_header()
                    .unwrap()
                    .write_image_data(&data)
                    .unwrap();
            }
            Arc::new(Image::from_bytes(ImageFormat::Png, buf))
        })
        .clone()
}

#[cfg(test)]
mod tests {
    use super::{Comfort, Finish, Theme, glass_surface};
    const ROLES: [Finish; 11] = [
        Finish::Control,
        Finish::Track,
        Finish::Selection,
        Finish::Pressed,
        Finish::Sidebar,
        Finish::Toolbar,
        Finish::Popover,
        Finish::Badge,
        Finish::Primary,
        Finish::Highlight,
        Finish::Overlay,
    ];
    #[test]
    fn material_keys_survive_nested_opacity_and_fallback_is_opaque() {
        for (index, k) in ROLES.into_iter().enumerate() {
            for d in [false, true] {
                let key = glass_surface(k, d, false).opacity(0.5);
                assert_eq!(key.h * 1024., 432. + index as f32);
                assert_eq!(key.s * 1024., 137.);
                assert!(glass_surface(k, d, true).is_opaque());
            }
        }
    }
    #[test]
    fn notification_glass_keeps_backdrop_visible_only_when_transparency_is_allowed() {
        for dark in [false, true] {
            let overlay = |theme: Theme, opaque, contrast| {
                theme.resolve(
                    Finish::Overlay,
                    dark,
                    Comfort {
                        opaque,
                        contrast,
                        still: false,
                    },
                )
            };
            let glass = overlay(Theme::Glass, false, false);
            assert_eq!(glass.h * 1024., 442.);
            assert_eq!(glass.a, if dark { 0.84 } else { 0.80 });
            assert!(overlay(Theme::Glass, true, false).is_opaque());
            assert!(overlay(Theme::Glass, false, true).is_opaque());
            assert!(overlay(Theme::Relief, false, false).is_opaque());
        }
    }
    #[test]
    fn relief_never_requests_a_backdrop_or_shader() {
        for dark in [false, true] {
            for kind in ROLES {
                let normal = Theme::Relief.resolve(kind, dark, Comfort::default());
                assert!(normal.is_opaque());
                assert_ne!(normal.s, 137. / 1024.);
                for opaque in [false, true] {
                    for contrast in [false, true] {
                        let c = Comfort {
                            opaque,
                            contrast,
                            still: false,
                        };
                        let soft = Theme::Relief.resolve(kind, dark, c);
                        assert!(soft.is_opaque());
                        if !contrast {
                            assert_eq!(soft, normal);
                        }
                        let glass = Theme::Glass.resolve(kind, dark, c);
                        assert_eq!(glass.is_opaque(), opaque || contrast);
                    }
                }
            }
        }
    }

    #[test]
    fn gallery_light_and_dark_have_distinct_papers_but_share_ink_and_jade() {
        for (dark, window, paper, glass_window, glass_paper, fill) in [
            (false, 0xf6f7f9, 0xf3f5f7, 0xf1f3f5, 0xfefefe, 0x11865f),
            (true, 0x1a1c20, 0x25282d, 0x16181b, 0x27292d, 0x22ac7c),
        ] {
            let relief = Theme::Relief.colors(dark, false);
            let glass = Theme::Glass.colors(dark, false);
            assert_eq!([relief[2], relief[4]], [window, paper]);
            assert_eq!([glass[2], glass[4]], [glass_window, glass_paper]);
            assert_eq!(relief[7], fill);
            for role in [0, 1, 6, 7] {
                assert_eq!(glass[role], relief[role]);
            }
        }
    }

    #[test]
    fn window_and_panel_light_stay_neutral_while_feedback_stays_green() {
        let spread = |[r, g, b]: [u8; 3]| r.max(g).max(b) - r.min(g).min(b);
        for dark in [false, true] {
            for panel in [false, true] {
                for y in 0..=20 {
                    for x in 0..=20 {
                        let light =
                            super::ambient_pixel(dark, panel, x as f32 / 20., y as f32 / 20.);
                        assert!(spread(light) <= 18, "{light:?}");
                    }
                }
            }
            for theme in [Theme::Glass, Theme::Relief] {
                let colors = theme.colors(dark, false);
                for c in &colors[..6] {
                    let [_, r, g, b] = c.to_be_bytes();
                    assert!(spread([r, g, b]) <= 18);
                }
                let [_, r, g, b] = colors[7].to_be_bytes();
                assert!(g > b && b > r && g - r > 90);
            }
        }
    }

    #[test]
    fn text_contrast() {
        let luma = |c: u32| {
            let f = |shift: u32| {
                let v = ((c >> shift) & 255) as f32 / 255.;
                if v < 0.04045 {
                    v / 12.92
                } else {
                    ((v + 0.055) / 1.055).powf(2.4)
                }
            };
            f(16) * 0.2126 + f(8) * 0.7152 + f(0) * 0.0722
        };
        let verify = |fg, bg| {
            let (a, b) = (luma(fg), luma(bg));
            assert!(
                (a.max(b) + 0.05) / (a.min(b) + 0.05) >= 4.5,
                "{fg:x} on {bg:x}"
            );
        };
        for theme in [Theme::Relief, Theme::Glass] {
            for dark in [false, true] {
                for contrast in [false, true] {
                    let [ink, sub, window, tile, card, _, accent, _] = theme.colors(dark, contrast);
                    for bg in [window, tile, card] {
                        for fg in [ink, sub, accent] {
                            verify(fg, bg);
                        }
                    }
                }
            }
        }
        for (fg, bg) in [
            (0xffffff, 0x076648),
            (0x042a1c, 0x67edbc),
            (0x0b644a, 0xe6f2ee),
            (0x72e1b9, 0x253b36),
            (0x4f565e, 0xe3e6e9),
            (0xb8bfc7, 0x3a3f46),
        ] {
            verify(fg, bg);
        }
    }
}
