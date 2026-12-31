#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
#ifdef RAY_TRACING
#extension GL_EXT_ray_query : require
#endif
// Real3D polygon shading: texture decode from the raw 16-bit texture RAM,
// sun + ambient lighting, fixed shading, specular and fog
// (docs/real3d_spec.md sections 6 and 7). Textures are filtered with the
// mip levels the game uploads (trilinear) plus anisotropic taps.
layout(location = 0) in vec3 view_pos;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 uv;
layout(location = 3) in vec4 color;
layout(location = 4) flat in uint tex;
layout(location = 5) flat in uint flags;
layout(location = 6) in vec3 params;
layout(location = 7) flat in uint replace;
layout(location = 8) in vec4 clip_now;
layout(location = 9) in vec4 clip_before;
layout(location = 10) in vec4 dust_light;   // DUST: the light bounced onto it (rgb) and how much of the sun reaches it (a), r3d.vert

layout(set = 0, binding = 0) uniform usampler2D texture_ram;   // 2048x2048 R16_UINT
layout(set = 0, binding = 1) uniform sampler2D replacements[];   // texture pack, RGBA8 with mips

layout(push_constant) uniform Viewport {
    mat4 proj;
    vec4 sun;
    vec4 fog_color;
    vec4 params;
    vec4 quality;
} vp;

layout(set = 1, binding = 0) uniform sampler2D shadow_map;     // sun shadows (depth seen from the sun)
layout(set = 1, binding = 1) uniform sampler2D scene_depth;    // the opaque world's depth (soft particles)
layout(set = 1, binding = 2) uniform sampler2D car_probes;     // the cars' light probes (car_probe.frag)

#define ATMOSPHERE_BINDING 2
#include "atmosphere.glsl"

layout(set = 1, binding = 3) uniform sampler2D before_color;   // RAIN, reflections on what is wet: the image before
layout(set = 1, binding = 4) uniform sampler2D before_depth;   // and its world's depth

layout(location = 0) out vec4 out_color;
layout(location = 1) out vec4 out_motion;   // DLAA only: pixels from here to the previous image; w how much
                                            // of it a see-through surface lays over what is behind (blended)
layout(location = 2) out vec4 out_glow;     // bloom: the bright part of luminous world surfaces

#include "r3d_texture.glsl"
#ifdef RAY_TRACING
#define RT_SET 0
#include "raytrace.glsl"
#endif

// Sun shadows (not in the original): how much of the sun reaches this point
// of the game world, 0..1, from the shadow map drawn from the sun this frame
bool sun_shadowed() {
    return atm.shadow.x > 0.0 && vp.sun.w > 0.0 &&
           ((flags & (WORLD | NO_SHADOW)) == WORLD || ((flags & CAR) != 0u && atm.car_shadow.x > 0.0));
}
#ifdef RAY_TRACING
// Whether they are traced here (traced_shadow) instead
// (rt.x 2: on the left half only, for comparing: LW_RTSPLIT)
bool sun_traced() {
    return sun_shadowed() && (atm.rt.x > 1.5 ? gl_FragCoord.x * atm.backdrop.x < 0.5 : atm.rt.x > 0.0);
}
#endif
float sun_shadow(vec3 n) {
    if (!sun_shadowed()) return 1.0;
    float nl = length(n);
    vec3 pos = view_pos + (nl > 0.0 ? n / nl : vec3(0.0)) * atm.shadow.z;
    vec4 lc = atm.shadow_matrix * vec4(pos, 1.0);
    vec2 uv = lc.xy * 0.5 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))) || lc.z <= 0.0) return 1.0;
    // 4x4 texels around the point, compared one by one and weighted by where
    // the point falls between them: a 3x3 box over bilinear comparisons (a
    // tent), so the edge slides smoothly from texel to texel. (An even 4x4
    // average was constant within each texel: the edges came out as stairs
    // the size of a texel, in bands of grey, without ray tracing.)
    vec2 size = vec2(1.0 / atm.shadow.y);
    vec2 st = uv * size - 0.5;
    vec2 b = floor(st), f = st - b;
    float wx[4] = float[4](1.0 - f.x, 1.0, 1.0, f.x);   // texels b-1 .. b+2
    float wy[4] = float[4](1.0 - f.y, 1.0, 1.0, f.y);
    float shade = 0.0;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) {
            // The 2x2 texels from (b-1, b-1) + 2 * (x, y): gathered at their shared corner
            vec4 d = textureGather(shadow_map, (b + 2.0 * vec2(x, y)) / size, 0);
            vec4 hit = vec4(greaterThan(d, vec4(lc.z + atm.shadow.w)));
            // textureGather's order: x (0,1), y (1,1), z (1,0), w (0,0)
            shade += hit.w * wx[2 * x] * wy[2 * y] + hit.z * wx[2 * x + 1] * wy[2 * y] +
                     hit.x * wx[2 * x] * wy[2 * y + 1] + hit.y * wx[2 * x + 1] * wy[2 * y + 1];
        }
    float lit = 1.0 - shade / 9.0;
    // Fades out towards the edge of the shadow map
    vec2 edge = min(uv, 1.0 - uv);
    float fade = smoothstep(0.0, 0.08, min(edge.x, edge.y));
    return mix(1.0, lit, atm.shadow.x * fade);
}

// Light probes on the cars (not in the original): the sun and the sky at the
// car this pixel is on (CAR: the cars in viewports of their own, which take
// none of the world's shadows), from its three slices along it (rear,
// middle, front: car_probe.frag) blended by where along the car the pixel
// lies. (1, 1) elsewhere, or with them off
vec2 car_light() {
    int cars = int(atm.car_probe.x + 0.5);
    if (cars == 0 || (flags & CAR) == 0u) return vec2(1.0);
    // The car whose middle is nearest (each car's own viewport: they are far
    // apart next to their size)
    int best = 0;
    float nearest = 1e30;
    for (int c = 0; c < CAR_PROBE_CARS; c++) {
        if (c >= cars) break;
        vec3 d = view_pos - atm.car_box[c * 3].xyz;
        if (dot(d, d) < nearest) nearest = dot(d, d), best = c;
    }
    vec4 box = atm.car_box[best * 3];
    float along = dot(view_pos - box.xyz, atm.car_box[best * 3 + 1].xyz) / max(0.6 * box.w, 0.01);
    float x = clamp(along, -1.0, 1.0) + 1.0;   // 0 the rear slice, 1 the middle, 2 the front
    int i = min(int(x), 1);
    vec2 a = texelFetch(car_probes, ivec2(best * CAR_PROBES + i, 0), 0).rg;
    vec2 b = texelFetch(car_probes, ivec2(best * CAR_PROBES + i + 1, 0), 0).rg;
    vec2 l = clamp(mix(a, b, x - float(i)), 0.0, 1.0);
    return vec2(mix(1.0, l.x, atm.car_probe.y), mix(1.0, l.y, atm.car_probe.z));
}

