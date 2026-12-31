#version 450
// SPDX-License-Identifier: Apache-2.0
// GAMUT_REVZ_VARIANT (ADR-1652): the "#revz" variant reads a reversed depth buffer (1 at the near
// plane, 0 at the far plane) and SCENE_DEPTH converts it, and gl_FragCoord.z, to 0 near .. 1 far.
#ifdef GAMUT_REVERSED_Z
#define SCENE_DEPTH(d) (1.0 - (d))
#else
#define SCENE_DEPTH(d) (d)
#endif
// Water shading (ADR-0095): analytic Gerstner normals plus distance-faded ripples, Schlick
// Fresnel between an environment reflection and the refracted scene, Beer-Lambert absorption
// over the water thickness reconstructed from scene depth, GGX sun glint, shoreline and crest
// foam, the scene's distance fog and a soft edge where the surface meets geometry. The pass has
// no depth attachment: it tests against sampled opaque depth itself (water depth is written by
// a following depth-only pass). Screen-space reflections (ADR-0196) march the reflected ray
// through the opaque depth and fetch the hit from the scene copy; misses and fades fall back to the
// environment, so off-screen objects reflect the sky as before. Planar reflections (ADR-0260):
// the surface at the reflection plane's height instead samples the scene rendered from the mirrored
// camera, offset by the wave normal, so objects off screen or behind others reflect too. FFT
// ocean surfaces (ADR-0261) take their normal and crest Jacobian from the uploaded tile.
layout(set = 2, binding = 0) uniform sampler2D u_scene; // copy of the HDR colour before water
layout(set = 2, binding = 1) uniform sampler2D u_depth;
layout(set = 2, binding = 2) uniform samplerCube u_env;
layout(set = 2, binding = 3) uniform sampler2D u_planar; // mirrored scene (ADR-0260), stored upside down
layout(set = 2, binding = 4) uniform sampler2D u_ocean;  // ADR-0261: xyz normal, w Jacobian (repeating tile)
layout(set = 2, binding = 5) uniform sampler2DShadow u_shadow; // ADR-1349: sun cascades
layout(set = 3, binding = 0) uniform Params {
    mat4 inv_view_proj; // jittered, matches the depth buffer
    vec4 camera;        // xyz position, w time (s)
    vec4 sun_dir;       // xyz towards the sun
    vec4 sun_color;     // rgb radiance
    vec4 shallow;       // rgb transmission tint, w clarity (m)
    vec4 deep;          // rgb water body colour, w foam amount
    vec4 params;        // x refraction, y roughness, z environment map present, w its max mip
    vec4 env;           // x intensity, y rotation (rad), z rest height
    vec4 sky;           // rgb zenith radiance
    vec4 horizon;       // rgb horizon radiance
    vec4 ground;        // rgb ground radiance
    vec4 screen;        // xy 1 / render size
    vec4 fog_color;     // rgb, w mode
    vec4 fog_params;    // x start, y end, z density, w max opacity
    vec4 wave_a[4];
    vec4 wave_b[4];
    mat4 view_proj; // jittered, matches the depth buffer (ADR-0196)
    vec4 ssr;       // x steps (0 = off), y max distance (m), z thickness (m), w intensity
    mat4 planar_vp; // world -> planar reflection clip (ADR-0260)
    vec4 planar;    // x this surface samples the planar reflection, y wave distortion (uv)
    vec4 ocean;     // x 1 / tile size of the FFT ocean (0 = none)
    // ADR-1349: sun shadows, as pbr.frag's lighting block.
    vec4 shadow_on;      // x 1 = sample the sun cascades
    vec4 camera_forward; // xyz view direction
    vec4 shadow_params;  // x atlas texel, y depth bias, z normal bias (texels), w cascade count
    vec4 cascade_params; // y atlas tile scale, z transition fraction
    vec4 cascade_splits; // far view depth of each cascade
    vec4 cascade_texel;  // world-space texel size of each cascade
    mat4 cascade_vp[4];
} u;
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec2 v_rest;
layout(location = 0) out vec4 out_color;
// GAMUT_REACTIVE_VARIANT: the "#reactive" build also writes the TAA reactive mask (ADR-0143), an
// R8 second target blended like the colour: how much the resolve should trust this frame here.
#ifdef GAMUT_REACTIVE
layout(location = 1) out vec4 out_reactive;
#endif

