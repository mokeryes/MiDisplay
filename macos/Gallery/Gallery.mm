// The same UiUi controls as the Gallery prototype, rendered into a small
// window-local IOSurface atlas. GPUI owns input, clipping and z-order.
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include "Metal/LayerRenderer.h"
#include "Metal/RenderContext.h"
#include "UiUi/Application/Application.h"
#include "GalleryControls.h"
#include <map>
#include <set>

namespace {
struct Item {
    uint64_t key;
    double x, y, width, height, value;
    int32_t kind, pressed;
    bool operator==(const Item&) const = default;
};
static_assert(sizeof(Item) == 56);

struct Target final : ipr::metal::RenderOutput {
    id<MTLTexture> texture = nil;
    bool ready = false;
    void render(ipr::metal::RenderContext&, const std::function<void(id<MTLTexture>)>& draw) override {
        draw(texture);
        ready = true;
    }
};

struct Gallery {
    id<MTLDevice> device;
    std::shared_ptr<Target> output = std::make_shared<Target>();
    std::shared_ptr<uiui::WindowScene> scene = std::make_shared<uiui::WindowScene>();
    std::shared_ptr<uiui::Window> win = std::make_shared<uiui::Window>();
    std::shared_ptr<uiui::View> root = std::make_shared<uiui::View>();
    std::map<uint64_t, std::shared_ptr<uiui::View>> controls;
    std::unique_ptr<ipr::metal::LayerRenderer> renderer;
    CVPixelBufferPoolRef pool = nullptr;
    int width = 0, height = 0;
    std::map<uint64_t, Item> prior;
    double lastChange = 0;
    double scale = 0;
    bool dark = false;

    explicit Gallery(id<MTLDevice> gpu) : device(gpu) {
        scene->layer()->setBackgroundColor({0, 0, 0, 0});
        scene->setMediaTimeSource([] { return CACurrentMediaTime(); });
        win->addSubview(root);
        scene->addWindow(win);
        win->makeKeyAndVisible();
        renderer = std::make_unique<ipr::metal::LayerRenderer>(device);
        renderer->setOutput(output);
        renderer->setLayer(scene->layer());
        // IPR and GPUI have separate command queues. Never publish an atlas
        // with an unfinished write. Idle views reuse the last frame in Rust.
        renderer->setWaitsForCompletion(true);
    }
    ~Gallery() {
        renderer->setOutput(nullptr);
        renderer.reset();
        if (pool) CVPixelBufferPoolRelease(pool);
    }

