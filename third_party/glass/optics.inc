// MiDisplay. Shared screen-space lens for Metal and D3D11 (Shader Model 4.1).
// Material recipes adapted from UiUi (Copyright (c) 2026 ktiays) and
// the IPR glass shader (Copyright (c) 2025-2026 ktiays), both under MIT.
// See THIRD_PARTY_LICENSES.md. This bounded, single-pass implementation
// targets GPUI's resolved surface, without a downsampled backdrop pyramid.
// Both render targets contain premultiplied color. The output of this function
// is straight RGBA for GPUI's SourceAlpha / OneMinusSourceAlpha blend.
#ifdef __METAL_VERSION__
#define MD_BACKDROP , texture2d<float, access::sample> substrate
#define MD_PASS , substrate
#define MD_MIX mix
#else
#define MD_BACKDROP
#define MD_PASS
#define MD_MIX lerp
#endif

bool md_kind(float4 hsla) {
    float index = hsla.x * 1024.0;
    return hsla.y == (137.0 / 1024.0) && index >= 432.0 && index <= 442.0
        && index == floor(index);
}

float4 md_fetch(float2 uv MD_BACKDROP) {
#ifdef __METAL_VERSION__
    constexpr sampler linearClamp(coord::normalized, address::clamp_to_edge, filter::linear);
    return substrate.sample(linearClamp, uv, level(0.0));
#else
    return t_sprite.SampleLevel(s_sprite, uv, 0.0);
#endif
}

// A quarter circle concentrates the bend at the boundary. Cap the amplitude,
// not the resulting UV, to avoid long bands of constant displacement at 2x.
// plan.rs reserves 34 physical pixels. Even a diagonal filter tap stays within
// 18 + sqrt(2) * 8 + 1 (bilinear footprint) of the original device pixel.
float md_bevel(float depth, float height) {
    float u = saturate(depth / max(height, 0.001));
    return 1.0 - sqrt(u * (2.0 - u));
}

// Four bilinear taps, rotated to avoid reinforcing axis-aligned edges. Keep
// the substrate premultiplied until combining it with the window background.
float4 md_blur(float2 uv, float2 texel, float radius MD_BACKDROP) {
    if (radius <= 0.0) {
        return md_fetch(uv MD_PASS);
    }
    float2 x = float2(0.894427, 0.447214) * radius * texel;
    float2 y = float2(-0.447214, 0.894427) * radius * texel;
    return (md_fetch(uv + x MD_PASS) + md_fetch(uv - x MD_PASS)
          + md_fetch(uv + y MD_PASS) + md_fetch(uv - y MD_PASS)) * 0.25;
}

float3 md_rgb(float4 sampleColor, float3 matte) {
    return sampleColor.rgb + matte * (1.0 - sampleColor.a);
}