float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float value_noise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    vec2 w = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(i), hash(i + vec2(1, 0)), w.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), w.x), w.y);
}
// ADR-1349: sun visibility at the displaced surface point, from the cascade that holds it (2x2
// hardware PCF taps half a texel apart; the last cascade fades out at the shadow distance), offset
// along the wave normal by the cascade's normal bias so the waves do not shadow themselves.
float sun_shadow(vec3 p, vec3 N) {
    if (u.shadow_on.x < 0.5) return 1.0;
    float depth = dot(p - u.camera.xyz, u.camera_forward.xyz);
    int count = int(u.shadow_params.w);
    int c = 0;
    while (c < count - 1 && depth > u.cascade_splits[c]) ++c;
    float far_d = u.cascade_splits[c];
    if (depth > far_d) return 1.0;
    vec4 p4 = u.cascade_vp[c] * vec4(p + N * (u.cascade_texel[c] * u.shadow_params.z), 1.0);
    vec3 q = p4.xyz / p4.w;
    if (q.z > 1.0) return 1.0;
    vec2 uv = q.xy * vec2(0.5, -0.5) + 0.5;
    float tile = u.cascade_params.y;
    vec2 origin = vec2(float(c & 1), float(c >> 1)) * tile;
    float texel = u.shadow_params.x;
    vec2 lo = origin + vec2(texel * 1.5), hi = origin + vec2(tile - texel * 1.5);
    vec2 auv = clamp(origin + uv * tile, lo, hi);
    float z = q.z - u.shadow_params.y;
    vec2 h = vec2(texel * 0.5);
    float s = 0.25 * (texture(u_shadow, vec3(clamp(auv + vec2(-h.x, -h.y), lo, hi), z)) +
                      texture(u_shadow, vec3(clamp(auv + vec2(h.x, -h.y), lo, hi), z)) +
                      texture(u_shadow, vec3(clamp(auv + vec2(-h.x, h.y), lo, hi), z)) +
                      texture(u_shadow, vec3(clamp(auv + vec2(h.x, h.y), lo, hi), z)));
    if (c == count - 1) {
        float near_d = c == 0 ? 0.0 : u.cascade_splits[c - 1];
        float t = (depth - near_d) / max(far_d - near_d, 1e-4);
        s = mix(1.0, s, clamp((1.0 - t) / max(u.cascade_params.z, 1e-4), 0.0, 1.0));
    }
    return s;
}
vec3 world_at(vec2 suv, float depth) {
    vec4 wp = u.inv_view_proj * vec4(suv.x * 2.0 - 1.0, 1.0 - suv.y * 2.0, depth, 1.0);
    return wp.xyz / wp.w;
}
// Interleaved gradient noise (Jimenez 2014): per-pixel ray start offset, averaged away by TAA.
float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }
vec2 to_uv(vec4 clip) { return vec2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5); }

// Screen-space reflection (ADR-0196): marches `steps` points along R with quadratically growing
// spacing, projects each into the depth buffer and reports the first point that lies behind the
// opaque surface by less than the thickness (camera distance, so the test does not depend on the
// depth encoding), refined by a binary search. Returns the hit colour in rgb and its confidence in
// a: fading at the screen border and towards the ray's end so reflections do not pop.
vec4 trace_reflection(vec3 origin, vec3 R) {
    int steps = int(u.ssr.x + 0.5);
    if (steps <= 0) return vec4(0.0);
    float max_dist = u.ssr.y;
    float jitter = ign(gl_FragCoord.xy);
    float prev_t = 0.0;
    for (int i = 1; i <= 64; ++i) {
        if (i > steps) break;
        float f = (float(i) - 1.0 + jitter) / float(steps);
        float t = max_dist * f * f + 0.05;
        vec4 clip = u.view_proj * vec4(origin + R * t, 1.0);
        if (clip.w <= 1e-4) break;
        vec2 uv = to_uv(clip);
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) break;
        float d = SCENE_DEPTH(textureLod(u_depth, uv, 0.0).r);
        if (d < 1.0) {
            vec3 p = origin + R * t;
            float ray_d = length(p - u.camera.xyz);
            float scene_d = length(world_at(uv, d) - u.camera.xyz);
            float thick = u.ssr.z + 0.02 * scene_d + (t - prev_t);
            if (ray_d > scene_d && ray_d - scene_d < thick) {
                float lo = prev_t, hi = t;
                for (int k = 0; k < 6; ++k) {
                    float mid = 0.5 * (lo + hi);
                    vec4 mc = u.view_proj * vec4(origin + R * mid, 1.0);
                    vec2 muv = to_uv(mc);
                    float md = SCENE_DEPTH(textureLod(u_depth, muv, 0.0).r);
                    float mray = length(origin + R * mid - u.camera.xyz);
                    float mscene = md < 1.0 ? length(world_at(muv, md) - u.camera.xyz) : 1e9;
                    if (mray > mscene) { hi = mid; uv = muv; }
                    else lo = mid;
                }
                vec2 edge = min(uv, 1.0 - uv);
                float fade = smoothstep(0.0, 0.08, min(edge.x, edge.y)) * (1.0 - smoothstep(0.75, 1.0, hi / max_dist));
                return vec4(textureLod(u_scene, uv, 0.0).rgb, fade * u.ssr.w);
            }
        }
        prev_t = t;
    }
    return vec4(0.0);
}