#ifdef RAY_TRACING
// Sun shadows traced through the world: a few rays spread over the sun's
// disc, so the shadow is sharp where the caster touches the ground and
// softens with distance from it. Most pixels are fully lit or fully in
// shadow: only the penumbra takes them all. It is found with four rays at
// the rim of the disc, a quarter turn apart: where they all agree the point
// is fully lit or fully in shadow. (Two rays from the middle of the disc, as
// at first, cut the penumbra short: ragged, grainy edges.) Each pixel traces
// two of the four, opposite each other, and its neighbours to the side and
// above or below the other two (sun_probe); main() compares them across each
// block of 2x2 pixels, so half the rays find the same penumbra
const float SUN_RANGE = 2000.0;   // how far a sun ray is followed (view units)
struct SunRays {
    vec3 origin, near, L, X, Y;
    float turn;
    bool apart;
};
SunRays sun_rays(vec3 n) {
    SunRays r;
    float nl = length(n);
    vec3 N = nl > 0.0 ? n / nl : vec3(0.0);
    // (the cars in viewports of their own: towards the world's sun, whose
    // shadows they take, rather than the one the game lights them with)
    r.L = normalize((flags & CAR) != 0u ? atm.sun.xyz : vp.sun.xyz);
    // Off the surface by a little more as it gets farther (depth precision),
    // and more on surfaces the sun grazes (boards and walls side-on to it), whose
    // rays otherwise met the surface itself: dark specks
    float graze = 1.0 + 3.0 * (1.0 - clamp(abs(dot(N, r.L)), 0.0, 1.0));
    vec3 off = (N * 1.5 * graze + r.L * 0.5) * (0.02 + 0.0015 * length(view_pos));
    r.origin = view_pos + off;
    // That lift grows to half a metre and more on the road 100 m away under a
    // low sun, above the underside of a car standing there: the far cars cast
    // no shadow around their tyres, or none at all, and seemed to hover. Where
    // it is more than 15 cm the models that move (the cars, the people) are
    // traced apart, from 15 cm off the surface: nothing of the scenery is
    // among them to meet the ray at once. (Not for their own surfaces, which would)
    float reach = length(off);
    r.apart = reach > 0.15 && (flags & (ACTOR | CAR)) == 0u;
    r.near = view_pos + off * (0.15 / max(reach, 0.15));
    r.X = normalize(cross(abs(r.L.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), r.L));
    r.Y = cross(r.L, r.X);
    // The same spread for every pixel (turned each image only with DLAA,
    // which averages it): turned per pixel, the penumbra was a pattern of dots
    // fixed to the screen, which crawled over the scenery as the camera moved
    r.turn = atm.rt.w * 6.2831853;
    return r;
}
// How much of the sun's light comes from the point of its disc at the angle
// a, the share `radius` of the way out from its middle: 1, 0 behind something
// solid, in between through foliage
float sun_ray(SunRays r, float a, float radius) {
    vec3 dir = normalize(r.L + (r.X * cos(a) + r.Y * sin(a)) * radius);
    // (a car in a viewport of its own: the scenery only, not its own bodywork
    // nor the other cars)
    if ((flags & CAR) != 0u) return rt_light(r.origin, dir, SUN_RANGE, RT_LOW);
    if (!r.apart) return rt_light(r.origin, dir, SUN_RANGE, RT_LOW | RT_ACTOR);
    float light = rt_light(r.origin, dir, SUN_RANGE, RT_LOW);
    return light > 0.0 ? light * rt_light(r.near, dir, min(SUN_RANGE, 60.0), RT_ACTOR) : 0.0;
}
// (A fractional part in rt.z: every pixel traces the four rim rays itself, as before, for comparing)
bool sun_probe_alone() { return fract(atm.rt.z) > 0.4; }
// (a smaller one: only the rays inside the disc are every pixel's own; without DLAA, see sun_disc)
bool sun_disc_alone() { return fract(atm.rt.z) > 0.1; }
float sun_pair() { return float((int(gl_FragCoord.x) + int(gl_FragCoord.y)) & 1); }
// The light of this pixel's two rim rays: x their sum (0 to 2), y how far apart they are
vec2 sun_probe(vec3 n) {
    SunRays r = sun_rays(n);
    float a = r.turn + sun_pair() * 1.5707963;
    float one = sun_ray(r, a, atm.rt.y), other = sun_ray(r, a + 3.1415927, atm.rt.y);
    if (!sun_probe_alone()) return vec2(one + other, abs(one - other));
    float third = sun_ray(r, a + 1.5707963, atm.rt.y), fourth = sun_ray(r, a + 4.7123890, atm.rt.y);
    return vec2(0.5 * (one + other + third + fourth),
                max(max(one, other), max(third, fourth)) - min(min(one, other), min(third, fourth)));
}
// +1: this pixel's neighbour in its block of 2x2 is the next pixel, -1: the one before
vec2 sun_first() { return vec2(1.0) - 2.0 * vec2(ivec2(gl_FragCoord.xy) & 1); }
// The rays over the inside of the disc (a golden-angle spiral), in the
// penumbra only. With DLAA they too are shared across each block of 2x2
// pixels: every pixel traces a quarter of them, a different one each, and
// main() adds the quarters of the pixel beside it and of the one above or
// below (the dappled shade of a row of trees is all penumbra: every pixel
// tracing them all, the start of the mountain took half as long again to
// draw as the rest of it). Each pixel of the block then has three quarters,
// not the same three: DLAA, which turns the rays every image, evens them
// out. Without it every pixel traces them all (shared, the penumbra was a
// pattern of dots). (All four quarters for the whole block, through the
// pair's sum: its shadows' sharp edges came out in steps of two pixels)
// probe: sun_probe here; across: its sum's change to the pixel beside and to
// the one above or below in the block of 2x2
// x: the light of this pixel's quarter, y: how many rays that is (where the
// rim rays agree: their mean, as that many), z: 1 in the penumbra, w: the
// light of the four rim rays
vec4 sun_disc(vec3 n, vec2 probe, vec2 across) {
    int quarter = max((int(atm.rt.z) - 4) / 4, 0);
    // The four rim rays (two here, two each in the neighbours) all but agree:
    // lit, in shadow, or in the even half-light under foliage; their mean
    if (sun_probe_alone()) across = vec2(0.0);
    if (max(probe.y, max(abs(across.x), abs(across.y))) <= 0.12) {
        float mean = (3.0 * probe.x + dot(sun_first(), across)) / 6.0;
        return vec4(mean * float(quarter), float(quarter), 0.0, mean * 4.0);
    }
    // The penumbra: the other two rim rays, then its quarter of the disc
    SunRays r = sun_rays(n);
    float rim = probe.x;
    if (sun_probe_alone()) {
        rim *= 2.0;
    } else {
        float a = r.turn + (1.0 - sun_pair()) * 1.5707963;
        rim += sun_ray(r, a, atm.rt.y) + sun_ray(r, a + 3.1415927, atm.rt.y);
    }
    bool alone = sun_disc_alone();
    ivec2 at = ivec2(gl_FragCoord.xy) & 1;
    int from = alone ? 0 : at.x + 2 * at.y, stride = alone ? 1 : 4, count = quarter * 4;
    float lit = 0.0;
    for (int i = from; i < count; i += stride)
        lit += sun_ray(r, float(i) * 2.3999632 + r.turn, sqrt((float(i) + 0.5) / float(count)) * atm.rt.y);
    return vec4(alone ? lit * 0.25 : lit, float(quarter), 1.0, rim);
}
// disc: sun_disc here; block: the light and the count of the disc's rays of
// this pixel and its two neighbours in the block of 2x2 (a pixel the sun's
// rays were not traced for has none)
float traced_shadow(vec4 disc, vec2 block) {
    int rays = int(atm.rt.z);
    if (disc.z == 0.0 || rays < 8) return mix(1.0, disc.w * 0.25, atm.shadow.x);
    vec2 all = sun_disc_alone() ? disc.xy : block;
    // (the rim's four rays count as four of them all, as when one pixel traced them)
    return mix(1.0, (disc.w + all.x / max(all.y, 1.0) * float(rays - 4)) / float(rays), atm.shadow.x);
}
#endif

vec4 fetch(ivec2 base, ivec2 size, ivec2 c, uint fmt) {
    c.x = wrap(c.x, size.x, (flags & MIRROR_U) != 0u);
    c.y = wrap(c.y, size.y, (flags & MIRROR_V) != 0u);
    ivec2 p = ivec2((base.x + c.x) & 2047, (base.y & 1024) | ((base.y + c.y) & 1023));
    vec4 t = decode(texelFetch(texture_ram, p, 0).r, fmt);
    // Polygons without texture alpha show every texel, including the ones
    // marked transparent: their colour must survive the premultiplied filter
    if ((flags & (TEX_ALPHA | ALPHA_TEST)) == 0u) t.a = 1.0;
    return t;
}

// Mip level positions inside a texture page (spec 6.4)
const int MIP_X[12] = int[](0, 1024, 1536, 1792, 1920, 1984, 2016, 2032, 2040, 2044, 2046, 2047);
const int MIP_Y[11] = int[](0, 512, 768, 896, 960, 992, 1008, 1016, 1020, 1022, 1023);

// Bilinear sample of one mip level; st in level-0 texels. Premultiplied
// result: the colour of transparent texels (often sky blue in the texture
// data) must not bleed into the edges of foliage.
vec4 bilinear(ivec2 base, ivec2 size, vec2 st, int level, uint fmt) {
    ivec2 b = ivec2(MIP_X[level] + (base.x >> level), (base.y & 1024) | (MIP_Y[level] + ((base.y & 1023) >> level)));
    ivec2 s = max(size >> level, ivec2(1));
    vec2 p = st / float(1 << level) - 0.5;
    ivec2 i0 = ivec2(floor(p));
    vec2 f = p - vec2(i0);
    ivec2 i1 = i0 + 1;
    // Axes without wrap smoothing (and all of an alpha-tested texture) repeat
    // without blending across the edge: both taps stay in the repetition the
    // sample falls in (spec 6.6)
    bvec2 smooth_edge = bvec2((flags & SMOOTH_U) != 0u, (flags & SMOOTH_V) != 0u);
    if ((flags & ALPHA_TEST) != 0u) smooth_edge = bvec2(false);
    ivec2 first = ivec2(floor((p + 0.5) / vec2(s))) * s;
    for (int k = 0; k < 2; k++)
        if (!smooth_edge[k]) {
            i0[k] = clamp(i0[k], first[k], first[k] + s[k] - 1);
            i1[k] = clamp(i1[k], first[k], first[k] + s[k] - 1);
        }
    vec4 a = fetch(b, s, i0, fmt);
    vec4 bb = fetch(b, s, ivec2(i1.x, i0.y), fmt);
    vec4 c = fetch(b, s, ivec2(i0.x, i1.y), fmt);
    vec4 d = fetch(b, s, i1, fmt);
    a.rgb *= a.a;
    bb.rgb *= bb.a;
    c.rgb *= c.a;
    d.rgb *= d.a;
    return mix(mix(a, bb, f.x), mix(c, d, f.x), f.y);
}