float md_luma(float3 rgb) {
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

// Luminance roll-off followed by independent luminance and chroma gains.
float3 md_face(float3 rgb, float ceiling, float black, float white, float chroma) {
    float3 rolled = rgb * (ceiling / (ceiling + (1.0 - ceiling) * md_luma(rgb)));
    float y = md_luma(rolled);
    return black + (white - black) * y + (rolled - y) * chroma;
}

// Interior ring, directional absorption and paired vertical catchlights.
// Exterior shadows are GPUI primitives, so they do not clip at quad bounds.
float3 md_rim(float3 rgb, float2 n, float depth, float scale, float m,
              float ringDepth, bool lens, bool dark, float ringOpacity, bool overlay) {
    float d = depth / scale;
    float offset = ringDepth / scale - 2.0;
    float blur = lens ? 3.0 : 5.0;
    float ring = (2.0 / blur) * exp(-0.5 * offset * offset / (blur * blur));
    // Fade the ring before it crosses the narrow slider track.
    ring *= 1.0 - smoothstep(5.0, 14.0, d);
    float height = lens ? 1.0 : 8.0 / 15.0;
    float side = 1.0 - smoothstep(0.0, height + 0.5 / scale,
                                 lens ? abs(depth - 2.0) / scale : d);
    // Keep side absorption away from the notification's top highlight.
    float spread = lens ? -0.5 : ((dark || overlay) ? 0.258819 : -0.275637);
    float lobe = saturate((abs(n.x) - spread) / (1.0 - spread));
    float absorption = side * lobe * (lens ? 0.5 : 0.4);
    rgb *= (1.0 - ringOpacity * ring) * exp(-0.6 * absorption);
    float cosSpread = 0.173648 * (1.0 - saturate((m / scale - 96.0) / 96.0));
    float key = saturate((abs(n.y) - cosSpread) / (1.0 - cosSpread));
    float edge = 1.0 - smoothstep(0.0, 1.0 + 0.5 / scale, d);
    float light = dark && !lens ? 0.18 : 0.5;
    return MD_MIX(rgb, float3(1.0, 1.0, 1.0), light * edge * key * sqrt(key));
}

// Slider and switch lenses must preserve the color and sharp edges of the
// moving track. The wider segmented-control lens disperses light at its rim.
float3 md_lens(float2 pos, float2 texel, float2 n, float depth, float scale,
               float m, float ringDepth, float lift, bool control, bool dark, float3 matte MD_BACKDROP) {
    float3 rest = dark ? float3(0.265, 0.37, 0.35) : float3(1.0, 1.0, 1.0);
    if (lift <= 0.0) {
        return rest;
    }
    float bend = md_bevel(depth, min((control ? 0.10 : 0.18) * m, 20.0 * scale));
    float shift = min((control ? 0.15 : 0.30) * m, 18.0) * lift * bend;
    float2 uv = (pos - n * shift) * texel;
    float3 face = md_rgb(md_fetch(uv MD_PASS), matte);
    if (control) {
        float2 direction = 0.965926 * float2(-n.y, n.x) - 0.258819 * n;
        float band = 1.0 - smoothstep(0.0, min(0.5 * m, 14.0 * scale), depth);
        float2 delta = direction * min(m / 19.0, 8.0) * lift * band * texel;
        float3 blue = md_rgb(md_fetch(uv - delta MD_PASS), matte);
        float3 red = md_rgb(md_fetch(uv + delta MD_PASS), matte);
        face = float3(red.r, face.g, blue.b);
    } else {
        face += 0.1 * (1.0 - md_luma(face));
    }
    float shadow = control ? 0.1 : (dark ? 0.4 : 0.15);
    return MD_MIX(rest, md_rim(face, n, depth, scale, m, ringDepth, true, dark, shadow, false), lift);
}

// Regular glass uses a variable-radius refracted layer and a wider stationary
// fill. The latter preserves light detail in light mode and dark detail in dark
// mode. Clear glass uses only the first layer, without fill or color bleed.
float3 md_plate(float2 pos, float2 texel, float2 n, float depth, float scale,
                float m, bool clearGlass, bool dark, float3 matte MD_BACKDROP) {
    float t = saturate((m / scale - 64.0) / 96.0);
    float height = min((clearGlass ? 0.36 : 0.25) * m, 20.0 * scale);
    float shift = min((clearGlass ? 0.65 : 0.5) * m, 18.0) * md_bevel(depth, height);
    float2 uv = (pos - n * shift) * texel;
    float layer = smoothstep(0.0, 0.5 * m, depth + shift);
    float sigma = clearGlass ? 0.75 * (0.5 + 0.5 * layer) : 5.0 * t * (0.4 + 0.4 * layer);
    float4 primary = md_blur(uv, texel, min(8.0, sigma * scale) MD_PASS);
    float3 face = md_rgb(primary, matte);
    if (clearGlass) {
        return md_face(face, 1.0, 0.125, 1.08, 1.06);
    }
    float4 fill = md_blur(pos * texel, texel, min(8.0, 8.0 * scale) MD_PASS);
    float3 wide = md_rgb(fill, matte);
    float3 held = dark ? min(face, wide) : max(face, wide);
    face = MD_MIX(MD_MIX(face, held, 0.9), wide, 0.5);
    if (depth < scale) {
        float outer = min(18.0, max(16.0 * scale, 0.25 * m))
                    * md_bevel(depth, max(16.0 * scale, 0.2 * m));
        float4 rim = md_fetch((pos + n * outer) * texel MD_PASS);
        float weight = 0.6 * (1.0 - smoothstep(0.0, scale, depth));
        face = MD_MIX(face, md_rgb(rim, matte), weight);
    }
    if (dark) {
        face = md_face(face, max(0.35, 0.6 * (1.0 - t)), 0.125, 1.125, 1.3);
    } else {
        face = 0.2 + 0.8 * md_face(face, 0.94, 0.4, 1.03, 1.2);
    }
    if (t > 0.0) {
        float bleed = min(0.35 * m, 18.0) * md_bevel(depth, 0.35 * m);
        float4 ambient = md_fetch((pos + n * bleed) * texel MD_PASS);
        float3 source = md_rgb((ambient + 3.0 * fill) * 0.25, matte);
        float3 tint = dark ? md_face(source, 1.0, 0.125, 0.5, 1.0)
                           : md_face(source, 1.0, 0.9, 1.0, 1.2);
        float y = saturate(md_luma(face));
        float tone = dark ? 1.0 - y : y;
        face = MD_MIX(face, tint, (dark ? 0.8 : 0.5) * t * tone * tone * tone);
    }
    return face;
}

// Position, origin, size and radius are in actual device pixels, in the same
// coordinate space as the resolved backdrop. GPUI passes the adjusted radius
// for the nearest corner even in the rectangular center strip.
float4 md_glass(float2 pos, float2 origin, float2 size_px, float4 hsla,
                float radius_px, float2 viewport MD_BACKDROP) {
    int kind = int(hsla.x * 1024.0) - 432;
    bool dark = hsla.z < 0.5;
    float2 extent = max(size_px * 0.5, float2(0.5, 0.5));
    float2 p = pos - origin - extent;
    float r = clamp(radius_px, 0.0, min(extent.x, extent.y));
    float2 q = abs(p) - extent + r;
    float2 arc = max(q, float2(0.0, 0.0));
    float arc_len = length(arc);
    float sdf = arc_len + min(max(q.x, q.y), 0.0) - r;
    float coverage = saturate(0.5 - sdf);
    if (coverage <= 0.0) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float2 axis = q.x > q.y ? float2(1.0, 0.0) : float2(0.0, 1.0);
    float2 normal2 = sign(p) * (arc_len > 0.0001 ? arc / max(arc_len, 0.0001) : axis);
    float baseRadius = kind == 5 ? 31.0 : (kind == 4 ? 20.0 : (kind == 6 ? 18.0 : 14.0));
    float scale = clamp(r / baseRadius, 0.85, 3.0);
    float depth = max(0.0, -sdf);
    float m = 2.0 * min(extent.x, extent.y);
    float2 texel = 1.0 / max(viewport, float2(1.0, 1.0));
    float3 matte = dark ? float3(0.083, 0.106, 0.112) : float3(0.928, 0.957, 0.956);
    float alpha = coverage * saturate(hsla.w);
    // Distance to a separately translated rounded rectangle. Projecting an
    // offset onto the original normal would introduce a seam on the midline.
    float2 ringQ = abs(p - float2(0.0, 8.0 * scale)) - extent + r;
    float ringDepth = r - length(max(ringQ, float2(0.0, 0.0))) - min(max(ringQ.x, ringQ.y), 0.0);
    if (kind == 2 || kind == 3) {
        // GPUI fades hsla.w, so only lightness carries the animated lift.
        float lift = kind == 2 ? 0.0 : saturate((hsla.z - (dark ? 0.125 : 0.625)) * 4.0);
        float3 lens = md_lens(pos, texel, normal2, depth, scale, m, ringDepth, lift,
                              extent.x > 2.0 * extent.y, dark, matte MD_PASS);
        return float4(saturate(lens), alpha);
    }

    float3 color = md_plate(pos, texel, normal2, depth, scale, m, kind == 7, dark, matte MD_PASS);
    if (kind == 4 || kind == 5) {
        // Match the Gallery pane above the cool and jade ends of the field.
        // A heavier neutral overlay washes out both ends, especially in SDR.
        color = MD_MIX(color, dark ? float3(0.20, 0.35, 0.25) : float3(0.86, 1.0, 0.98),
                       dark ? 0.09 : 0.11);
    }
    if (kind == 10) {
        // Tint the notification face before adding the rim so the legibility
        // layer does not wash out the glass edge on a transparent window.
        float3 paper = dark ? float3(0.10, 0.12, 0.13) : float3(0.98, 1.0, 1.0);
        color = MD_MIX(color, paper, 0.83);
    }
    color = md_rim(color, normal2, depth, scale, m, ringDepth, false, dark,
                   kind == 7 ? 0.0 : 0.06, kind == 10);
    // VisualEffectView tints from the Swift gallery. The sidebar and tray
    // intentionally acquire their color from the real window, not a gradient.
    if (kind == 1) {
        color = dark ? 0.77 * color : MD_MIX(color, float3(0.08, 0.20, 0.24), 0.095);
    } else if (kind == 6) {
        // Additional separation for text drawn over other window content.
        float3 floating = dark ? float3(0.10, 0.12, 0.13) : float3(0.98, 1.0, 1.0);
        color = MD_MIX(color, floating, dark ? 0.53 : 0.52);
    } else if (kind == 7) {
        color = MD_MIX(color, float3(0.015, 0.095, 0.087), 0.55);
        // Keep white captions readable even across the brightest image band.
        color *= min(1.0, 0.41 / max(0.001, md_luma(color)));
    } else if (kind == 8) {
        color = dark ? MD_MIX(color, float3(0.17, 0.84, 0.61), 0.92)
                     : MD_MIX(color, float3(0.0, 0.38, 0.26), 0.93);
    } else if (kind == 9) {
        color = MD_MIX(color, float3(0.025, 0.78, 0.52), dark ? 0.27 : 0.16);
    }
    return float4(saturate(color), alpha);
}

#undef MD_BACKDROP
#undef MD_PASS
#undef MD_MIX
