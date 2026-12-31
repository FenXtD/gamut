#version 450
// SPDX-License-Identifier: Apache-2.0
// GAMUT_REVZ_VARIANT (ADR-1652): the "#revz" variant reads a reversed depth buffer (1 at the near
// plane, 0 at the far plane) and SCENE_DEPTH converts it, and gl_FragCoord.z, to 0 near .. 1 far.
#ifdef GAMUT_REVERSED_Z
#define SCENE_DEPTH(d) (1.0 - (d))
#else
#define SCENE_DEPTH(d) (d)
#endif
// Anti-aliased strand hair (ADR-0988): the two cheap passes of the blended strand composite.
// Strand ribbons are drawn a pixel wider than the hair (strand.vert, params[1].x) and each
// fragment computes the exact share of its pixel the fibre covers (strand_alpha, a box filter
// across the strand). Fragments the hair covers fully were drawn opaque in the forward pass; the
// rest are tested against the opaque depth here and
//   mode 0 (hair_front): write the view distance of the nearest one (depth tested and written),
//   mode 1 (hair_coverage): multiply the pixel's transmittance by (1 - alpha), so it ends as the
//                           product over every strand in the pixel, independent of order.
// pbr.frag then adds every fragment's shaded colour weighted by alpha and its distance behind the
// nearest strand, and hair_resolve.frag blends their weighted mean over the scene by 1 - the
// transmittance (McGuire and Bavoil 2013, with the hair-specific weight of Frostbite 2019).
layout(location = 0) in vec3 v_world_pos;
layout(location = 2) in vec2 v_uv;
layout(location = 5) in vec3 v_lightmap; // xy: drawn ribbon width and true width in pixels
layout(set = 2, binding = 0) uniform sampler2D u_scene_depth;
layout(set = 3, binding = 0) uniform HairBlend {
    vec4 camera; // xyz camera position, w: mode
} u;
layout(location = 0) out vec4 o_value;

// Box-filtered coverage of a pixel by a fibre of width w centred d pixels away.
float strand_alpha() {
    float d = abs(v_uv.x - 0.5) * v_lightmap.x;
    float h = 0.5 * v_lightmap.y;
    return clamp(min(d + 0.5, h) - max(d - 0.5, -h), 0.0, 1.0);
}

void main() {
    float a = strand_alpha();
    if (a <= 0.0 || a >= 0.995) discard;
    if (SCENE_DEPTH(gl_FragCoord.z) > SCENE_DEPTH(texelFetch(u_scene_depth, ivec2(gl_FragCoord.xy), 0).r)) discard;
    if (u.camera.w < 0.5) {
        o_value = vec4(distance(v_world_pos, u.camera.xyz), 0.0, 0.0, 1.0);
    } else {
        o_value = vec4(1.0 - a);
    }
}
