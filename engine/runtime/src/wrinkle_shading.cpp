// SPDX-License-Identifier: Apache-2.0
// Expression wrinkle shading (ADR-1381); see wrinkle_shading.hpp.
#include "gamut/runtime/wrinkle_shading.hpp"

namespace gamut::runtime {

std::string_view wrinkle_surface_code() noexcept {
    return R"glsl(
// Built-in expression wrinkle surface (ADR-1381, engine/runtime wrinkle_shading). params[t][c]:
// region on mask t channel c, 2 x map + weight (0 = at rest).
uniform sampler2DArray wrinkle_normals : hint_normal;
uniform sampler2DArray wrinkle_colors;
uniform sampler2DArray wrinkle_masks;
void surface(SurfaceInput i, inout Surface s) {
    // Explicit gradients: the fetches below sit in per-pixel branches.
    float bias = exp2(lighting.camera_forward.w);
    vec2 dx = dFdx(i.uv) * bias, dy = dFdy(i.uv) * bias;
    vec3 f = vec3(0.0);
    for (int t = 0; t < 4; ++t) {
        vec4 p = i.params[t];
        if (max(max(p.x, p.y), max(p.z, p.w)) <= 0.0) continue; // uniform per draw
        vec4 m = textureGrad(wrinkle_masks, vec3(i.uv, float(t)), dx, dy);
        for (int c = 0; c < 4; ++c) {
            float v = p[c];
            if (v <= 0.0) continue;
            int map = clamp(int(floor((v - 1e-5) * 0.5)), 0, 2);
            f[map] += (v - 2.0 * float(map)) * m[c];
        }
    }
    f = clamp(f, 0.0, 1.0);
    if (max(f.x, max(f.y, f.z)) <= 1e-4) return;
    vec3 base = textureGrad(u_base_color, i.uv, dx, dy).rgb;
    vec3 c = base;
    vec3 tn = material.flags.x > 0.5 ? textureGrad(u_normal_map, i.uv, dx, dy).xyz * 2.0 - 1.0 : vec3(0.0, 0.0, 1.0);
    for (int k = 0; k < 3; ++k) {
        if (f[k] <= 0.0) continue;
        vec3 wn = textureGrad(wrinkle_normals, vec3(i.uv, float(k)), dx, dy).xyz * 2.0 - 1.0;
        tn = normalize(mix(tn, wn, f[k]));
        c = mix(c, textureGrad(wrinkle_colors, vec3(i.uv, float(k)), dx, dy).rgb, f[k]);
    }
    s.base_color += (c - base) * material.base_color.rgb * i.vertex_color.rgb;
    tn.xy *= material.params.z;
    vec3 N = normalize(i.vertex_normal);
    vec3 T = normalize(v_tangent.xyz - N * dot(N, v_tangent.xyz));
    vec3 B = cross(N, T) * v_tangent.w;
    s.normal = normalize(mat3(T, B, N) * tn);
}
)glsl";
}

} // namespace gamut::runtime