// duv_dx/duv_dy: screen-space derivatives of uv, taken in uniform control flow
vec4 sample_texture(vec2 duv_dx, vec2 duv_dy) {
    if (replace != 0u) {   // texture pack image: hardware trilinear + anisotropic filtering
        vec2 u = uv;
        if ((flags & MIRROR_U) != 0u) { float m = mod(u.x, 2.0); u.x = m > 1.0 ? 2.0 - m : m; }
        if ((flags & MIRROR_V) != 0u) { float m = mod(u.y, 2.0); u.y = m > 1.0 ? 2.0 - m : m; }
        vec4 c = textureGrad(replacements[nonuniformEXT(replace & 0xFFFFu)], u, duv_dx, duv_dy);
        uint dirt = replace >> 16;   // the game's dirt over it (texture_pack.h): colour and amount
        if (dirt != 0u) {
            vec4 d = textureGrad(replacements[nonuniformEXT(dirt)], u, duv_dx, duv_dy);
            c.rgb = mix(c.rgb, d.rgb, d.a);
        }
        return c;
    }
    ivec2 base = ivec2(int(tex & 2047u), int((tex >> 11) & 2047u));
    ivec2 size = ivec2(32 << int((tex >> 22) & 7u), 32 << int((tex >> 25) & 7u));
    uint fmt = (tex >> 28) & 15u;
    vec2 st = uv * vec2(size);
    vec4 sum;
    float max_aniso = vp.quality.y;
    if (max_aniso < 1.0) {
        sum = bilinear(base, size, st, 0, fmt);   // original look: base level only
    } else {
        // Footprint of the pixel in level-0 texels: the long axis gets several
        // taps, the short one picks the mip level
        vec2 dx = duv_dx * vec2(size), dy = duv_dy * vec2(size);
        float lx = length(dx), ly = length(dy);
        float pmax = max(lx, ly), pmin = max(min(lx, ly), 1e-6);
        float taps = clamp(ceil(pmax / pmin), 1.0, max_aniso);
        // Levels are stored while both sides are >= 4 before halving
        int max_level = max(findMSB(min(size.x, size.y)) - 1, 0);
        float lod = clamp(log2(max(pmax / taps, 1e-6)), 0.0, float(max_level));
        int l0 = int(floor(lod));
        int l1 = min(l0 + 1, max_level);
        float lf = lod - float(l0);
        vec2 axis = lx > ly ? dx : dy;
        sum = vec4(0.0);
        int n = int(taps);
        for (int i = 0; i < n; i++) {
            vec2 p = st + axis * ((float(i) + 0.5) / taps - 0.5);
            vec4 s = bilinear(base, size, p, l0, fmt);
            if (lf > 0.0 && l1 != l0) s = mix(s, bilinear(base, size, p, l1, fmt), lf);
            sum += s;
        }
        sum /= taps;
    }
    sum.rgb = sum.a > 0.0 ? sum.rgb / sum.a : vec3(0.0);
    return sum;
}

// Global illumination (not in the original): the colour of the ambient
// light on a surface facing `n`. It is the light of the sky: blue from
// straight above, the pale colour of the horizon from the sides, and from
// below what the ground sends up, warmer. As bright as white (it changes
// the hue of the light, not how much there is): what the sun does not reach
// turns towards blue, as shadows do outdoors on a clear day, against the
// warm light of the sun
vec3 sky_ambient(vec3 n) {
    vec3 up = normalize(atm.axes[1].xyz);
    float h = length(n) > 0.0 ? dot(normalize(n), up) : 0.5;
    vec3 horizon = dot(atm.haze.rgb, vec3(1.0)) > 0.05 ? atm.haze.rgb : vec3(0.85, 0.9, 1.0);
    vec3 zenith = horizon * vec3(0.5, 0.72, 1.15);
    vec3 ground = horizon * vec3(1.0, 0.86, 0.66);
    vec3 c = h >= 0.0 ? mix(horizon, zenith, h) : mix(horizon, ground, -h);
    c /= max(dot(c, vec3(0.2126, 0.7152, 0.0722)), 1e-3);
    // A third of the way to that colour: in full, the ambient light being
    // much of the light even in the sun, the grey road was blue all over.
    // (The fogged and dark scenes keep the game's light)
    return mix(vec3(1.0), c, 0.35 * atm.sunlight.z);
}

// Spotlight of the original (spec 7.1): a lobe around a point of the view
// (spot_lobe), fading with distance past the extent. x: lobe on the light,
// y: lobe on the fog
vec2 spotlight() {
    float z = -view_pos.z;
    if (z <= 0.0 || atm.spot.z <= 0.0) return vec2(0.0);
    float ellipse = spot_lobe(view_pos.xy / z);
    float extent = atm.spot_fog.w, range = 0.0;
    if (extent > 0.0) {
        float d = min(0.0, atm.spot_color.w + extent - z);
        float k = d / (1.0 + extent) - 1.0;
        range = 1.0 / (k * k);
    }
    return vec2(range, z >= atm.spot_color.w ? 1.0 : 0.0) * ellipse;
}

// Sega Rally 2, DUST: ENHANCED (r3d_dust.cpp, not in the original): the
// particles that take the place of the game's flat fans of dust behind the
// wheels. tex: kind in bits 0-1, a seed in bits 8-23; params.x: age 0..1;
// params.z: a puff's radius, a clod's length over its width. The normal is
// the direction to the eye (they face it)
float dust_fbm(vec3 p) {
    float s = 0.0, a = 0.5;
    for (int i = 0; i < 3; i++) {
        s += a * atm_noise(p);
        p = p * 2.07 + vec3(1.7, 9.2, 3.1);
        a *= 0.5;
    }
    return s / 0.875;
}

vec4 dust() {
    uint kind = tex & 3u;
    float seed = float((tex >> 8) & 0xFFFFu) / 65535.0;
    float t = params.x;
    vec3 eye = normalize(normal);
    vec3 up = normalize(atm.axes[1].xyz);
    vec3 sun_dir = length(vp.sun.xyz) > 0.01 ? normalize(vp.sun.xyz) : up;
    float sun = vp.sun.w, ambient = vp.params.x;
    if (atm.sunlight.z > 0.0) {   // clear outdoor scenes (SUN), as the world is lit
        sun *= atm.sunlight.x;
        ambient *= atm.sunlight.y;
    }
    vec2 q = uv;
    vec4 c = vec4(0.0);
    if (kind == 0u) {
        // A puff: a ragged ball of dust that thins out into wisps as it ages.
        // Its pattern is its own (seed), turning slowly and churning with age
        float r = length(q);
        if (r >= 1.0) return c;
        float turn = seed * 6.2831853 + (seed - 0.5) * t * 2.5;
        vec2 qr = mat2(cos(turn), sin(turn), -sin(turn), cos(turn)) * q;
        float n = dust_fbm(vec3(qr * 1.5, seed * 40.0 + t * 1.3));
        float n2 = dust_fbm(vec3(qr * 3.3 + 7.0, seed * 13.0 + t * 0.9));
        float body = (1.0 - smoothstep(0.35, 1.0, r + (n - 0.5) * 0.9)) * (1.0 - smoothstep(0.75, 1.0, r));
        float wisp = smoothstep(0.65 * t - 0.2, 0.65 * t + 0.3, n2 + (1.0 - r) * 0.35);
        // Lit as a ball would be, roughened by its billows; the light wraps
        // far round it (dust lets it through), and against the sun the whole
        // cloud glows
        vec3 rx = normalize(cross(up, eye) + vec3(1e-5, 0.0, 0.0)), ux = cross(eye, rx);
        vec2 lump = q + (vec2(n, n2) - 0.5) * 0.7;
        vec3 N = normalize(rx * lump.x + ux * lump.y + eye * sqrt(max(1.0 - r * r, 0.0)) * 0.8 + eye * 0.15);
        float wrap = 0.5 + 0.5 * dot(N, sun_dir);
        float through = pow(max(dot(normalize(view_pos), sun_dir), 0.0), 5.0);
        // (the sun, where it reaches the puff: under the trees and behind a
        // car the dust is in their shade, with what the ground throws back)
        // (and not all of it: the low cloud glared in full sun)
        vec3 light = vec3(ambient) + dust_light.rgb +
                     sun * ((tex & 8u) != 0u ? 1.0 : 0.6) * dust_light.a * (vec3(1.0, 0.97, 0.91) * (0.3 + 0.8 * wrap * wrap) + 0.45 * through);
        if ((tex & 32u) != 0u) light = vec3(0.30) + 0.75 * light;   // (water: the mist holds the sky's light)
        light *= mix(1.0, 0.86, body * body);   // darker in its thick middle
        c.rgb = color.rgb * light * mix(0.82, 1.1, n2) * (0.9 + 0.2 * fract(seed * 7.31));
        c.a = body * wisp * mix(0.7, 1.0, smoothstep(0.3, 0.7, n2)) * color.a * pow(1.0 - t, 1.3);
    } else if (kind == 3u) {
        // Water torn off a tyre (r3d_rain.cpp): threads along its way that
        // part into drops as it flies, the thinner towards its rim
        float across = 1.0 - q.y * q.y, along = 1.0 - q.x * q.x;
        vec2 p = vec2(q.x * params.z * 0.9 - t * 1.5, q.y * 6.5 + 1.2 * (atm_noise(vec3(q.x * 1.7, seed * 71.0, 2.0)) - 0.5));
        float threads = 0.55 * atm_noise(vec3(p.x * 1.3, p.y, seed * 43.0)) + 0.45 * atm_noise(vec3(p.x * 5.5, p.y * 2.9, seed * 17.0 + 3.0));
        float cut = mix(0.24, 0.52, t) + 0.30 * (1.0 - across * along);
        float a = smoothstep(cut - 0.08, cut + 0.38, threads) * smoothstep(0.0, 0.35, across * along);
        vec3 light = vec3(0.34) + 0.75 * vec3(ambient) + 0.35 * sun;
        c.rgb = color.rgb * light * mix(0.80, 1.20, threads);
        c.a = a * color.a * (1.0 - t * t);
    } else {
        // A clod or a stone in flight: a short rounded streak, lit from above
        float aspect = max(params.z, 1.0);
        vec2 p = vec2(max(abs(q.x) * aspect - (aspect - 1.0), 0.0), q.y);
        float d = length(p);
        c.rgb = color.rgb * (ambient + dust_light.rgb + sun * dust_light.a * 0.85) * (1.0 - 0.35 * d * d);
        if ((tex & 4u) != 0u) {   // (bit 2: all but a puddle's drops)
            // A solid lump of earth: opaque, with a ragged edge of its own
            // (round its outline from its seed, and finer bumps), dark and
            // dull in the light, and it shrinks away at the end rather than
            // fading into a smudge
            c.rgb = color.rgb * (ambient + dust_light.rgb + sun * dust_light.a * 0.4) * (0.75 - 0.25 * d);
            if ((tex & 8u) != 0u)   // a clump of snow: bright, catching the sun
                c.rgb = color.rgb * (ambient + dust_light.rgb + sun * dust_light.a * 0.9) * (0.95 - 0.15 * d);
            vec2 dir = d > 1e-4 ? p / d : vec2(1.0, 0.0);
            float lump = atm_noise(vec3(dir * 1.6, seed * 57.0)) - 0.5;
            float bump = atm_noise(vec3(q * 4.0, seed * 31.0 + 5.0)) - 0.5;
            float edge = 0.72 - 0.3 * smoothstep(0.7, 1.0, t) + 0.45 * lump + 0.12 * bump;
            float aa = max(fwidth(d), 0.02);
            c.a = 1.0 - smoothstep(edge - aa, edge + aa, d);
        } else {
            c.a = (1.0 - smoothstep(0.55, 1.0, d)) * (1.0 - smoothstep(0.75, 1.0, t)) / mix(1.0, aspect, 0.5);
        }
    }
    return c;
}

