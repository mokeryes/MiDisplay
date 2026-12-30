//! Feed the Gallery's UiUi controls into GPUI's existing Metal scene.
//! No native sibling windows, event hooks or application state cross this ABI.
//! On Windows, macOS 13 and inaccessible Metal devices the Kit uses the
//! shared optical shader and GPUI spring implementation instead.
#[cfg(target_os = "macos")]
pub(crate) use apple::{Frame, Host};

/// Shared with GalleryControls.h. Both slider tints reuse one native control.
#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub(crate) enum ControlKind {
    Toggle = 6,
    Slider = 7,
    MutedSlider = 8,
}

#[cfg(not(target_os = "macos"))]
#[derive(Default, Clone)]
pub(crate) struct Frame;
#[cfg(not(target_os = "macos"))]
pub(crate) type Host = Frame;
#[cfg(not(target_os = "macos"))]
impl Frame {
    pub fn begin(&mut self, _: &crate::kit::Kit, _: f32) -> Frame {
        Frame
    }
    pub fn control(&self, _: &str, _: ControlKind, _: f32, _: bool) -> Option<gpui::Div> {
        None
    }
}

#[cfg(target_os = "macos")]
mod apple {
    use super::ControlKind;
    use crate::kit::Kit;
    use gpui::{prelude::*, *};
    use objc2_core_foundation::CFRetained;
    use objc2_core_video::CVPixelBuffer;
    use std::{
        cell::{Cell, OnceCell, RefCell},
        ffi::{CString, c_void},
        hash::{DefaultHasher, Hash, Hasher},
        path::PathBuf,
        ptr::NonNull,
        rc::Rc,
        sync::OnceLock,
        time::Instant,
    };

    // Layout shared with macos/Gallery/Gallery.mm.
    #[repr(C)]
    #[derive(PartialEq, Clone, Copy)]
    struct Item {
        key: u64,
        x: f64,
        y: f64,
        width: f64,
        height: f64,
        value: f64,
        kind: i32,
        pressed: i32,
    }
    const _: () = assert!(std::mem::size_of::<Item>() == 56);
    type Image = CFRetained<CVPixelBuffer>;
    type Create = unsafe extern "C" fn() -> *mut c_void;
    type Destroy = unsafe extern "C" fn(*mut c_void);
    type Draw = unsafe extern "C" fn(
        *mut c_void,
        *const Item,
        usize,
        i32,
        i32,
        f64,
        i32,
        i32,
        *mut i32,
    ) -> *mut CVPixelBuffer;
    struct Api {
        create: Create,
        destroy: Destroy,
        draw: Draw,
    }

    fn library() -> Option<PathBuf> {
        #[cfg(feature = "snapshots")]
        if let Some(test) = std::env::var_os("MIDISPLAY_GALLERY_TEST_LIB") {
            return Some(PathBuf::from(test));
        }
        let exe = std::env::current_exe().ok()?;
        let bin = exe.parent()?;
        if bin.file_name()? != "MacOS" {
            return None;
        }
        Some(bin.parent()?.join("Frameworks/libMiDisplayGallery.dylib"))
    }
    fn load() -> Option<Api> {
        let path = CString::new(library()?.as_os_str().as_encoded_bytes()).ok()?;
        // SAFETY: sysctl writes at most len bytes. Use the product version
        // because the gallery module targets macOS 14, the host targets 13.
        unsafe {
            let mut version = [0u8; 64];
            let mut len = version.len();
            if libc::sysctlbyname(
                c"kern.osproductversion".as_ptr(),
                version.as_mut_ptr().cast(),
                &mut len,
                std::ptr::null_mut(),
                0,
            ) != 0
                || std::str::from_utf8(&version)
                    .ok()?
                    .split('.')
                    .next()?
                    .parse::<u32>()
                    .ok()?
                    < 14
            {
                return None;
            }
            // Fixed bundle path. Keep the module loaded for the process lifetime.
            let lib = NonNull::new(libc::dlopen(
                path.as_ptr(),
                libc::RTLD_LOCAL | libc::RTLD_NOW,
            ))?;
            let sym = |name: &std::ffi::CStr| {
                NonNull::new(libc::dlsym(lib.as_ptr(), name.as_ptr())).map(|p| p.as_ptr())
            };
            Some(Api {
                create: std::mem::transmute::<*mut c_void, Create>(sym(c"MDGCreate")?),
                destroy: std::mem::transmute::<*mut c_void, Destroy>(sym(c"MDGDestroy")?),
                draw: std::mem::transmute::<*mut c_void, Draw>(sym(c"MDGDraw")?),
            })
        }
    }

