#version 450
// SPDX-License-Identifier: Apache-2.0
// GAMUT_REVZ_VARIANT (ADR-1652): the "#revz" variant reads a reversed depth buffer (1 at the near
// plane, 0 at the far plane) and SCENE_DEPTH converts it, and gl_FragCoord.z, to 0 near .. 1 far.
#ifdef GAMUT_REVERSED_Z
#define SCENE_DEPTH(d) (1.0 - (d))
#else
#define SCENE_DEPTH(d) (d)
#endif
// Depth-aware 4x4 blur matching the 4x4 period of the SSAO rotation noise. Red is ambient
// occlusion, green the sun contact shadow (ADR-0183), blue and alpha the contact shadows of two
// local lights (ADR-1501); all share the weights.
layout(location = 0) in vec2 v_uv;
layout(set = 2, binding = 0) uniform sampler2D u_ao;
layout(set = 2, binding = 1) uniform sampler2D u_depth;
layout(set = 3, binding = 0) uniform Blur {
    vec4 proj;   // view z = proj.x / (depth * proj.y + proj.z)
    vec4 screen; // xy: 1 / ao size
} u;
layout(location = 0) out vec4 out_ao;
float view_z(vec2 uv) { return u.proj.x / (SCENE_DEPTH(textureLod(u_depth, uv, 0.0).r) * u.proj.y + u.proj.z); }
void main() {
    float z0 = view_z(v_uv);
    // Depth weights against the local plane, not against z0 (ADR-0593): a wall seen at a grazing
    // angle changes depth fast across the screen, so comparing with z0 rejected every neighbour
    // and the blur kept only the centre texel, leaving the 4x4 rotation pattern as stripes.
    // The slope is the smaller of the one-sided differences, so it does not straddle an edge.
    vec2 s = u.screen.xy;
    float zr = view_z(v_uv + vec2(s.x, 0.0)) - z0, zl = z0 - view_z(v_uv - vec2(s.x, 0.0));
    float zt = view_z(v_uv + vec2(0.0, s.y)) - z0, zb = z0 - view_z(v_uv - vec2(0.0, s.y));
    vec2 slope = vec2(abs(zr) < abs(zl) ? zr : zl, abs(zt) < abs(zb) ? zt : zb);
    vec4 sum = vec4(0.0);
    float wsum = 0.0;
    for (int y = -2; y < 2; ++y)
        for (int x = -2; x < 2; ++x) {
            vec2 o = vec2(x, y) + 0.5;
            vec2 uv = v_uv + o * s;
            float w = 1.0 / (1e-3 + abs(view_z(uv) - (z0 + dot(slope, o))) / max(abs(z0), 1e-3) * 40.0);
            sum += textureLod(u_ao, uv, 0.0) * w;
            wsum += w;
        }
    out_ao = sum / max(wsum, 1e-5);
}