// Reflections on the wet ground and cars (RAIN: ENHANCED; screen space, not in the original): the mirrored ray walked
// through the picture before this one until it goes behind something in it.
// view_pos space; fade: how much to trust it (0 at the picture's edges)
bool screen_reflection(vec3 from, vec3 dir, out vec3 colour, out float fade) {
    vec2 size = vec2(textureSize(before_depth, 0));
    // (from 2 units out: nearer is the car itself, which left specks on its boot and wing)
    float t = 2.0, step_size = 0.18, last = 2.0;
    for (int i = 0; i < 44; i++) {
        last = t;
        t += step_size;
        step_size *= 1.11;
        vec3 p = from + dir * t;
        if (p.z > -0.05) return false;
        vec2 ndc = vec2(atm.ssr_lens.x * p.x + atm.ssr_lens.z * p.z, atm.ssr_lens.y * p.y + atm.ssr_lens.w * p.z) / -p.z;
        if (abs(ndc.x) > 1.0 || abs(ndc.y) > 1.0) return false;
        vec2 at = atm.ssr_rect.xy + (ndc * 0.5 + 0.5) * atm.ssr_rect.zw;
        float d = texelFetch(before_depth, ivec2(at), 0).r;
        if (d <= 0.0) continue;
        float behind = -p.z - 1e-3 / d;
        if (behind > 0.0 && behind < max(0.6, step_size * 1.6) ) {
            // closer in between the last two steps
            float lo = last, hi = t;
            for (int k = 0; k < 5; k++) {
                float m = 0.5 * (lo + hi);
                vec3 q = from + dir * m;
                vec2 n = vec2(atm.ssr_lens.x * q.x + atm.ssr_lens.z * q.z, atm.ssr_lens.y * q.y + atm.ssr_lens.w * q.z) / -q.z;
                vec2 a = atm.ssr_rect.xy + (n * 0.5 + 0.5) * atm.ssr_rect.zw;
                float dd = texelFetch(before_depth, ivec2(a), 0).r;
                if (dd > 0.0 && -q.z > 1e-3 / dd) hi = m, at = a, ndc = n;
                else lo = m;
            }
            colour = min(textureLod(before_color, at / size, 0.0).rgb, vec3(4.0));
            vec2 edge = smoothstep(vec2(0.75), vec2(1.0), abs(ndc));
            fade = (1.0 - edge.x) * (1.0 - edge.y);
            return true;
        }
    }
    return false;
}

// ---- RAIN: ENHANCED (r3d_rain.cpp; not in the original) ---------------------
const vec3 STORM_GREY = vec3(0.40, 0.44, 0.48);     // the air full of rain, far off
const vec3 STORM_FLASH = vec3(0.86, 0.93, 1.10);    // the lightning's light

// The clouds in this direction (world), lit from inside by the lightning;
// there: how much they hide of the sky behind. They come up from one side,
// a ragged and paler edge first
vec3 storm_sky(vec3 d, out float there) {
    float up = max(d.y, 0.0);
    vec2 q = d.xz / (up + 0.16) * 0.9 + vec2(0.021, 0.013) * atm.rain.w;
    float n = 0.55 * atm_noise(vec3(q, 1.0)) + 0.28 * atm_noise(vec3(q * 2.3 + 5.0, 2.0)) + 0.17 * atm_noise(vec3(q * 5.1 + 9.0, 3.0));
    vec3 clouds = vec3(0.90, 0.97, 1.06) * mix(0.16, 0.50, smoothstep(0.22, 0.78, n));
    vec3 c = mix(STORM_GREY, clouds, smoothstep(0.0, 0.22, up));
    float reach = mix(-2.0, 2.0, atm.storm.x) + dot(d.xz, atm.storm.zw) + (n - 0.5) * 1.6;
    there = smoothstep(-0.6, 0.6, reach);
    c = mix(vec3(0.62, 0.65, 0.69), c, smoothstep(0.1, 1.0, there));
    float near = max(dot(normalize(d.xz + vec2(1e-5)), atm.bolt.xy), 0.0);
    return c + STORM_FLASH * atm.rain.z * (0.16 + 0.46 * pow(near, 6.0) * (0.4 + n)) * (1.0 - 0.5 * up);
}

// The lightning itself: a jagged line down from the clouds, with a branch;
// halo: what of it feeds the bloom, wider than the line (reduced to a
// quarter of the size, a line two pixels wide would be lost)
float storm_bolt(vec3 d, out float halo) {
    halo = 0.0;
    if (atm.bolt.z <= 0.01 || d.y > 0.42 || d.y < -0.02) return 0.0;
    vec2 f = normalize(d.xz + vec2(1e-6));
    if (dot(f, atm.bolt.xy) < 0.8) return 0.0;
    float a = asin(clamp(f.x * atm.bolt.y - f.y * atm.bolt.x, -1.0, 1.0));
    float e = d.y, s = atm.bolt.w;
    float path = (atm_noise(vec3(e * 9.0, s, 0.5)) - 0.5) * 0.16 + (atm_noise(vec3(e * 34.0, s, 4.5)) - 0.5) * 0.045 +
                 (atm_noise(vec3(e * 110.0, s, 8.5)) - 0.5) * 0.014;
    float line = abs(a - path);
    float light = exp(-line * 900.0) * 6.0 + exp(-line * 75.0) * 0.45;
    halo = exp(-line * 160.0) * 0.95;
    float fork = 0.16 + 0.1 * fract(s);   // where the branch leaves it
    if (e < fork && e > 0.05) {
        float side = (fract(s * 7.3) < 0.5 ? -1.0 : 1.0) * (fork - e) * 0.75 + (atm_noise(vec3(e * 60.0, s, 12.5)) - 0.5) * 0.03;
        light += exp(-abs(a - path - side) * 1300.0) * 2.5 * smoothstep(0.05, 0.12, e);
        halo += 0.5 * exp(-abs(a - path - side) * 300.0) * smoothstep(0.05, 0.12, e);
    }
    float there = 1.0 - smoothstep(0.34, 0.42, e);
    halo = min(halo, 1.0) * smoothstep(0.0, 0.45, atm.bolt.z) * there;
    return light * atm.bolt.z * there;
}

// Rings where the drops land: how the water leans (world x, z)
vec2 rain_rings(vec2 p, float layer) {
    p += layer * vec2(3.7, 1.9);
    vec2 cell = floor(p);
    float h = atm_hash(vec3(cell, layer)), life = atm.rain.w * (1.3 + 0.5 * h) + h * 7.0;
    float t = fract(life), turn = floor(life);
    vec2 centre = 0.3 + 0.4 * vec2(atm_hash(vec3(cell, turn + 3.0)), atm_hash(vec3(cell, turn + 11.0)));
    vec2 d = p - cell - centre;
    float r = length(d), away = r - t * 0.42;
    if (atm_hash(vec3(cell, turn + 23.0)) > 0.35 + 0.65 * atm.rain.x) return vec2(0.0);
    return d / max(r, 1e-3) * sin(away * 55.0) * exp(-abs(away) * 26.0) * (1.0 - t) * (1.0 - smoothstep(0.38, 0.48, r));
}

