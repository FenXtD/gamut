#version 450
// SPDX-License-Identifier: Apache-2.0
// GAMUT_REVZ_VARIANT (ADR-1652): the "#revz" variant reads a reversed depth buffer (1 at the near
// plane, 0 at the far plane) and SCENE_DEPTH converts it, and gl_FragCoord.z, to 0 near .. 1 far.
#ifdef GAMUT_REVERSED_Z
#define SCENE_DEPTH(d) (1.0 - (d))
#else
#define SCENE_DEPTH(d) (d)
#endif
// Mirror shading (ADR-0282). The pass has no depth attachment: it tests against the sampled
// opaque depth itself, so geometry in front of the glass hides it. The mirror that owns the
// frame's planar reflection projects its points through the mirrored view (whose image is stored
// upside down, see PlanarReflectionView) and samples it; others show a dull fallback colour. A
// milky haze (old, dirty glass) mixes a desaturated reflection with the fallback. The result is
// blended over the backing by the reflectance.
layout(set = 2, binding = 0) uniform sampler2D u_depth;
layout(set = 2, binding = 1) uniform sampler2D u_planar;
layout(set = 3, binding = 0) uniform Params {
    mat4 planar_vp; // world -> planar reflection clip
    vec4 tint;      // rgb silvering colour, a reflectance
    vec4 fallback;  // rgb colour without a planar view, a haze
    vec4 screen;    // xy 1 / render size, z samples the planar reflection
} u;
layout(location = 0) in vec3 v_world;
layout(location = 0) out vec4 out_color;

vec2 to_uv(vec4 clip) { return vec2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5); }

void main() {
    vec2 suv = gl_FragCoord.xy * u.screen.xy;
    float scene_depth = SCENE_DEPTH(textureLod(u_depth, suv, 0.0).r);
    if (SCENE_DEPTH(gl_FragCoord.z) > scene_depth) discard; // behind opaque geometry
    vec3 reflected = u.fallback.rgb;
    if (u.screen.z > 0.5) {
        vec4 pc = u.planar_vp * vec4(v_world, 1.0);
        if (pc.w > 1e-4) reflected = textureLod(u_planar, clamp(to_uv(pc), vec2(0.0), vec2(1.0)), 0.0).rgb;
    }
    vec3 silvered = reflected * u.tint.rgb;
    float luma = dot(silvered, vec3(0.2126, 0.7152, 0.0722));
    vec3 color = mix(silvered, vec3(luma) * 0.7 + u.fallback.rgb, clamp(u.fallback.a, 0.0, 1.0));
    out_color = vec4(color, clamp(u.tint.a, 0.0, 1.0));
}
