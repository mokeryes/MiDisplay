#pragma once

#include "UiUi/Views/Slider/Slider.h"
#include "UiUi/Views/Switch/Switch.h"
#include <algorithm>
#include <memory>

namespace md {

// Shared with gallery::ControlKind. Muting changes only the fill on the same lens.
enum ControlKind { Toggle = 6, Slider = 7, MutedSlider = 8 };

// KitGallery's Switch and Slider own the track, resting thumb and lifted
// LiquidLens. GPUI gesture handlers remain the sole source of input.
inline std::shared_ptr<uiui::View> makeControl(int kind) {
    std::shared_ptr<uiui::Control> control;
    if (kind == Toggle) control = std::make_shared<uiui::Switch>();
    else if (kind == Slider || kind == MutedSlider) control = std::make_shared<uiui::Slider>();
    else return nullptr;
    control->setUserInteractionEnabled(false);
    return control;
}

inline void updateControl(const std::shared_ptr<uiui::View>& view, int kind, ipr::Rect frame,
                          double value, bool pressed, bool enabled, bool animated, bool dark) {
    if (!view || frame.size.width <= 0 || frame.size.height <= 0) return;
    const auto control = std::static_pointer_cast<uiui::Control>(view);
    const auto accent = dark ? uiui::Color{34.f/255, 172.f/255, 124.f/255}
                             : uiui::Color{17.f/255, 134.f/255, 95.f/255};

    // The switch's internal well is always 63 × 28. Scale its entire local
    // coordinate system, including its lens, without distorting the thumb.
    // The slider uses the available width and its intrinsic height of 34.
    const bool toggle = kind == Toggle;
    const double scale = std::min({1., frame.size.height / (toggle ? 28. : 34.),
                                   frame.size.width / (toggle ? 63. : 37.)});
    const ipr::Rect bounds{0, 0, toggle ? 63. : frame.size.width / scale, toggle ? 28. : 34.};
    if (view->bounds() != bounds) view->setBounds(bounds);
    view->setCenter({frame.origin.x + frame.size.width / 2., frame.origin.y + frame.size.height / 2.});
    view->setTransform(ipr::Transform3D::scale(scale, scale));
    if (control->isEnabled() != enabled) control->setEnabled(enabled);

    std::shared_ptr<uiui::LiquidLensView> lens;
    if (toggle) {
        const auto button = std::static_pointer_cast<uiui::Switch>(view);
        // Off-state tertiaryLabel is translucent. Back only the well
        // with the Gallery card so its refracted and exposed parts agree.
        button->layer()->setCornerRadius(14.);
        button->layer()->setCornerCurve(ipr::CornerCurve::Continuous);
        button->setBackgroundColor(dark ? uiui::Color{.152f,.166f,.181f} : uiui::Color::white());
        if (button->onTintColor() != accent) button->setOnTintColor(accent);
        button->setOn(value >= .5, animated);
        lens = button->liquidLensView();
    } else {
        const auto slider = std::static_pointer_cast<uiui::Slider>(view);
        // Match the GPUI track before refraction, including the muted state.
        const auto track = dark ? uiui::Color{69.f/255, 73.f/255, 80.f/255}
                                : uiui::Color{211.f/255, 215.f/255, 220.f/255};
        const auto muted = dark ? uiui::Color{184.f/255, 191.f/255, 199.f/255}
                                : uiui::Color{79.f/255, 86.f/255, 94.f/255};
        const auto fill = kind == MutedSlider ? muted : accent;
        if (slider->minimumTrackTintColor() != fill) slider->setMinimumTrackTintColor(fill);
        if (slider->maximumTrackTintColor() != track) slider->setMaximumTrackTintColor(track);
        // Track the pointer directly. Spring only programmatic value changes.
        const float position = static_cast<float>(std::clamp(value, 0., 1.));
        if (slider->value() != position) slider->setValue(position, animated && !pressed);
        lens = slider->liquidLensView();
    }
    if (lens) lens->setLifted(pressed && enabled, animated);
}

} // namespace md