// A surface of the world in the rain: darker and, where it lies flat, wet:
// a film of water and puddles in its hollows, mirroring the grey sky and
// what stands behind (the picture before this one), broken up by the drops
vec3 wet_surface(vec3 c, vec3 face, vec3 albedo) {
    vec3 up = normalize(atm.axes[1].xyz);
    float wet = atm.rain.y;
    float flat_ = smoothstep(0.80, 0.97, dot(face, up));
    // Grass holds no film of water
    float green = smoothstep(0.02, 0.10, albedo.g - max(albedo.r, albedo.b));
    c = mix(c, vec3(dot(c, vec3(0.30, 0.59, 0.11))), 0.35 * wet * flat_ * (1.0 - green));
    c *= mix(1.0, 0.88, wet);
    float dist = length(view_pos);
    if (flat_ <= 0.0 || dist > 160.0) return c;
    vec2 p = vec2(dot(atm.axes[0].xyz, view_pos), dot(atm.axes[2].xyz, view_pos)) + atm.camera.xz;
    float hollow = 0.65 * atm_noise(vec3(p * 0.22, 0.5)) + 0.35 * atm_noise(vec3(p * 0.9, 3.5));
    float puddle = smoothstep(0.68 - 0.16 * wet, 0.74 - 0.15 * wet, hollow) * wet;
    puddle *= 1.0 - 0.75 * green;
    float shine = mix(0.42, 1.0, puddle) * (1.0 - 0.85 * green) * flat_ * wet;
    if (shine < 0.02) return c;
    c *= mix(1.0, mix(0.72, 0.50, puddle), shine);
    vec2 lean = vec2(0.0);
    float close = 1.0 - smoothstep(10.0, 28.0, dist);
    if (close > 0.0) lean = (rain_rings(p * 2.6, 0.0) + rain_rings(p * 3.9, 1.0) + rain_rings(p * 6.1, 2.0)) * 0.20 * close * mix(0.35, 1.0, puddle);
    // (the rough film between the puddles)
    float rough_ = (1.0 - puddle) * 0.10 * (1.0 - smoothstep(6.0, 40.0, dist));
    lean += (vec2(atm_noise(vec3(p * 13.0, 1.0)), atm_noise(vec3(p * 13.0, 9.0))) - 0.5) * rough_;
    vec3 n = normalize(mix(face, up, 0.7) + atm.axes[0].xyz * lean.x + atm.axes[2].xyz * lean.y);
    vec3 eye = -view_pos / dist;
    float ndv = max(dot(n, eye), 0.0);
    float fres = 0.03 + 0.97 * pow(1.0 - ndv, 5.0);
    float k = clamp(fres * shine * 1.25, 0.0, 0.9);
    vec3 r = reflect(-eye, n);
    vec3 rw = vec3(dot(atm.axes[0].xyz, r), abs(dot(atm.axes[1].xyz, r)), dot(atm.axes[2].xyz, r));
    float there;
    vec3 clouds = storm_sky(rw, there), mirrored = mix(vec3(0.58, 0.66, 0.76), clouds, there) * 1.25;
    if (atm.ssr.x > 0.5 && k > 0.03) {
        vec3 seen;
        float trust;
        if (screen_reflection(view_pos + up * 0.05, r, seen, trust)) mirrored = mix(mirrored, seen, trust);
    }
    c = mix(c, mirrored, k);
    // A drop landing glints
    return c + vec3(0.5, 0.55, 0.6) * smoothstep(0.10, 0.17, length(lean)) * close * 0.35 * atm.rain.x;
}

// The rain on a car's bodywork. Drops sitting on a surface cut in cells
// (p in metres): how the water leans there, and how much of a drop it is
vec3 car_beads(vec2 p, float per_metre, float seed, float share) {
    p = p * per_metre + seed * vec2(5.3, 2.9);
    vec2 cell = floor(p);
    float h = atm_hash(vec3(cell, seed)), life = atm.rain.w * (0.10 + 0.22 * h) + h * 9.0;
    float t = fract(life), turn = mod(floor(life), 64.0);   // each grows, runs together with others and is gone
    if (atm_hash(vec3(cell, seed + turn + 1.0)) > share) return vec3(0.0);
    vec2 middle = 0.24 + 0.52 * vec2(atm_hash(vec3(cell, seed + turn + 5.0)), atm_hash(vec3(cell, seed + turn + 13.0)));
    float r = (0.09 + 0.15 * h * h + 0.05 * h) * smoothstep(0.0, 0.25, t) * (1.0 - smoothstep(0.90, 1.0, t));
    vec2 d = (p - cell - middle) / max(r, 1e-3);
    float l = dot(d, d);
    return l >= 1.0 ? vec3(0.0) : vec3(d, 1.0 - l * l);
}

// Drops running down it (p.y up), each with the wet trail it leaves above
vec3 car_runs(vec2 p, float per_metre, float seed, float share) {
    float column = floor(p.x * per_metre), h = atm_hash(vec3(column, seed, 1.0));
    float y = p.y * 3.2 + atm.rain.w * (0.25 + 0.75 * h) + h * 11.0, cell = floor(y), f = y - cell;
    if (atm_hash(vec3(column, mod(cell, 128.0), seed + 2.0)) > share) return vec3(0.0);
    float bend = 0.22 * (atm_noise(vec3(p.y * 21.0, column, seed)) - 0.5);
    float x = p.x * per_metre - column - 0.5 - bend;
    vec2 d = vec2(x / 0.17, (f - 0.14) / 3.2 * per_metre / 0.24);   // its head
    float l = dot(d, d);
    if (l < 1.0) return vec3(d, 1.0 - l * l);
    if (f < 0.14) return vec3(0.0);
    float trail = (1.0 - smoothstep(0.05, 0.10, abs(x))) * (1.0 - smoothstep(0.25, 0.95, f));
    return vec3(clamp(x / 0.10, -1.0, 1.0), 0.0, 0.8) * trail;
}

// The surface's normal bent by the water on it; water: how much of a drop
// this pixel is; crown: the small splashes of the drops just landing
vec3 wet_car_normal(vec3 n, float pixel, out float water, out float crown) {
    water = crown = 0.0;
    int at = -1;
    float best = 12.0;
    for (int i = 0; i < 4; i++) {
        vec3 d = view_pos - atm.wet_car[i * 3].xyz;
        if (atm.wet_car[i * 3].w > 0.5 && dot(d, d) < best) best = dot(d, d), at = i;
    }
    if (at < 0) return n;
    vec3 X = normalize(atm.wet_car[at * 3 + 1].xyz), Y = normalize(atm.wet_car[at * 3 + 2].xyz), Z = cross(X, Y);
    vec3 d = view_pos - atm.wet_car[at * 3].xyz;
    vec3 p = vec3(dot(d, X), dot(d, Y), dot(d, Z)), ln = vec3(dot(n, X), dot(n, Y), dot(n, Z));
    float wet = atm.rain.y;
    float flat_ = smoothstep(0.35, 0.80, ln.y), steep = 1.0 - smoothstep(0.75, 0.95, abs(ln.y));
    // (the smaller ones only as near as they are more than a pixel or so)
    float big = 1.0 - smoothstep(0.35, 0.90, pixel * 24.0), small = 1.0 - smoothstep(0.35, 0.90, pixel * 48.0);
    vec3 lean = vec3(0.0);
    if (flat_ > 0.0 && big > 0.0) {
        vec3 a = car_beads(p.xz, 21.0, 3.0, 0.65 * wet) * big, b = car_beads(p.xz, 48.0, 7.0, 0.75 * wet) * small;
        a = a.z > b.z ? a : b;
        lean += (X * a.x + Z * a.y) * a.z * flat_;
        water = max(water, a.z * flat_);
        // A drop hits the roof or the bonnet: a white crown, gone at once
        vec2 q = p.xz * 13.0, cell = floor(q);
        float h = atm_hash(vec3(cell, 21.0)), beat = atm.rain.w * (2.2 + h) + h * 5.0, t = fract(beat) * 5.0;
        if (t < 1.0 && atm_hash(vec3(cell, mod(floor(beat), 64.0) + 22.0)) < 0.55 * atm.rain.x) {
            float r = length(q - cell - 0.5);
            crown = (1.0 - smoothstep(0.05, 0.10, abs(r - 0.32 * t))) * (1.0 - t) * flat_ * big;
        }
    }
    if (steep > 0.0 && big > 0.0) {
        bool side = abs(ln.x) > abs(ln.z);
        vec2 q = vec2(side ? p.z : p.x, p.y);
        vec3 T = side ? Z : X;
        vec3 a = car_runs(q, 17.0, 31.0, 0.90 * wet) * big, b = car_beads(q, 44.0, 37.0, 0.60 * wet) * small;
        a = a.z > b.z ? a : b;
        lean += (T * a.x + Y * a.y) * a.z * steep;
        water = max(water, a.z * steep);
    }
    return normalize(n + lean * 0.75);
}