vec3 sky_radiance(vec3 dir, float roughness) {
    if (u.params.z > 0.5) {
        float c = cos(u.env.y), s = sin(u.env.y);
        vec3 d = vec3(c * dir.x + s * dir.z, dir.y, -s * dir.x + c * dir.z);
        return textureLod(u_env, d, roughness * u.params.w).rgb * u.env.x;
    }
    float h = clamp(dir.y, -1.0, 1.0);
    return h > 0.0 ? mix(u.horizon.rgb, u.sky.rgb, sqrt(h)) : mix(u.horizon.rgb, u.ground.rgb, pow(-h, 0.4));
}

void main() {
    vec2 suv = gl_FragCoord.xy * u.screen.xy;
    float scene_depth = SCENE_DEPTH(textureLod(u_depth, suv, 0.0).r);
    if (SCENE_DEPTH(gl_FragCoord.z) > scene_depth) discard; // behind opaque geometry

    // Normal: the Gerstner waves analytically (GPU Gems 1 ch. 1, eq. 12), plus three ripples.
    vec3 n = vec3(0.0, 1.0, 0.0);
    float jacobian = 1.0;
    for (int i = 0; i < 4; ++i) {
        vec4 a = u.wave_a[i];
        vec4 b = u.wave_b[i];
        float t = a.z * dot(a.xy, v_rest) - a.w;
        float wa = a.z * b.x;
        n.x -= a.x * wa * cos(t);
        n.z -= a.y * wa * cos(t);
        n.y -= b.y * wa * sin(t);
        jacobian -= b.y * wa * sin(t);
    }
    if (u.ocean.x > 0.0) {
        // FFT ocean (ADR-0261): the tile's normal as slopes, added to the waves' (zero for a pure
        // spectrum), and its Jacobian for crest foam. Filtered by the hardware mip chain.
        vec4 o = texture(u_ocean, v_rest * u.ocean.x);
        n += vec3(o.x, 0.0, o.z) / max(o.y, 0.05);
        jacobian = min(jacobian, o.w);
    }
    vec3 to_eye = u.camera.xyz - v_world;
    float dist = length(to_eye);
    vec3 V = to_eye / max(dist, 1e-4);
    float ripple = (1.0 - smoothstep(15.0, 90.0, dist)) * 0.35;
    for (int i = 0; i < 3; ++i) {
        float k = 6.2831853 / (1.7 * pow(0.53, float(i)));
        float ang = 1.3 + float(i) * 2.1;
        vec2 d = vec2(cos(ang), sin(ang));
        float t = k * dot(d, v_rest) - sqrt(9.81 * k) * u.camera.w;
        float slope = ripple * 0.08 * cos(t);
        n.x -= d.x * slope;
        n.z -= d.y * slope;
    }
    vec3 N = normalize(n);
    bool below = dot(V, vec3(0.0, 1.0, 0.0)) < 0.0 && u.camera.y < v_world.y;
    if (below) N = -N;
    float NdotV = max(dot(N, V), 1e-3);

    // Refraction: distort the screen lookup, unless that would pick up something in front of the water.
    float clarity = max(u.shallow.w, 0.05);
    vec3 behind = world_at(suv, scene_depth);
    float thickness = scene_depth >= 1.0 ? 1e4 : length(behind - v_world);
    vec2 ruv = suv + N.xz * u.params.x * clamp(thickness, 0.0, 2.0) / (1.0 + dist * 0.05);
    float rdepth = SCENE_DEPTH(textureLod(u_depth, ruv, 0.0).r);
    if (rdepth < SCENE_DEPTH(gl_FragCoord.z) || any(lessThan(ruv, vec2(0.0))) || any(greaterThan(ruv, vec2(1.0)))) {
        ruv = suv;
        rdepth = scene_depth;
    }
    vec3 rbehind = world_at(ruv, rdepth);
    float rthick = rdepth >= 1.0 ? 1e4 : length(rbehind - v_world);
    vec3 under = textureLod(u_scene, ruv, 0.0).rgb;

    vec3 L = normalize(u.sun_dir.xyz);
    float sun_up = clamp(L.y * 4.0, 0.0, 1.0);
    // Shadowed water loses its glint, the sun's share of the scattered body colour and sunlit foam.
    float sun_vis = below ? 1.0 : sun_shadow(v_world, N);
    vec3 ambient = sky_radiance(vec3(0.0, 1.0, 0.0), 1.0);
    vec3 body = u.deep.rgb * (ambient + u.sun_color.rgb * max(L.y, 0.0) * 0.25 * sun_vis);
    float transmit = exp(-rthick / clarity);
    vec3 tint = mix(vec3(1.0), u.shallow.rgb, clamp(rthick / clarity, 0.0, 1.0));
    vec3 refracted = mix(body, under * tint, transmit);

    // Fresnel (water F0 = 0.02); from below, total internal reflection beyond ~48.6 degrees.
    float fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);
    vec3 reflected;
    if (below) {
        fresnel = smoothstep(0.62, 0.7, 1.0 - NdotV);
        reflected = body;
    } else {
        vec3 R = reflect(-V, N);
        R.y = abs(R.y);
        reflected = sky_radiance(R, u.params.y);
        if (u.planar.x > 0.5) {
            // The mirrored image of this point of the rest plane, displaced by the wave slope.
            vec4 pc = u.planar_vp * vec4(v_world.x, u.env.z, v_world.z, 1.0);
            // The reflection covers the whole view, so the screen border needs no fade; a lookup the
            // waves push past it is clamped to the border.
            vec2 puv = to_uv(pc) + N.xz * u.planar.y / (1.0 + dist * 0.02);
            if (pc.w > 1e-4) reflected = textureLod(u_planar, clamp(puv, vec2(0.0), vec2(1.0)), 0.0).rgb;
        } else {
            vec4 hit = trace_reflection(v_world, R);
            reflected = mix(reflected, hit.rgb, clamp(hit.a, 0.0, 1.0));
        }
    }
    vec3 color = mix(refracted, reflected, fresnel);

    if (!below) {
        vec3 H = normalize(L + V);
        float NdotL = max(dot(N, L), 0.0);
        float NdotH = max(dot(N, H), 0.0);
        float alpha = max(u.params.y * u.params.y, 2e-3);
        float a2 = alpha * alpha;
        float dd = NdotH * NdotH * (a2 - 1.0) + 1.0;
        float D = a2 / (3.14159265 * dd * dd);
        float F = 0.02 + 0.98 * pow(1.0 - max(dot(H, V), 0.0), 5.0);
        color += min(u.sun_color.rgb * (D * F * NdotL / (4.0 * NdotV)), vec3(64.0)) * sun_up * sun_vis;
    }

    // Foam: thin water over geometry (shores, around rocks) and compressed crests.
    float foam_amount = u.deep.w;
    if (foam_amount > 0.0) {
        float shore_depth = rdepth >= 1.0 ? 1e4 : max(v_world.y - behind.y, 0.0);
        float shore = 1.0 - smoothstep(0.0, 0.25 + 0.9 * foam_amount, shore_depth);
        float crest = smoothstep(0.75, 0.25, jacobian);
        float pattern = value_noise(v_rest * 1.9 + vec2(u.camera.w * 0.13, u.camera.w * 0.07)) * 0.6 +
                        value_noise(v_rest * 5.3 - vec2(u.camera.w * 0.21, 0.0)) * 0.4;
        float mask = clamp(max(shore, crest) * foam_amount * 1.6 - (1.0 - pattern), 0.0, 1.0);
        vec3 foam_light = ambient + u.sun_color.rgb * max(dot(N, L), 0.0) * sun_vis;
        color = mix(color, vec3(0.92) * foam_light, mask * (below ? 0.0 : 1.0));
    }

    int fog_mode = int(u.fog_color.w + 0.5);
    if (fog_mode > 0 && !below) {
        float f;
        if (fog_mode == 1) f = clamp((dist - u.fog_params.x) / max(u.fog_params.y - u.fog_params.x, 1e-3), 0.0, 1.0);
        else {
            float k = max(dist - u.fog_params.x, 0.0) * u.fog_params.z;
            f = fog_mode == 2 ? 1.0 - exp(-k) : 1.0 - exp(-k * k);
        }
        color = mix(color, u.fog_color.rgb, f * u.fog_params.w);
    }
    // Soft intersection with geometry instead of a hard line.
    float edge = clamp(thickness / 0.08, 0.0, 1.0);
    if (any(isnan(color))) color = body;
    out_color = vec4(max(color, vec3(0.0)), edge);
#ifdef GAMUT_REACTIVE
    // Partly reactive (FSR2 guidance for animated surfaces): moving waves, reflections and refraction
    // have no motion vectors, but the surface itself is smooth, so half the history is still kept.
    out_reactive = vec4(0.5, 0.5, 0.5, edge);
#endif
}
