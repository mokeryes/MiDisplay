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

    // ink, secondary ink, window, recessed surface, content, separator, accent, fill
    pub fn colors(self, dark: bool, contrast: bool) -> [u32; 8] {
        match (self, dark, contrast) {
            (Self::Relief, false, false) => [
                0x222e3a, 0x485565, 0xe6ebf1, 0xd8dfe8, 0xeff3f7, 0xc8d1da, 0x056046, 0x0a7959,
            ],
            (Self::Relief, true, false) => [
                0xf3f6fa, 0xb6c0ce, 0x252931, 0x1d222a, 0x2c313b, 0x414a58, 0x75ecc1, 0x31c594,
            ],
            (Self::Glass, false, false) => [
                0x171b1d, 0x545f63, 0xf0f4f5, 0xeaf0ef, 0xffffff, 0xe1e8e6, 0x08664b, 0x11865f,
            ],
            (Self::Glass, true, false) => [
                0xf2f6f6, 0xadb9bc, 0x14181b, 0x32393c, 0x272c2f, 0x3d4547, 0x69efbf, 0x22ac7c,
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
            Finish::Control => {
                if comfort.contrast {
                    face
                } else {
                    tone(0xe7ecf2, 0x323945)
                }
            }
            Finish::Track => pad,
            Finish::Selection | Finish::Highlight => tone(0xc9e7de, 0x163f36),
            Finish::Pressed => tone(0xd7e0eb, 0x222832),
            Finish::Sidebar => {
                if comfort.contrast {
                    canvas
                } else {
                    tone(0xdde4ed, 0x20242d)
                }
            }
            Finish::Toolbar => canvas,
            Finish::Popover | Finish::Overlay => face,
            Finish::Badge => tone(0x223832, 0x172b26),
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
            Finish::Track => (0xe2e9e7, 0x13181a),
            Finish::Selection | Finish::Pressed => (0xffffff, 0x41534e),
            Finish::Sidebar | Finish::Toolbar => (0xeaf2f0, 0x20292a),
            Finish::Badge => (0x11372e, 0x0a2822),
            Finish::Primary => (0x076648, 0x67edbc),
            Finish::Highlight => (0xd5f5e9, 0x1b4538),
            Finish::Control | Finish::Popover | Finish::Overlay => (0xffffff, 0x303638),
        };
        return rgb(if dark { night } else { light }).into();
    }
    #[cfg(feature = "snapshots")]
    GLASS_REQUESTS.set(GLASS_REQUESTS.get() + 1);
    hsla(
        (432. + kind as u8 as f32) / 1024.,
        137. / 1024.,
        if dark { 0.375 } else { 0.875 },
        0.999,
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
        toggle: bool,
        value: f32,
        pressed: bool,
    ) -> Option<Div> {
        self.gallery.control(id, toggle, value, pressed)
    }
    pub fn surface(&self, kind: Finish) -> Hsla {
        self.theme.resolve(kind, self.m.dark, self.comfort)
    }
    pub(crate) fn handle_material(&self, raised: bool) -> Hsla {
        if self.theme == Theme::Relief {
            // The light face remains legible on both a graphite groove and a green track.
            return rgb(if self.m.dark { 0xd2dbe5 } else { 0xf8fbff }).into();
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
        rgb(if self.m.dark { 0x07291e } else { 0xffffff })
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
            d = d.child(
                img(ambient(self.m.dark, panel))
                    .size_full()
                    .object_fit(ObjectFit::Fill)
                    .rounded(ui(radius)),
            );
        }
        d
    }
}

// A small continuous field in normalized view coordinates provides an actual
// backdrop on Windows and macOS. This never samples other windows or the desktop.
fn ambient(dark: bool, panel: bool) -> Arc<Image> {
    static IMAGES: [OnceLock<Arc<Image>>; 4] = [const { OnceLock::new() }; 4];
    IMAGES[dark as usize + 2 * panel as usize]
        .get_or_init(|| {
            // Swift Gallery's four radial layers at its reference sizes.
            // The upper-right light is 600 × 414 points, so it covers much
            // more of a tray than a desktop. Keep one bitmap per appearance
            // and window kind. Scaling and repainting never regenerate it.
            let (w, h, edge) = if panel {
                (392., 616., 392.)
            } else {
                (1216., 802., 265.)
            };
            let jade = if dark {
                [0.01, 0.50, 0.37]
            } else {
                [0.05, 0.80, 0.59]
            };
            // Center and radii in points, peak alpha, RGB.
            let lights = [
                (0.14 * edge, 0.83 * h, 1.33 * edge, 0.61 * h, 0.44, jade),
                (
                    0.425 * edge,
                    0.145 * h,
                    1.285 * edge,
                    0.565 * h,
                    0.36,
                    [0.39, 0.55, 0.65],
                ),
                (w - 168., -7., 300., 207., 0.31, jade),
                (0.91 * w, 1.055 * h, 0.73 * w, 0.405 * h, 0.24, jade),
            ];
            let mut data = Vec::with_capacity(288 * 208 * 3);
            for y in 0..208 {
                for x in 0..288 {
                    let u = w * x as f32 / 287.;
                    let v = h * y as f32 / 207.;
                    let mut pixel = if dark {
                        [0.079, 0.093, 0.105]
                    } else {
                        [0.94, 0.955, 0.96]
                    };
                    for (cx, cy, rx, ry, peak, color) in lights {
                        let d = (((u - cx) / rx).powi(2) + ((v - cy) / ry).powi(2)).sqrt();
                        // Three opacity stops at 0, 0.5, 1 with strengths 1, 0.64, 0.
                        let falloff = if d < 0.5 {
                            1. - 0.72 * d
                        } else {
                            1.28 * (1. - d).max(0.)
                        };
                        let alpha = peak * falloff * if dark { 1. } else { 0.82 };
                        for (p, c) in pixel.iter_mut().zip(color) {
                            *p += alpha * (c - *p);
                        }
                    }
                    data.extend(pixel.map(|n| (n * 255.).round() as u8));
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
        for (fg, bg) in [
            (0x171b1d, 0xf0f4f5),
            (0x596268, 0xf0f4f5),
            (0x08664b, 0xd5f5e9),
            (0xffffff, 0x076648),
            (0xadb9bc, 0x282d30),
            (0x69efbf, 0x1b4538),
            (0x07291e, 0x67edbc),
            (0x485565, 0xd8dfe8),
            (0xb6c0ce, 0x323945),
            (0x056046, 0xc9e7de),
            (0x75ecc1, 0x163f36),
        ] {
            let (a, b) = (luma(fg), luma(bg));
            assert!(
                (a.max(b) + 0.05) / (a.min(b) + 0.05) >= 4.5,
                "{fg:x} on {bg:x}"
            );
        }
    }
}