void main() {
    // (quality.z: with DLSS upscaling, the size of the 3D image over that of
    // the picture it makes: the textures are filtered for the latter)
    float lod_scale = vp.quality.z > 0.0 ? vp.quality.z : 1.0;
    vec2 duv_dx = dFdx(uv) * lod_scale, duv_dy = dFdy(uv) * lod_scale;
    // Motion vector in pixels; NDC is linear across the screen, so its
    // derivatives give the viewport size without passing it in
    vec2 ndc = clip_now.xy / clip_now.w;
    vec2 px_per_ndc = 1.0 / vec2(dFdx(ndc.x), dFdy(ndc.y));
    out_motion = vec4((clip_before.xy / clip_before.w - ndc) * px_per_ndc, 0.0, 0.0);
    gl_SampleMask[0] = -1;   // a statically written mask must be set on every path
    vec4 col = color;
    // (the polygon's own derivatives, for the wet surfaces, taken where every pixel comes by)
    vec3 dpx = dFdx(view_pos), dpy = dFdy(view_pos);
    if ((flags & DUST) != 0u) {   // only in the translucent pass
        if (vp.quality.x <= -1000.0 || vp.quality.x > 0.0 || vp.fog_color.w < 0.0) discard;
        if ((tex & 3u) == 2u) {   // RAIN: ENHANCED: a drop's streak, bright as the sky it bends towards the eye
            float a = color.a * (1.0 - uv.y * uv.y) * smoothstep(0.0, 0.35, 1.0 - abs(uv.x));
            if (a < 1.0 / 255.0) discard;
            out_color = vec4(vec3(0.74, 0.80, 0.86) + STORM_FLASH * 0.9 * atm.rain.z, a);
            out_glow = vec4(0.0, 0.0, 0.0, a);
            out_motion.w = 0.0;
            return;
        }
        bool puff = (tex & 3u) == 0u;
        // Not in the eye's face: the cloud the camera drives through thins out
        // over the last few metres before it (it would wall the picture off)
        // (the player's own car's cloud, tex bit 4, a little closer: it is only
        // a few metres in front of the chase camera)
        float fade = puff ? ((tex & 16u) != 0u ? smoothstep(0.5, 2.5, -view_pos.z) : smoothstep(0.8, 4.0, -view_pos.z))
                          : smoothstep(0.8, 2.2, -view_pos.z);
        if (atm.soft.x > 0.0) {   // soft where it meets the road and what stands behind, over its size
            float d = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r;
            // (a puff's own soft edge is short: the cloud lies low over the road,
            // and over its whole size it faded into nothing against it)
            float soft = puff ? clamp(params.z * 0.2, 0.1, 0.35) : 0.05;
            if (d > 0.0) fade *= clamp((view_pos.z + 1e-3 / d) / soft, 0.0, 1.0);
        }
        // Where it will not show whatever its pattern is (in the eye's face, at
        // the road, its faded last moments), the pattern is not worked out:
        // a cloud about the camera is many puffs, each over much of the picture
        if (fade * (puff ? color.a * (1.0 - params.x) : 1.0) < 1.0 / 255.0) discard;
        vec4 c = dust();
        c.a *= fade;
        if (c.a < 1.0 / 255.0) discard;
        c.rgb = min(c.rgb, vec3(atm.soft.z > 0.5 ? 8.0 : 1.0));
        float fog = params.y * clamp(vp.params.z + (-view_pos.z) * vp.params.y, 0.0, 1.0);
        if (fog > 0.0) c.rgb = mix(c.rgb, vp.fog_color.rgb * vp.fog_color.a * mist_light(view_pos), fog);
        if (atm.haze.a > 0.0) c.rgb = distance_haze(c.rgb, view_pos, fog);
        out_color = c;
        out_glow = vec4(0.0, 0.0, 0.0, c.a);
        // Where the cloud is dense its own motion, not that of the road behind
        // it: DLAA/DLSS looked for the history of the road there, a frame's
        // travel up the screen, and found the car's bumper (a ghost of it in
        // the dust under the car). Blended over what is behind as the cloud is
        out_motion.w = atm.dust_mv.x > 0.0 ? smoothstep(atm.dust_mv.y, atm.dust_mv.z, c.a) : 0.0;
        return;
    }
    if ((flags & TRANSLATOR) != 0u) col.rgb *= 16.0;

    // Sun shadow pass (fog_color.w < 0): only what stands near the ground casts
    // shadows; canopies and roofs high above would put whole scenes in the dark
    if (vp.fog_color.w < 0.0 && dot(view_pos, vp.sun.xyz) + vp.fog_color.x > vp.fog_color.y) discard;
    if (vp.fog_color.w < 0.0 && glow_sprite(flags)) discard;   // (a camera flash casts no shadow)

    vec4 t = vec4(1.0);
    if ((flags & TEXTURED) != 0u) {
        t = sample_texture(duv_dx, duv_dy);
        if ((flags & INVERT_RGB) != 0u) t.rgb = 1.0 - t.rgb;
        if ((flags & (TEX_ALPHA | ALPHA_TEST)) == 0u) t.a = 1.0;
        if ((flags & ALPHA_TEST) != 0u && t.a < 32.0 / 255.0) discard;
    }

    float ambient = vp.params.x;
    float fixed_shade = params.x;
    // Self-lit polygons as the game colours them (the menus, the selection
    // screens, the cars' painted shine and glass), brighter only with a
    // fixed shade
    if ((flags & LUMINOUS) != 0u && (flags & FIXED_SHADE) != 0u) col.rgb *= 1.0 + fixed_shade + ambient;

    vec4 c = t * col;
    if (c.a < 1.0 / 32.0) discard;
    // Depth of the nearest see-through surface (spec 7.2); effects stay out of
    // it. Not the game's black patch under each car (its shadow: untextured,
    // self-lit): it is made of several shapes laid over each other, which
    // blended one over another came out nearly black; only the nearest shows
    if (vp.quality.x <= -1000.0) {
        bool blob = (flags & (WORLD | LUMINOUS | TEXTURED)) == (WORLD | LUMINOUS) && max(col.r, max(col.g, col.b)) == 0.0;
        if ((flags & (TEX_ALPHA | ALPHA_TEST | LUMINOUS)) != 0u && !blob) discard;
        return;
    }
    // Texture alpha (spec 7.2): solid texels belong to the opaque pass, the
    // see-through ones to the translucent pass. Not the world's self-lit
    // sprites (fire, explosions, the halos of lights and camera flashes): they
    // go whole to the translucent pass. Their solid part took the ambient
    // occlusion, applied between the two passes (a grain over the sprite), and
    // wrote depth that the soft particles faded the rest of the same sprite
    // against (a noisy edge). The sun's shadow pass keeps the split
    bool effect = vp.fog_color.w >= 0.0 &&
                  (flags & (WORLD | TEXTURED | LUMINOUS | TEX_ALPHA | SPECULAR | CAR | ACTOR)) == (WORLD | TEXTURED | LUMINOUS | TEX_ALPHA);
    if ((flags & TEX_ALPHA) != 0u && (vp.quality.x > 0.0 ? c.a < 1.0 || effect : c.a >= 1.0 && !effect)) discard;

    vec3 n = normal;
    float s = 0.0;
    bool sunlit = false;      // the sun lights it: its shadows are looked for
    vec2 sun_count = vec2(-1.0, 0.0);   // traced shadows: this pixel's two rays (sun_probe), -1 where there are none
    if ((flags & LUMINOUS) == 0u) {
        s = (flags & FIXED_SHADE) != 0u ? fixed_shade : dot(vp.sun.xyz, n);
        s = clamp(s, -1.0, 1.0);
        s = max(s, 0.0);
        sunlit = (flags & FIXED_SHADE) == 0u && s > 0.0;
#ifdef RAY_TRACING
        if (sunlit && sun_traced()) sun_count = sun_probe(n);
#endif
    }
    // Its neighbours' counts in the block of 2x2 pixels, taken here where
    // every pixel of the block comes by (a pixel that traced none differs)
    vec2 sun_across = vec2(dFdx(sun_count.x), dFdy(sun_count.x));
#ifdef RAY_TRACING
    // The penumbra's rays over the disc, a quarter here; with them, those of
    // the pixel beside it and of the one above or below
    vec4 sun_part = vec4(0.0);
    if (sun_count.x >= 0.0) sun_part = sun_disc(n, sun_count, sun_across);
    vec2 sun_block = 3.0 * sun_part.xy + sun_first().x * dFdxFine(sun_part.xy) + sun_first().y * dFdyFine(sun_part.xy);
#endif
    // The car's light probes: the sun and the sky where it is (1, 1 for the rest)
    vec2 probe = car_light();
    // The car's sun pixel by pixel (car_shadow), where it is lit at all: the
    // probes' smooth sun stays for its glint and fill
    bool car_pixel = (flags & CAR) != 0u && sun_shadowed();
    float car_sun = probe.x;
    if ((flags & LUMINOUS) == 0u) {
        if (sunlit) {
#ifdef RAY_TRACING
            float shade = sun_count.x >= 0.0 ? traced_shadow(sun_part, sun_block) : sun_shadow(n);
#else
            float shade = sun_shadow(n);
#endif
            shade = mix(shade, 0.8, 0.72 * atm.storm.y);   // (RAIN: hardly a shadow under the clouds)
            s *= shade;
            if (car_pixel) car_sun = shade;
        }
        // (the car in the shade: its sun, and the highlights with it, go;
        // under a roof or beside a wall, some of its sky too)
        if (!car_pixel) s *= probe.x;
        ambient *= probe.y;
        // (and there the open sky lights it more than the game's ambient alone
        // does: a share of the sun it lost, car_shadow.w, less under a roof)
        if ((flags & CAR) != 0u) ambient += atm.car_shadow.w * max(vp.sun.w, 0.0) * (1.0 - car_sun) * probe.y;
        vec3 light = vec3(s * vp.sun.w + ambient);
        // Clear outdoor scenes (SUN): a stronger, warmer sun and a softer,
        // slightly bluer ambient (light from the sky) for more contrast
        if (atm.sunlight.z > 0.0 && (flags & WORLD) != 0u) {
            float w = atm.sunlight.z;
            light = s * vp.sun.w * atm.sunlight.x * vec3(1.0, 1.0 - 0.05 * w, 1.0 - 0.14 * w) +
                    ambient * atm.sunlight.y * vec3(1.0 - 0.06 * w, 1.0, 1.0 + 0.08 * w);
        }
        // Global illumination: the ambient light in the colour of the sky
        if (atm.gi.y > 0.0 && atm.sunlight.z > 0.0) {
            bool clear = (flags & WORLD) != 0u;
            float w = atm.sunlight.z;
            float a = ambient * (clear ? atm.sunlight.y : 1.0);
            light += a * (sky_ambient(n) - (clear ? vec3(1.0 - 0.06 * w, 1.0, 1.0 + 0.08 * w) : vec3(1.0)));
        }
#ifdef RAY_TRACING
        // Global illumination (not in the original; GLOBAL ILLUMINATION): the
        // player's car takes the light the ground and the scenery around it
        // throw back (the rest of the world gets it with the ambient occlusion,
        // ao.frag: this car, in a viewport of its own, is drawn after it. Not
        // the other cars and the people, ACTOR, which are in the world's and
        // have it from there: given both, the flagman at the start, with the
        // sunlit ground all round him, shone like plastic). A few rays over the hemisphere
        // above the bodywork, the same spread for every pixel and every image
        // (smooth over the smoothed normals, and steady)
        if (atm.gi.y > 0.0 && (flags & CAR) != 0u && length(normal) > 0.0) {
            vec3 gn = normalize(normal);
            if (dot(gn, view_pos) > 0.0) gn = -gn;
            vec3 from = view_pos + gn * (0.03 + 0.002 * length(view_pos));
            vec3 gt = normalize(cross(abs(gn.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), gn));
            vec3 gb = cross(gn, gt);
            float world_sun = max(vp.sun.w, 0.0) * (atm.sunlight.z > 0.0 ? atm.sunlight.x : 1.0);
            float world_ambient = ambient * (atm.sunlight.z > 0.0 ? atm.sunlight.y : 1.0);
            vec3 back = vec3(0.0);
            int RAYS = int(atm.gi.z);
            for (int i = 0; i < RAYS; i++) {
                float u = (float(i) + 0.5) / float(RAYS);
                float a = float(i) * 0.618034 * 6.2831853;
                float r = sqrt(u);
                vec3 dir = normalize(gt * (r * cos(a)) + gb * (r * sin(a)) + gn * sqrt(1.0 - u));
                back += rt_bounce(from, dir, atm.gi.w, normalize(vp.sun.xyz), world_sun, world_ambient);
            }
            // (0.6 of it: in full, a white car on the yellow dirt came out cream all over)
            light += back * (0.6 * atm.gi.y / float(RAYS));
        }
#endif
        // Without the traced bounce above (no ray tracing, or GLOBAL
        // ILLUMINATION off) the player's car had only the game's ambient on
        // the sides away from the sun (the other cars, in the world, miss the
        // bounce of the ambient occlusion pass too): beside the arcade, and beside the same
        // car with ray tracing, its white paint came out a dull grey. A fixed
        // fill (0.2 of the sun; 0.1 with the bounce) in the colour of the sunlit dirt road, stronger on the faces
        // turned to the ground, stands in for the light the ground throws back
        // (and the other cars, ACTOR with specular paint, as in the replays
        // and the attract: not the people, who are self-lit cards)
        bool car_body = (flags & CAR) != 0u || (flags & (ACTOR | SPECULAR)) == (ACTOR | SPECULAR);
        // (with the traced bounce, a smaller share: the cars in the world are
        // also darkened by the occlusion pass, and the bounce alone left them
        // darker than without ray tracing)
        float fill = atm.gi.y > 0.0 ? atm.mirror.x : atm.gi.x;
        if (fill > 0.0 && car_body && length(normal) > 0.0) {
            vec3 fn = normalize(normal);
            if (dot(fn, view_pos) > 0.0) fn = -fn;
            float down = 0.5 - 0.5 * dot(fn, normalize(atm.axes[1].xyz));
            float world_sun = max(vp.sun.w, 0.0) * (atm.sunlight.z > 0.0 ? atm.sunlight.x : 1.0);
            // (the ground round a car in the shade is mostly in the shade too: less
            // of it, car_shadow.y; at 0.35 the car came out darker than that ground)
            light += vec3(1.0, 0.92, 0.80) * world_sun * fill * (0.6 + 0.4 * down) * mix(atm.car_shadow.y, 1.0, probe.x) * probe.y;
        }
        // The spotlight: a flat lobe, as in the original
        if ((flags & WORLD) != 0u && atm.spot.z > 0.0) light += atm.spot_color.rgb * spotlight().x;
        c.rgb *= light;
        if ((flags & SPECULAR) != 0u) {
            uint shin = (flags >> 10) & 3u;
            float powers[4] = float[](8.0, 16.0, 32.0, 64.0);
            float scales[4] = float[](1.6, 1.6, 2.4, 3.2);
            float f = pow(max(s, 0.0), powers[shin]) * scales[shin] * params.z * vp.sun.w *
                      (atm.sunlight.z > 0.0 && (flags & WORLD) != 0u ? atm.sunlight.x : 1.0);
            c.rgb += f;
        }
    }
    // Sega Rally 2 (not in the original): clear coat on the cars' paint, and
    // their glass. The game marks both specular; the cars are the player's
    // (CAR: its own viewport) and the others (ACTOR), whose paint is
    // specular. The player's car is in layers: the paint (untextured), its
    // decals, a see-through self-lit shine over the bodywork (with texture
    // alpha: the original's painted reflection, left as it is) and the glass,
    // a see-through self-lit texture without texture alpha over a black base.
    // The sky and the ground are mirrored with the Fresnel rise at grazing
    // angles, and the sun as a glint
    bool shine_layer = (flags & (LUMINOUS | TEX_ALPHA)) == (LUMINOUS | TEX_ALPHA);
    if ((flags & (CAR | ACTOR)) != 0u && (flags & SPECULAR) != 0u && !shine_layer && length(normal) > 0.0) {
        // The cars' normals rebuilt smooth over the bodywork
        // (R3DSceneBuilder::smooth_car_normals): the reflection glides over
        // the panels instead of jumping from facet to facet
        vec3 nn = normalize(normal), eye = normalize(-view_pos);
        if (dot(nn, eye) < 0.0) nn = -nn;
        bool glass = (flags & (LUMINOUS | TEXTURED)) == (LUMINOUS | TEXTURED);
        float ndv = clamp(dot(nn, eye), 0.0, 1.0);
        // Rally cars are not showroom cars: a satin, dusty paint. Less of a
        // mirror (the Fresnel rise held back too), and dirtier low down and on
        // the sides, where the wheels throw the dust, than on the roof and bonnet
        vec3 world_up = normalize(atm.axes[1].xyz);
        float clean = mix(0.35, 1.0, smoothstep(-0.3, 0.7, dot(nn, world_up)));
        // The glass: blotches of dried mud and dust, fixed to it (its texture
        // coordinates), that break the reflection up and veil it, heavier towards
        // its lower edge
        float grime = 0.0;
        if (glass) {
            vec2 g = uv * vec2(9.0, 5.0);
            float blotch = atm_noise(vec3(g, 0.0)) * 0.6 + atm_noise(vec3(g * 3.1, 1.7)) * 0.3 + atm_noise(vec3(g * 9.0, 3.3)) * 0.1;
            grime = smoothstep(0.30, 0.62, blotch + 0.25 * (1.0 - clamp(uv.y, 0.0, 1.0)));
            grime *= 1.0 - 0.85 * atm.rain.y;   // (RAIN: washed off)
            clean = mix(1.0, 0.15, grime);
        }
        // RAIN: ENHANCED: a film of water over the whole car, drops and rivulets on it
        float car_water = 0.0, car_crown = 0.0;
        vec3 smooth_nn = nn;
        if (atm.rain.y > 0.01) {
            nn = wet_car_normal(nn, max(length(dpx), length(dpy)), car_water, car_crown);
            ndv = clamp(dot(nn, eye), 0.0, 1.0);
            clean = mix(clean, 1.0, 0.8 * atm.rain.y);
        }
        float f0 = glass ? 0.12 : 0.06;
        float fres = (f0 + (0.55 - f0) * pow(1.0 - ndv, 5.0)) * clean;
        if (atm.rain.y > 0.01) {
            fres = max(fres, (0.10 + 0.75 * pow(1.0 - ndv, 4.0)) * atm.rain.y * (1.0 - grime));
            fres = mix(fres, max(fres, 0.42), car_water);
            c.rgb *= 1.0 - 0.14 * atm.rain.y;   // wet: deeper
        }
        vec3 r = reflect(-eye, nn);
        float up = dot(r, world_up);
        // Rough: a soft horizon and sky (the glass sharper)
        float soft_h = glass ? 0.04 : 0.18;
        vec3 sky = mix(vec3(0.90, 0.92, 0.95), vec3(0.40, 0.56, 0.85), smoothstep(0.0, 0.6, up));
        sky = mix(sky, vec3(0.42, 0.46, 0.51) + STORM_FLASH * atm.rain.z, atm.storm.y);   // (RAIN: under the clouds)
        vec3 env = mix(mix(vec3(0.42, 0.37, 0.30), vec3(0.22, 0.22, 0.23), atm.rain.y), sky, smoothstep(-soft_h, soft_h, up));   // below: the sunlit dirt road
        // What the paint mirrors, as bright as it is (multiplied by the
        // car's own light, sun plus an ambient of 1, it laid a white veil over it)
        vec3 refl = env * 0.85;
#ifdef RAY_TRACING
        // With ray tracing the world itself: the scenery, the stands and the
        // other cars mirrored where the reflected ray meets them, lit by the
        // sun and the ambient as the scene is, fading into the sky with distance
        if (atm.rt.x > 0.0 && atm.mirror.w > 0.5) {
            vec3 hit_colour;
            float hit_dist;
            vec3 from = view_pos + nn * (0.03 + 0.002 * length(view_pos));
            if (rt_trace_surface(from, r, 250.0, RT_LOW | RT_HIGH | RT_ACTOR, hit_colour, hit_dist)) {
                vec3 lit = hit_colour * clamp(0.45 + 0.55 * max(vp.sun.w, 0.0), 0.0, 1.0);
                // The paint blurs what it mirrors (half the sharp image, half
                // the soft surroundings); the glass keeps it
                lit = mix(lit, refl, glass ? 0.15 : 0.5);
                refl = mix(lit, refl, smoothstep(60.0, 250.0, hit_dist));
            }
        }
#endif
        bool traced = false;
#ifdef RAY_TRACING
        traced = atm.rt.x > 0.0 && atm.mirror.w > 0.5;
#endif
        if (atm.rain.y > 0.05 && atm.ssr.x > 0.5 && !traced) {
            vec3 seen;
            float trust;
            if (screen_reflection(view_pos + nn * (0.04 + 0.002 * length(view_pos)), r, seen, trust))
                refl = mix(refl, seen, trust * (glass ? 0.9 : 0.85));
        }
        c.rgb = mix(c.rgb, refl, clamp(fres, 0.0, 1.0));
        if (car_water > 0.0) {
            // A drop is a lens: dark towards the sky's side, bright at the other, and a glint on top
            c.rgb *= 1.0 + 0.55 * car_water * clamp(dot(smooth_nn - nn, world_up) * 1.6, -0.7, 1.0);
            c.rgb += (vec3(0.62, 0.68, 0.74) + STORM_FLASH * atm.rain.z) * pow(max(dot(nn, normalize(world_up + 0.6 * eye)), 0.0), 40.0) * 0.55 * car_water;
        }
        c.rgb += vec3(0.50, 0.54, 0.58) * car_crown * 0.7;
        if (glass)   // the dust itself: a dull, light brown film, lit like the car
            c.rgb = mix(c.rgb, vec3(0.55, 0.48, 0.38) * (ambient + 0.6 * max(vp.sun.w, 0.0)), 0.6 * grime);
        if (length(vp.sun.xyz) > 0.01) {
            // a sharp glint on the glass, a broad sheen on the satin paint
            float glint = pow(max(dot(r, normalize(vp.sun.xyz)), 0.0), glass ? 900.0 : 60.0);
            // (in the shade the glass's goes; some of the paint's broad sheen stays, car_shadow.z)
            float sheen_sun = glass ? car_sun : mix(atm.car_shadow.z, 1.0, car_sun);
            c.rgb += vec3(1.0, 0.97, 0.9) * glint * (glass ? 2.0 : 0.35) * clean * vp.sun.w * sheen_sun;
        }
    }
    // RAIN: ENHANCED: the world wet, its self-lit trees and people under the
    // clouds too (the rest has less sun already, r3d_rain.cpp)
    bool storm = (atm.storm.x > 0.0 || atm.rain.y > 0.0) && (flags & WORLD) != 0u && vp.fog_color.w >= 0.0;
    bool storm_dome = storm && length(view_pos) > 1.5 * atm.range.y;
    if (storm && !storm_dome) {
        if ((flags & LUMINOUS) != 0u) {
            c.rgb *= 1.0 - 0.34 * atm.storm.y + 0.8 * atm.rain.z;
        } else if ((flags & (CAR | ACTOR | TEX_ALPHA | TEXTURED)) == TEXTURED) {
            vec3 face = normalize(cross(dpx, dpy));
            if (dot(face, view_pos) > 0.0) face = -face;
            c.rgb = wet_surface(c.rgb, face, t.rgb);
        }
    }
    // The original clips the light at white; with HDR lighting the highlights
    // (sunlit surfaces, fire, specular) keep going and the composition's tone
    // curve rolls them off
    c.rgb = min(c.rgb, vec3(atm.soft.z > 0.5 ? 8.0 : 1.0));

    float fog = params.y * clamp(vp.params.z + (-view_pos.z) * vp.params.y, 0.0, 1.0);
    vec3 fog_color = vp.fog_color.rgb * vp.fog_color.a;
    if ((flags & WORLD) != 0u && fog > 0.0) fog_color = fog_color * mist_light(view_pos) + atm.spot_fog.rgb * spotlight().y;
    c.rgb = mix(c.rgb, fog_color, fog);
    // Optional distance haze
    if ((flags & WORLD) != 0u && atm.haze.a > 0.0)
        c.rgb = distance_haze(c.rgb, view_pos, fog);
    float bolt_halo = 0.0;
    if (storm) {
        vec3 d = vec3(dot(atm.axes[0].xyz, view_pos), dot(atm.axes[1].xyz, view_pos), dot(atm.axes[2].xyz, view_pos));
        float dist = length(d);
        if (storm_dome) {
            d /= dist;
            float there;
            vec3 clouds = storm_sky(d, there);
            c.rgb = mix(c.rgb, clouds, 0.92 * there) + STORM_FLASH * storm_bolt(d, bolt_halo);
        } else {   // the farther, the more rain in between
            c.rgb = mix(c.rgb, STORM_GREY + STORM_FLASH * 0.3 * atm.rain.z, (0.22 * atm.storm.y + 0.58 * atm.rain.x) * (1.0 - exp(-dist / 260.0)));
        }
    }
    // Opaque pass: the colour written is always solid, since a filtered alpha
    // would let the 2D background show through. With MSAA, alpha-tested edges
    // become partial sample coverage instead (smooth foliage outlines).
    if (vp.quality.x > 0.0) {
        int samples = int(vp.quality.x);
        // DLAA: per-frame noise seed in the fractional part (0 = none)
        float seed = fract(vp.quality.x);
        if (samples > 1 && (flags & ALPHA_TEST) != 0u) {
            int covered = clamp(int(t.a * float(samples) + 0.5), 0, samples);
            if (covered == 0) discard;
            gl_SampleMask[0] = (1 << covered) - 1;
        } else if (seed > 0.0 && (flags & ALPHA_TEST) != 0u) {
            // The same partial coverage spread over frames: the pixel is kept
            // with probability alpha and DLAA averages the frames into a
            // smooth outline. Interleaved gradient noise, shifted every frame.
            float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
            if (t.a < fract(noise + seed)) discard;
        }
        c.a = 1.0;
    }
    // Soft particles: smoke, fire and other translucent surfaces of the world
    // fade out where they meet what stands behind them, instead of a hard line.
    // Textured ones only: the game's untextured black patch under each car (its
    // shadow) lies 3 cm over the road once the car is set down on it
    // (settle_player_car), and faded over 2 m it was gone
    // Not what lies on the surface behind it (atm.soft.x 2): the tyre tracks
    // the game lays on the sand, a few centimetres over it, were faded to
    // nothing. Told by its distance from the eye changing across the screen
    // as that of the surface behind does (a sprite standing in the ground, a
    // cloud, change otherwise)
    if (vp.quality.x < 0.0 && atm.soft.x > 0.0 && (flags & (WORLD | TEXTURED)) == (WORLD | TEXTURED)) {
        ivec2 at = ivec2(gl_FragCoord.xy), last = textureSize(scene_depth, 0) - 1;
        float d = texelFetch(scene_depth, at, 0).r;
        bool lying = false;
        if (atm.soft.x > 1.5 && d > 0.0 && at.x < last.x && at.y < last.y) {
            float dx = texelFetch(scene_depth, at + ivec2(1, 0), 0).r, dy = texelFetch(scene_depth, at + ivec2(0, 1), 0).r;
            if (dx > 0.0 && dy > 0.0) {
                vec2 behind = vec2(1e-3 / dx - 1e-3 / d, 1e-3 / dy - 1e-3 / d);   // the surface behind: its distance's change a pixel on
                vec2 own = vec2(dFdx(-view_pos.z), dFdy(-view_pos.z));
                float size = abs(behind.x) + abs(behind.y) + abs(own.x) + abs(own.y);
                lying = size > 1e-6 && abs(behind.x - own.x) + abs(behind.y - own.y) < 0.15 * size;
            }
        }
        if (d > 0.0 && !lying) c.a *= clamp((view_pos.z + 1e-3 / d) / atm.soft.y, 0.0, 1.0);
    }
    out_color = c;
    // Bloom source: fire, explosions and lights are drawn unlit (luminous);
    // only their bright part glows. Everything else writes no glow, so it
    // hides the glow of what is behind it.
    float peak = max(c.r, max(c.g, c.b));
    bool glows = (flags & (LUMINOUS | WORLD)) == (LUMINOUS | WORLD);
    // ... and, more gently, whatever else of the world is very bright (sunlit
    // surfaces and highlights above white with HDR lighting)
    vec3 glow = glows ? c.rgb * smoothstep(0.6, 1.0, peak)
                      : (flags & WORLD) != 0u ? c.rgb * smoothstep(0.75, 1.6, peak) * 0.6 : vec3(0.0);
    // The lightning glows, not the whole sky and the wet road it lights up
    if (storm) glow = glow * (1.0 - clamp(1.5 * atm.rain.z, 0.0, 0.85)) + vec3(0.72, 0.84, 1.0) * bolt_halo;
    out_glow = vec4(glow, c.a);
}