    #[derive(Clone, PartialEq)]
    struct Atlas {
        width: i32,
        height: i32,
        scale: f64,
        dark: bool,
        motion: bool,
        items: Vec<Item>,
    }
    struct Native {
        api: &'static Api,
        ptr: NonNull<c_void>,
        cache: RefCell<Option<(Atlas, Image)>>,
        failed: Cell<bool>,
    }
    impl Drop for Native {
        fn drop(&mut self) {
            // SAFETY: unique handle, confined to GPUI's main thread by Rc.
            unsafe {
                (self.api.destroy)(self.ptr.as_ptr());
            }
        }
    }
    impl Native {
        fn new() -> Option<Self> {
            static API: OnceLock<Option<Api>> = OnceLock::new();
            let api = API.get_or_init(load).as_ref()?;
            // SAFETY: the returned +1 handle is owned by this Native.
            let ptr = NonNull::new(unsafe { (api.create)() })?;
            Some(Self {
                api,
                ptr,
                cache: RefCell::default(),
                failed: Cell::default(),
            })
        }
        fn draw(&self, a: &Atlas, w: &mut Window) -> Option<Image> {
            if let Some((prior, image)) = self.cache.borrow().as_ref()
                && prior == a
            {
                return Some(image.clone());
            }
            let mut more = 0;
            let timer = std::env::var_os("MIDISPLAY_PROFILE").map(|_| Instant::now());
            // SAFETY: MDGDraw synchronously reads this slice and transfers
            // ownership of one BGRA pixel buffer on success.
            let ptr = unsafe {
                (self.api.draw)(
                    self.ptr.as_ptr(),
                    a.items.as_ptr(),
                    a.items.len(),
                    a.width,
                    a.height,
                    a.scale,
                    a.dark.into(),
                    a.motion.into(),
                    &mut more,
                )
            };
            if let Some(t) = timer {
                eprintln!(
                    "profile gallery count={} pixels={}x{} more={more} time_us={}",
                    a.items.len(),
                    a.width,
                    a.height,
                    t.elapsed().as_micros()
                );
            }
            let Some(ptr) = NonNull::new(ptr) else {
                self.failed.set(true);
                w.request_animation_frame();
                return None;
            };
            // SAFETY: MDGDraw returned a retained CVPixelBuffer.
            let image = unsafe { CFRetained::from_raw(ptr) };
            if more != 0 {
                self.cache.borrow_mut().take();
                w.request_animation_frame();
            } else {
                *self.cache.borrow_mut() = Some((a.clone(), image.clone()));
            }
            Some(image)
        }
    }
    #[derive(Default)]
    pub(crate) struct Host(Rc<OnceCell<Option<Native>>>);
    #[derive(Clone, Default)]
    pub(crate) struct Frame(Option<Rc<RefCell<Batch>>>);
    struct Batch {
        native: Rc<OnceCell<Option<Native>>>,
        atlas: Atlas,
        image: Option<Image>,
    }
    impl Host {
        #[cfg(feature = "snapshots")]
        pub(crate) fn ready(&self) -> bool {
            matches!(self.0.get(),Some(Some(n)) if !n.failed.get() && n.cache.borrow().is_some())
        }
        pub fn begin(&mut self, k: &Kit, scale: f32) -> Frame {
            if !k.liquid() || k.still() || !scale.is_finite() || scale <= 0. {
                if self.0.get().is_some() {
                    self.0 = Rc::default();
                }
                return Frame::default();
            }
            Frame(Some(Rc::new(RefCell::new(Batch {
                native: self.0.clone(),
                atlas: Atlas {
                    width: 0,
                    height: 0,
                    scale: scale.into(),
                    dark: k.m.dark,
                    motion: !k.still(),
                    items: Vec::new(),
                },
                image: None,
            }))))
        }
    }
    impl Frame {
        pub fn control(
            &self,
            id: &str,
            kind: ControlKind,
            value: f32,
            pressed: bool,
        ) -> Option<Div> {
            let batch = self.0.clone()?;
            // Only allocate an IPR renderer for windows that actually use
            // a live control. Rulers, notices and HUDs never need one.
            {
                let b = batch.borrow();
                let native = b.native.get_or_init(Native::new).as_ref()?;
                if native.failed.get() {
                    return None;
                }
            }
            let mut hasher = DefaultHasher::new();
            (id, kind == ControlKind::Toggle).hash(&mut hasher);
            let key = hasher.finish();
            // GPUI prepaints all visible controls before paint. Pack those
            // rectangles only, with guard pixels for the lifted thumb/shadow.
            let layer = canvas(
                move |bounds, w, _| {
                    if !w.content_mask().bounds.intersects(&bounds)
                        || bounds.size.width <= px(0.)
                        || bounds.size.height <= px(0.)
                    {
                        return None;
                    }
                    let mut b = batch.borrow_mut();
                    let a = &mut b.atlas;
                    let s = a.scale;
                    let pad = (10. * s).ceil() as i32;
                    let width = (f64::from(f32::from(bounds.size.width)) * s).round() as i32;
                    let height = (f64::from(f32::from(bounds.size.height)) * s).round() as i32;
                    let y = a.height;
                    a.items.push(Item {
                        key,
                        x: pad as f64 / s,
                        y: (y + pad) as f64 / s,
                        width: width as f64 / s,
                        height: height as f64 / s,
                        value: value.clamp(0., 1.).into(),
                        kind: kind as i32,
                        pressed: pressed.into(),
                    });
                    a.width = a.width.max(width + 2 * pad);
                    a.height += height + 2 * pad;
                    b.image = None;
                    let tile = bounds.dilate(px((pad as f64 / s) as f32));
                    Some((batch.clone(), tile, px((y as f64 / s) as f32)))
                },
                |_, slot, w, _| {
                    let Some((batch, tile, offset)) = slot else {
                        return;
                    };
                    let mut b = batch.borrow_mut();
                    if b.image.is_none()
                        && let Some(Some(native)) = b.native.get()
                    {
                        b.image = native.draw(&b.atlas, w);
                    }
                    let Some(image) = b.image.clone() else {
                        return;
                    };
                    let a = &b.atlas;
                    let destination = Bounds::new(
                        point(tile.origin.x, tile.origin.y - offset),
                        size(
                            px(a.width as f32 / a.scale as f32),
                            px(a.height as f32 / a.scale as f32),
                        ),
                    );
                    w.with_content_mask(Some(ContentMask { bounds: tile }), |w| {
                        w.paint_surface(destination, image)
                    });
                },
            );
            Some(
                div()
                    .absolute()
                    .inset_0()
                    .child(layer.absolute().inset_0().size_full()),
            )
        }
    }
}
