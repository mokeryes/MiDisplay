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

pub(crate) fn surface(kind: u8, dark: bool, opaque: bool) -> Hsla {
    // Same kind numbers as third_party/glass. Fractions are exactly representable
    // and remain stable through GPUI opacity multiplication and clipping.
    if opaque {
        let (light, night) = match kind {
            1 => (0xe2e9e7, 0x13181a),
            2 | 3 => (0xffffff, 0x41534e),
            4 | 5 => (0xeaf2f0, 0x20292a),
            7 => (0x11372e, 0x0a2822),
            8 => (0x076648, 0x67edbc),
            9 => (0xd5f5e9, 0x1b4538),
            _ => (0xffffff, 0x303638),
        };
        return rgb(if dark { night } else { light }).into();
    }
    debug_assert!(kind <= 10);
    hsla(
        (432. + kind as f32) / 1024.,
        137. / 1024.,
        if dark { 0.16 } else { 0.94 },
        0.999,
    )
}
impl Kit {
    pub fn glass(&self, kind: u8) -> Hsla {
        surface(kind, self.m.dark, self.comfort.opaque)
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
        if !self.comfort.opaque {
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
            let mut data = Vec::with_capacity(288 * 208 * 3);
            for y in 0..208 {
                for x in 0..288 {
                    let u = x as f32 / 287.;
                    let v = y as f32 / 207.;
                    let mut pixel = if dark {
                        [20., 24., 27.]
                    } else {
                        [240., 244., 245.]
                    };
                    let mut glow = |cx: f32, cy: f32, rx: f32, ry: f32, alpha: f32, c: [f32; 3]| {
                        let dist = ((u - cx) / rx).powi(2) + ((v - cy) / ry).powi(2);
                        let t = (1. - dist).max(0.).powi(2) * alpha;
                        for (p, k) in pixel.iter_mut().zip(c) {
                            *p += t * (k - *p);
                        }
                    };
                    let jade = if dark {
                        [0., 121., 91.]
                    } else {
                        [53., 216., 170.]
                    };
                    glow(
                        0.02,
                        0.14,
                        if panel { 0.87 } else { 0.36 },
                        0.8,
                        0.29,
                        [105., 151., 178.],
                    );
                    glow(
                        0.04,
                        0.89,
                        if panel { 1.05 } else { 0.49 },
                        0.74,
                        0.39,
                        jade,
                    );
                    glow(0.9, -0.08, 0.38, 0.46, 0.28, jade);
                    glow(0.92, 1.07, 0.87, 0.39, 0.21, jade);
                    data.extend(pixel.map(|n| n.round() as u8));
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
    use super::surface;
    #[test]
    fn material_keys_survive_nested_opacity_and_fallback_is_opaque() {
        for k in 0..=10 {
            for d in [false, true] {
                let key = surface(k, d, false).opacity(0.5);
                assert_eq!(key.h * 1024., 432. + k as f32);
                assert_eq!(key.s * 1024., 137.);
                assert!(surface(k, d, true).is_opaque());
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
        ] {
            let (a, b) = (luma(fg), luma(bg));
            assert!(
                (a.max(b) + 0.05) / (a.min(b) + 0.05) >= 4.5,
                "{fg:x} on {bg:x}"
            );
        }
    }
}