    bool configure(int w, int h, double s, bool night) {
        if (!pool || w != width || h != height) {
            NSDictionary *attrs = @{
                (id)kCVPixelBufferWidthKey:@(w), (id)kCVPixelBufferHeightKey:@(h),
                (id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_32BGRA),
                (id)kCVPixelBufferIOSurfacePropertiesKey:@{},
                (id)kCVPixelBufferMetalCompatibilityKey:@YES
            };
            CVPixelBufferPoolRef next = nullptr;
            if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)attrs, &next)) return false;
            if (pool) CVPixelBufferPoolRelease(pool);
            pool = next;
        }
        if (dark != night || scale != s) {
            uiui::TraitCollection traits;
            traits.userInterfaceStyle = night ? uiui::UserInterfaceStyle::Dark : uiui::UserInterfaceStyle::Light;
            traits.userInterfaceLevel = uiui::UserInterfaceLevel::Base;
            traits.accessibilityContrast = uiui::AccessibilityContrast::Normal;
            traits.displayScale = s;
            traits.userInterfaceIdiom = uiui::UserInterfaceIdiom::Mac;
            traits.horizontalSizeClass = traits.verticalSizeClass = uiui::UserInterfaceSizeClass::Regular;
            traits.preferredContentSizeCategory = uiui::ContentSizeCategory::Large;
            traits.legibilityWeight = uiui::LegibilityWeight::Regular;
            traits.layoutDirection = uiui::TraitEnvironmentLayoutDirection::LeftToRight;
            scene->setTraitCollection(traits);
            renderer->setRenderScale(s);
            // The lens reads straight RGB even in transparent gaps. Supply
            // the Gallery card color as a removable premultiplied matte.
            // GPUI removes it from unoccluded pixels before compositing.
            root->setBackgroundColor(night ? uiui::Color{.152f,.166f,.181f,64.f/255}
                                           : uiui::Color{1,1,1,64.f/255});
            prior.clear();
        }
        if (scale != s || width != w || height != h) {
            const ipr::Rect bounds{0, 0, w/s, h/s};
            root->setFrame(bounds);
            win->setFrame(bounds);
            scene->setBounds(bounds);
        }
        width = w; height = h; scale = s; dark = night;
        return true;
    }

    CVPixelBufferRef draw(const Item *items, size_t n, bool motion, int *more) {
        const double now = CACurrentMediaTime();
        std::set<uint64_t> visible;
        for (size_t i=0; i<n; ++i) {
            const auto& item = items[i];
            visible.insert(item.key);
            auto cached = prior.find(item.key);
            if (cached != prior.end() && cached->second == item) continue;
            lastChange = now;
            prior[item.key] = item;
            auto& view = controls[item.key];
            const bool animate = motion && bool(view);
            if (!view) {
                view = md::makeControl(item.kind);
                if (!view) { controls.erase(item.key); return nullptr; }
                root->addSubview(view);
            }
            const double inset = item.kind == md::Toggle ? 0. : item.height / 28.;
            md::updateControl(view, item.kind, {item.x, item.y + inset, item.width, item.height - 2*inset},
                              item.value, item.pressed, true, animate, dark);
        }
        for (auto it=controls.begin(); it != controls.end();) {
            if (visible.contains(it->first)) { ++it; continue; }
            prior.erase(it->first);
            it->second->removeFromSuperview();
            it = controls.erase(it);
        }
        scene->update(uiui::UpdateInfo{now, now + 1./120.});
        CVPixelBufferRef pixel = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &pixel)) return nullptr;
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                        width:width height:height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite;
        desc.storageMode = MTLStorageModeShared;
        output->texture = [device newTextureWithDescriptor:desc iosurface:CVPixelBufferGetIOSurface(pixel) plane:0];
        output->ready = false;
        try {
            if (output->texture) {
                renderer->setNeedsRedraw();
                renderer->renderIfNeeded();
            }
        } catch (...) {
            output->texture = nil;
            CVPixelBufferRelease(pixel);
            throw;
        }
        output->texture = nil;
        if (!output->ready) { CVPixelBufferRelease(pixel); return nullptr; }
        // A hidden window must never retain a display link. Bound any
        // redundant requests after the final 220 ms hold + spring tail.
        *more = motion && now - lastChange < 1.25 &&
                (scene->hasPendingUpdates() || renderer->needsRedraw());
        return pixel;
    }
};
}

#define MDG_EXPORT extern "C" __attribute__((visibility("default")))
MDG_EXPORT void* MDGCreate() noexcept {
    @autoreleasepool {
        if (![NSThread isMainThread]) return nullptr;
        try {
            id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
            return gpu ? new Gallery(gpu) : nullptr;
        } catch (...) { return nullptr; }
    }
}

MDG_EXPORT CVPixelBufferRef MDGDraw(void *handle, const Item *items, size_t count,
    int w, int h, double scale, int dark, int motion, int *more) noexcept {
    @autoreleasepool {
        if (!handle || !items || !count || !more || w<=0 || h<=0 || w>8192 || h>8192 ||
            !(scale>0) || ![NSThread isMainThread]) return nullptr;
        try {
            auto& gallery = *static_cast<Gallery*>(handle);
            bool animate = motion && gallery.dark == bool(dark) && gallery.scale == scale;
            if (gallery.configure(w, h, scale, dark)) return gallery.draw(items, count, animate, more);
        } catch (...) {}
        return nullptr;
    }
}

MDG_EXPORT void MDGDestroy(void *handle) noexcept {
    @autoreleasepool { delete static_cast<Gallery*>(handle); }
}
