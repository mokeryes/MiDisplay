// MiDisplay. Shared screen-space lens for Metal and D3D11 (Shader Model 4.1).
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

// Nine bilinear taps in a rotated, separable 1:2:1 kernel. Keep the samples
// premultiplied through the filter so clear pixels cannot produce dark halos.
float4 md_frost(float2 uv, float2 texel, float radius MD_BACKDROP) {
    float2 x = float2(0.894427, 0.447214) * radius * texel;
    float2 y = float2(-0.447214, 0.894427) * radius * texel;
    float4 c = md_fetch(uv MD_PASS) * 4.0;
    c += (md_fetch(uv + x MD_PASS) + md_fetch(uv - x MD_PASS)) * 2.0;
    c += (md_fetch(uv + y MD_PASS) + md_fetch(uv - y MD_PASS)) * 2.0;
    c += md_fetch(uv + x + y MD_PASS) + md_fetch(uv - x - y MD_PASS);
    c += md_fetch(uv + x - y MD_PASS) + md_fetch(uv - x + y MD_PASS);
    return c * 0.0625;
}

// Position, origin, size and radius are in actual device pixels, in the same
// coordinate space as the resolved backdrop. GPUI passes the adjusted radius
// for the nearest corner even in the rectangular center strip.
float4 md_glass(float2 pos, float2 origin, float2 size_px, float4 hsla,
                float radius_px, float2 viewport MD_BACKDROP) {
    int kind = int(hsla.x * 1024.0) - 432;
    bool dark = hsla.z < 0.5;
    bool raised = kind == 3;
    bool frosted = kind == 4 || kind == 5 || kind == 6 || kind == 10;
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
    float bevel = min(min(extent.x, extent.y), scale * (raised ? 9.0 : 6.0));
    float rim = 1.0 - smoothstep(0.0, max(bevel, 0.5), depth);
    float2 texel = 1.0 / max(viewport, float2(1.0, 1.0));

    // A convex edge redirects samples away from the nearest boundary.
    // On press, the lens lifts, increases its optical thickness and magnifies
    // the center. A recessed rail uses the opposite curvature.
    float bend = raised ? 5.6 : (kind == 1 ? -1.0 : (frosted ? 3.6 : 2.4));
    float2 displaced = -normal2 * (bend * rim * scale);
    if (raised) {
        displaced -= p * 0.082;
    }
    // The CPU copies only the visible area and a 34-device-pixel border.
    // Per-axis offset is bounded by 18 + sqrt(2) * 8 + 1 for bilinear filtering.
    displaced = clamp(displaced, float2(-18.0, -18.0), float2(18.0, 18.0));
    float2 uv = (pos + displaced) * texel;
    float filterRadius = min(8.0, scale * (frosted ? 4.2 : (raised ? 0.75 : 1.7)));
    float4 sampleColor = md_frost(uv, texel, filterRadius MD_PASS);
    float3 base = dark ? float3(0.083, 0.106, 0.112) : float3(0.928, 0.957, 0.956);
    float3 source = sampleColor.rgb + base * (1.0 - sampleColor.a);
    float3 pale = dark ? float3(0.201, 0.225, 0.233) : float3(1.0, 1.0, 1.0);
    float3 pigment = pale;
    float strength = dark ? 0.54 : 0.50;
    float opacity = 0.91;
    float2 local = p / extent;
    if (kind == 1) { // Recessed rail
        pigment = dark ? float3(0.024, 0.044, 0.052) : float3(0.155, 0.237, 0.253);
        strength = dark ? 0.46 : 0.135;
    } else if (kind == 2) { // Resting thumb
        pigment = dark ? float3(0.239, 0.322, 0.305) : pale;
        strength = 0.94;
        opacity = 0.99;
    } else if (raised) {
        pigment = dark ? float3(0.217, 0.346, 0.315) : float3(0.985, 1.0, 0.995);
        strength = dark ? 0.41 : 0.47;
        opacity = 0.95;
    } else if (kind == 4 || kind == 5) { // Sidebar or tray
        float2 glowPos = local - float2(-0.61, 0.91);
        float glow = saturate(1.0 - dot(glowPos, glowPos) * 0.30);
        float3 mint = dark ? float3(0.054, 0.285, 0.237) : float3(0.729, 1.0, 0.922);
        float3 cool = dark ? float3(0.167, 0.203, 0.24) : float3(0.893, 0.949, 0.982);
        pigment = MD_MIX(cool, mint, glow * glow);
        strength = dark ? 0.64 : 0.59;
        opacity = 0.95;
    } else if (kind == 6 || kind == 10) { // Transient menus and high-legibility HUDs
        pigment = dark ? float3(0.103, 0.128, 0.134) : float3(0.985, 0.995, 0.992);
        strength = kind == 10 ? 0.94 : 0.90;
        opacity = 0.98;
    } else if (kind == 7) { // White captions on a variable image
        pigment = float3(0.014, 0.089, 0.076);
        strength = 0.75;
        opacity = 0.98;
    } else if (kind == 8) { // Primary action
        pigment = dark ? float3(0.283, 0.879, 0.676) : float3(0.0, 0.369, 0.25);
        strength = 0.96;
        opacity = 1.0;
    } else if (kind == 9) { // Selected row
        pigment = dark ? float3(0.060, 0.515, 0.38) : float3(0.025, 0.801, 0.552);
        strength = dark ? 0.34 : 0.20;
    }
    float3 color = MD_MIX(source, pigment, strength);
    // Top-left key light with a faint return along the opposite edge.
    float incidence = dot(normal2, float2(-0.50, -0.866025));
    float glint = saturate(incidence) + 0.51 * saturate(-incidence);
    float highlight = 1.0 - smoothstep(0.0, max(1.3, 1.02 * scale), depth);
    float falloff = (0.017 - 0.018 * local.y) * (dark ? 0.64 : 1.0);
    if (kind == 1) {
        color -= (rim * 0.034 + highlight * 0.029) * saturate(incidence);
        color += highlight * 0.054 * saturate(-incidence);
    } else {
        color += (falloff - 0.009);
        color -= rim * (0.038 + 0.043 * saturate(-incidence));
        float specular = glint * highlight * (raised ? 0.84 : (dark ? 0.27 : 0.55));
        color = MD_MIX(color, float3(1.0, 1.0, 1.0), specular);
        color += glint * rim * (raised ? 0.085 : 0.027);
    }
    return float4(saturate(color), coverage * saturate(hsla.w) * opacity);
}

#undef MD_BACKDROP
#undef MD_PASS
#undef MD_MIX
