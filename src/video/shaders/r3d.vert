#version 460
#extension GL_GOOGLE_include_directive : require
#ifdef RAY_TRACING
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_ray_query : require
#endif
// Real3D polygons. Vertices arrive already in view space (GL convention);
// this only projects them with the viewport's reverse-Z frustum. Built with
// RAY_TRACING it also traces the light of the dust (dust_light), once for
// each corner of a puff, not for each of its pixels.
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec3 in_nrm;
layout(location = 2) in vec2 in_uv;
layout(location = 3) in vec4 in_color;   // RGBA8 unorm
layout(location = 4) in uint in_tex;
layout(location = 5) in uint in_flags;
layout(location = 6) in vec3 in_params;  // fixed shade, fog intensity, specular coefficient
layout(location = 7) in uint in_replace; // texture pack slot (0 = original texture)
layout(location = 8) in vec3 in_prev;    // position in the previous game frame

layout(push_constant) uniform Viewport {
    mat4 proj;
    vec4 sun;        // xyz direction (view space), w intensity
    vec4 fog_color;  // rgb, a = fog ambient
    vec4 params;     // ambient, fog density, fog start, interpolation of the previously
                     // displayed image (motion vectors for DLAA)
    vec4 quality;    // MSAA samples (negative in the translucent pass, -1000 in its depth
                     // pre-pass), max anisotropic taps
                     // (0 = no mipmaps), HUD shift (NDC), interpolation between the previous
                     // and current game frame
    vec4 cam0;       // FREE CAMERA (photo mode; the main pass only): xyz where it is, w 1 while the game stands still for it
    vec4 cam1;       // cos and sin of its yaw, cos and sin of its pitch
} vp;

layout(location = 0) out vec3 view_pos;
layout(location = 1) out vec3 normal;
layout(location = 2) out vec2 uv;
layout(location = 3) out vec4 color;
layout(location = 4) flat out uint tex;
layout(location = 5) flat out uint flags;
layout(location = 6) out vec3 params;
layout(location = 7) flat out uint replace;
layout(location = 8) out vec4 clip_now;    // this image and the previous one, for motion vectors
layout(location = 9) out vec4 clip_before;
layout(location = 10) out vec4 dust_light; // DUST: the light bounced onto it (rgb), how much of the sun reaches it (a)

#ifdef RAY_TRACING
layout(set = 0, binding = 0) uniform usampler2D texture_ram;
layout(set = 0, binding = 1) uniform sampler2D replacements[];
#define ATMOSPHERE_BINDING 2
#include "atmosphere.glsl"
#define RT_SET 0
#include "raytrace.glsl"

// Sega Rally 2, DUST: ENHANCED (r3d_dust.cpp): the particles in the light of
// the place they are in (not in the original). With the traced sun shadows,
// a ray towards the sun from the middle of the puff: under the trees and
// behind a car the dust is in their shade. With the global illumination,
// four rays down and out to the sides: what the ground and the boards
// around throw back. The four corners of a puff trace the same rays (its
// middle is worked out from each), so it is lit evenly
vec4 traced_dust_light(vec3 pos) {
    vec3 up = normalize(atm.axes[1].xyz);
    vec3 centre = pos;
    float size = 0.1;
    if ((in_tex & 3u) == 0u) {   // a puff: upright, facing the eye (in_nrm), in_params.z its half side
        vec3 d = normalize(in_nrm);
        vec3 r = normalize(cross(up, d) + vec3(1e-5, 0.0, 0.0)), u = cross(d, r);
        size = in_params.z;
        centre = pos - (r * in_uv.x + u * in_uv.y) * size;
    }
    vec3 L = normalize(vp.sun.xyz);
    vec4 light = vec4(0.0, 0.0, 0.0, 1.0);
    // (from a little way towards the sun: the puff's middle may be in the ground)
    vec3 from = centre + L * (0.05 + 0.3 * size);
    if (atm.rt.x > 0.0 && vp.sun.w > 0.0)
        light.a = mix(1.0, rt_light(from, L, 2000.0, RT_LOW | RT_ACTOR), atm.shadow.x);
    if (atm.gi.y > 0.0) {
        float sun = max(vp.sun.w, 0.0) * (atm.sunlight.z > 0.0 ? atm.sunlight.x : 1.0);
        float ambient = vp.params.x * (atm.sunlight.z > 0.0 ? atm.sunlight.y : 1.0);
        vec3 x = normalize(cross(abs(up.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0), up)), z = cross(up, x);
        vec3 above = centre + up * (0.05 + 0.3 * size);
        for (int i = 0; i < 4; i++) {
            float a = (float(i) + 0.5) * 1.5707963;
            light.rgb += rt_bounce(above, normalize(x * cos(a) + z * sin(a) - up * 0.7), atm.gi.w, L, sun, ambient);
        }
        light.rgb *= 0.6 * atm.gi.y / 4.0;
    }
    return light;
}
#endif
// The translucent pass must land exactly on the depth its pre-pass wrote
invariant gl_Position;

void main() {
    // Displays faster than the game: positions in between its frames
    vec3 pos = mix(in_prev, in_pos, vp.quality.w);
    view_pos = pos;
    normal = in_nrm;
    uv = in_uv;
    color = in_color;
    tex = in_tex;
    flags = in_flags;
    params = in_params;
    replace = in_replace;
    // The viewport's lens at this image's t, and at the previous image's in
    // the projection's places that are otherwise 0 when column 0 row 3 says
    // so (R3DRenderer: R3DScene::proj_at; the attract's camera zooms every frame)
    mat4 lens = vp.proj, lens_before = vp.proj;
    if (vp.proj[0][3] == 1.0) {
        lens[0][1] = 0.0, lens[0][2] = 0.0, lens[0][3] = 0.0, lens[1][0] = 0.0, lens[1][2] = 0.0;
        lens_before = lens;
        lens_before[0][0] = vp.proj[0][1], lens_before[1][1] = vp.proj[0][2], lens_before[2][0] = vp.proj[1][0], lens_before[2][1] = vp.proj[1][2];
    }
    vec3 seen = pos, seen_before = mix(in_prev, in_pos, vp.params.w);
    if (vp.proj[0][3] == 1.0 && vp.cam0.w > 0.5) {
        // FREE CAMERA: the picture as seen from the moved and turned camera. Only the screen position moves
        // (view_pos stays the game camera's, so the light, the fog and the shadows are as they were)
        for (int i = 0; i < 2; i++) {
            vec3 q = (i == 0 ? pos : seen_before) - vp.cam0.xyz;
            q = vec3(vp.cam1.x * q.x - vp.cam1.y * q.z, q.y, vp.cam1.y * q.x + vp.cam1.x * q.z);   // yaw
            q = vec3(q.x, vp.cam1.z * q.y + vp.cam1.w * q.z, -vp.cam1.w * q.y + vp.cam1.z * q.z);  // pitch
            if (i == 0) seen = q; else seen_before = q;
        }
    }
    gl_Position = lens * vec4(seen, 1.0);
    vec4 before = vp.proj[0][3] == 1.0 && vp.cam0.w > 0.5 ? gl_Position : lens_before * vec4(seen_before, 1.0);
    clip_now = gl_Position;
    clip_before = before;
    dust_light = vec4(0.0, 0.0, 0.0, 1.0);
#ifdef RAY_TRACING
    // (in the translucent pass, where it is drawn: not in its depth pre-pass)
    if ((in_flags & DUST) != 0u && vp.quality.x < 0.0 && vp.quality.x > -1000.0 && vp.fog_color.w >= 0.0)
        dust_light = traced_dust_light(pos);
#endif
}
