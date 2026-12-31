#version 450
// SPDX-License-Identifier: Apache-2.0
// GAMUT_REVZ_VARIANT (ADR-1652): the "#revz" variant reads a reversed depth buffer (1 at the near
// plane, 0 at the far plane) and SCENE_DEPTH converts it, and gl_FragCoord.z, to 0 near .. 1 far.
#ifdef GAMUT_REVERSED_Z
#define SCENE_DEPTH(d) (1.0 - (d))
#else
#define SCENE_DEPTH(d) (d)
#endif
// Temporal upscaling resolve (ADR-0055). Runs instead of taa.frag when the 3D scene renders below
// the output resolution: every output pixel is reconstructed from the jittered render-resolution
// samples around it, weighted by their true (unjittered) distance to the output pixel centre, and
// accumulated into an output-resolution history. Over a jitter cycle each output pixel receives
// samples from many sub-pixel positions, so the resolved image converges towards the detail of a
// native-resolution render instead of a bilinear blow-up. Reprojection (camera + object motion),
// Catmull-Rom history sampling, YCoCg variance clipping and luminance weighting follow taa.frag.
layout(location = 0) in vec2 v_uv; // output uv (unjittered)
layout(set = 2, binding = 0) uniform sampler2D u_current; // render resolution, jittered
layout(set = 2, binding = 1) uniform sampler2D u_history; // output resolution
layout(set = 2, binding = 2) uniform sampler2D u_depth;   // render resolution
layout(set = 2, binding = 3) uniform sampler2D u_motion;  // render resolution, RG: object motion in uv
layout(set = 2, binding = 4) uniform sampler2D u_reactive; // R8 reactive mask, render resolution (quant.y)
layout(set = 2, binding = 5) uniform sampler2D u_reactive_prev; // last frame's mask (quant.w)
layout(set = 2, binding = 6) uniform sampler2D u_depth_prev; // ADR-0147: linear depth history (depth_clip.x)
layout(set = 3, binding = 0) uniform TaaUpscale {
    mat4 reproject; // current NDC -> previous clip (both unjittered)
    vec4 params;    // x: current-frame weight, y: history valid, z: clip gamma, w: object motion present
    vec4 screen;    // xy: 1 / render size, zw: 1 / history size
    vec4 jitter;    // xy: jitter in render pixels (x right, y down), zw: render size
    vec4 output_size; // xy: 1 / output size, zw: output size
    vec4 quant;       // x: compact HDR frame + 1 (0 off), y: reactive mask, z: its max current weight, w: last frame's mask
    vec4 depth_clip;  // ADR-0147: x: disocclusion strength (0 off), yz: linear depth 1 / (y d + z), w: tolerance per unit depth (negative: orthographic, linear y d + z)
    vec4 lock;        // ADR-0148: x: thin-feature lock strength (0 off), y: lifetime lost per frame, z: luma similarity ratio, w: lock shading-check ratio (0 off)
    vec4 ring;        // ADR-1291: x: dilated object motion (history pixels) above which a ring pixel is marked (0 off)
                      // ADR-1296 (upscaler): y: spatial weight scale, z: 1 = spatial weight on, w: its floor
} u;

// Stochastic rounding to R11G11B10_FLOAT (compact HDR, ADR-0129). The result is exactly
// representable, so the hardware conversion (round-to-nearest or toward zero, which Vulkan leaves
// to the implementation) cannot bias it, and repeated stores (TAA history) do not drift darker.
// Interleaved gradient noise (Jimenez 2014) per channel, offset per frame.
vec3 hdr_quantize(vec3 c, float frame) {
    vec2 p = gl_FragCoord.xy + 5.588238 * frame;
    const vec2 k = vec2(0.06711056, 0.00583715);
    vec3 n = vec3(fract(52.9829189 * fract(dot(p, k))), fract(52.9829189 * fract(dot(p + vec2(17.0, 59.0), k))),
                  fract(52.9829189 * fract(dot(p + vec2(83.0, 31.0), k))));
    c = clamp(c, vec3(0.0), vec3(64512.0));
#ifdef GAMUT_ESSL
    // GLSL ES 3.00 has no frexp/ldexp: the exponent comes from the float bits, and the scales are
    // exact powers of two built from bits, so the products are exact as with ldexp.
    ivec3 e = ((floatBitsToInt(max(c, vec3(1e-30))) >> 23) & 0xff) - 126;
    ivec3 sh = max(e - 1, ivec3(-14)) - ivec3(6, 6, 5);
    return floor(c * intBitsToFloat((127 - sh) << 23) + n) * intBitsToFloat((sh + 127) << 23);
#else
    ivec3 e;
    frexp(max(c, vec3(1e-30)), e); // c = m * 2^e with m in [0.5, 1)
    // Scale by exact powers of two with ldexp, not exp2 and a division: Metal compiles with fast
    // math by default, where exp2 and division are approximate, so the result was not exactly
    // representable and truncating stores biased it dark again.
    ivec3 sh = max(e - 1, ivec3(-14)) - ivec3(6, 6, 5);
    return ldexp(floor(ldexp(c, -sh) + n), sh);
#endif
}
layout(location = 0) out vec4 out_color;
layout(location = 1) out vec2 out_depth; // ADR-0147: linear depth history; ADR-0148: lock lifetime (g)

// ADR-0147: linear view depth from 0..1 window depth (u.depth_clip.yz), clamped to the R16F range.
// Orthographic projections (a negative tolerance, docs/RENDERING_ARTIFACTS.md D4) are linear in d.
float linear_depth(float d) {
    if (u.depth_clip.w < 0.0) return clamp(u.depth_clip.y * d + u.depth_clip.z, 0.0, 65000.0);
    return min(1.0 / max(u.depth_clip.y * d + u.depth_clip.z, 1e-6), 65000.0);
}

// Depth-based disocclusion (ADR-0147, FSR2's depth clip in gather form). `reprojected` is the linear
// depth this surface had in the previous view. The farthest of the 3x3 depth-history texels around
// prev_uv must be nearer than that by more than the tolerance: only then was the surface hidden
// behind something last frame, and its history belongs to the occluder. Taking the farthest of a
// 3x3 footprint keeps silhouettes (whose dilated depth edge moves up to a pixel with the jitter) and
// slanted surfaces (whose taps straddle the exact depth) from false positives.
float disocclusion(vec2 prev_uv, float reprojected) {
    vec2 size = 1.0 / u.screen.zw;
    vec2 i0 = floor(prev_uv * size);
    // A negative lock channel marks a texel that was covered by a moving object (object motion
    // vectors) last frame (docs/RENDERING_ARTIFACTS.md D5). If the texel this surface reprojects to
    // was one, only the moving taps count: the 3x3 farthest would otherwise find the background
    // beside the object's trailing edge and keep the object's history there, leaving a trail of
    // edge-coloured stripes behind everything that moves over high-contrast backgrounds (the colour
    // clip box of such a background is wide enough to accept them).
    vec2 ci = clamp(floor(prev_uv * size), vec2(0.0), size - 1.0);
    bool centre_moving = textureLod(u_depth_prev, (ci + 0.5) * u.screen.zw, 0.0).g < 0.0;
    float farthest = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            vec2 t = clamp(i0 + vec2(x, y), vec2(0.0), size - 1.0);
            vec2 h = textureLod(u_depth_prev, (t + 0.5) * u.screen.zw, 0.0).rg;
            if (!centre_moving || h.y < 0.0) farthest = max(farthest, h.x);
        }
    }
    float tolerance = abs(u.depth_clip.w) * reprojected;
    float separation = reprojected - farthest;
    if (separation <= tolerance) return 0.0;
    float k = tolerance / separation;
    return 1.0 - k * k;
}

// ADR-0148, FSR2's ComputeThinFeatureConfidence: the centre luma (index 4 of the 3x3, row-major) is a
// ridge, brighter or darker than every dissimilar neighbour, and no 2x2 quadrant through the centre is
// uniformly similar (that would be an edge or a flat area, not a thin feature).
float thin_feature(float l[9]) {
    float nucleus = l[4];
    float lo = 1e30, hi = 0.0;
    uint similar = 16u;
    for (int i = 0; i < 9; ++i) {
        if (i == 4) continue;
        float ratio = max(l[i], nucleus) / max(min(l[i], nucleus), 1e-4);
        if (ratio < u.lock.z) similar |= 1u << uint(i);
        else {
            lo = min(lo, l[i]);
            hi = max(hi, l[i]);
        }
    }
    if (!(nucleus > hi || nucleus < lo)) return 0.0;
    const uint q0 = 1u | 2u | 8u | 16u, q1 = 2u | 4u | 16u | 32u, q2 = 8u | 16u | 64u | 128u, q3 = 16u | 32u | 128u | 256u;
    if ((similar & q0) == q0 || (similar & q1) == q1 || (similar & q2) == q2 || (similar & q3) == q3) return 0.0;
    return 1.0;
}

// Lock shading check (docs/RENDERING_ARTIFACTS.md D3; FSR2's lock shading-change detection): an
// unclipped history is only kept while its luma stays near the luma range of this frame's 3x3
// neighbourhood (u.lock.w = allowed ratio, 0 = no check). A wire's partial-coverage history always
// lies between the wire and its background, both in the neighbourhood; a history left by an object
// that moved away without motion vectors, or lit by a light that went out, lies far outside it.
bool lock_trusted(float l[9], float history_luma) {
    if (u.lock.w <= 0.0) return true;
    float lo = l[0], hi = l[0];
    for (int i = 1; i < 9; ++i) {
        lo = min(lo, l[i]);
        hi = max(hi, l[i]);
    }
    const float e = 0.02; // tonemapped luma: near black a ratio says nothing
    return history_luma <= (hi + e) * u.lock.w && history_luma + e >= lo / u.lock.w;
}

vec3 to_ycocg(vec3 c) {
    return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}
vec3 from_ycocg(vec3 c) { return vec3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }
float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
vec3 safe(vec3 c) { return any(isnan(c)) || any(isinf(c)) ? vec3(0.0) : max(c, vec3(0.0)); }

vec3 history_catmull_rom(vec2 uv) {
    vec2 size = 1.0 / u.screen.zw;
    vec2 pos = uv * size;
    vec2 c1 = floor(pos - 0.5) + 0.5;
    vec2 f = pos - c1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (c1 - 1.0) * u.screen.zw, t3 = (c1 + 2.0) * u.screen.zw;
    vec2 t12 = (c1 + w2 / w12) * u.screen.zw;
    vec3 r = textureLod(u_history, vec2(t12.x, t0.y), 0.0).rgb * (w12.x * w0.y)
           + textureLod(u_history, vec2(t0.x, t12.y), 0.0).rgb * (w0.x * w12.y)
           + textureLod(u_history, t12, 0.0).rgb * (w12.x * w12.y)
           + textureLod(u_history, vec2(t3.x, t12.y), 0.0).rgb * (w3.x * w12.y)
           + textureLod(u_history, vec2(t12.x, t3.y), 0.0).rgb * (w12.x * w3.y);
    float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return safe(r / wsum);
}

void main() {
    vec2 rsize = u.jitter.zw;
    vec2 px = u.screen.xy;
    // This output pixel's centre in render pixels, and the render texel it falls in once the
    // jitter is undone (the sample of texel t lies at t + 0.5 - jitter in unjittered pixels).
    vec2 pos = v_uv * rsize;
    vec2 ratio = u.output_size.zw / rsize; // output pixels per render pixel
    vec2 base = floor(pos + u.jitter.xy);
    vec3 sum = vec3(0.0);
    float wsum = 0.0, wmax = 0.0;
    vec3 m1 = vec3(0.0), m2 = vec3(0.0);
    float closest = 1.0;
    vec2 closest_uv = (base + 0.5) * px;
    float lum[9];
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            vec2 texel = clamp(base + vec2(x, y), vec2(0.0), rsize - 1.0);
            vec2 uv = (texel + 0.5) * px;
            vec3 c = safe(textureLod(u_current, uv, 0.0).rgb);
            // Gaussian reconstruction kernel measured in output pixels (radius ~1.8 output pixels).
            // exp(-1.5 d^2) is a little wider than a Blackman-Harris fit (2.29): it averages more
            // jittered samples per frame, which measured lower error and less shimmer (ADR-0142).
            vec2 d = (pos - (texel + 0.5 - u.jitter.xy)) * ratio;
            float w = exp(-1.5 * dot(d, d));
            vec3 cw = c / (1.0 + luma(c));
            lum[(y + 1) * 3 + x + 1] = luma(cw);
            sum += cw * w;
            wsum += w;
            wmax = max(wmax, w);
            vec3 cy = to_ycocg(cw);
            m1 += cy;
            m2 += cy * cy;
            float dd = SCENE_DEPTH(textureLod(u_depth, uv, 0.0).r);
            if (dd < closest) {
                closest = dd;
                closest_uv = uv;
            }
        }
    }
    // Reconstructed current colour (luminance-weighted space keeps fireflies from spreading).
    vec3 cur_w = sum / max(wsum, 1e-5);
    vec3 current = cur_w / max(1.0 - luma(cur_w), 1e-4);
    // The pixel's own depth, not the dilated closest: a dilated history widens thin features (fence
    // posts) to fill the disocclusion footprint, and their sub-pixel flicker under the jitter then
    // reads as uncovered every frame.
    // ADR-0148: a thin feature (luma ridge) in this frame's neighbourhood starts a lock.
    float ridge = thin_feature(lum);
    out_depth = vec2(linear_depth(SCENE_DEPTH(textureLod(u_depth, v_uv, 0.0).r)), ridge);
    if (u.params.y < 0.5) { out_color = vec4(safe(current), 1.0); return; }

    vec4 prev = u.reproject * vec4(v_uv.x * 2.0 - 1.0, 1.0 - v_uv.y * 2.0, closest, 1.0);
    vec2 prev_ndc = prev.xy / max(prev.w, 1e-6);
    vec2 prev_uv = vec2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5);
    if (u.params.w > 0.5) prev_uv -= textureLod(u_motion, closest_uv, 0.0).rg;
    if (prev.w <= 0.0 || any(lessThan(prev_uv, vec2(0.0))) || any(greaterThan(prev_uv, vec2(1.0)))) {
        out_color = vec4(safe(current), 1.0);
        return;
    }
    vec3 history = history_catmull_rom(prev_uv);
    // ADR-0147: was this surface hidden behind something nearer last frame? Surfaces with object
    // motion are left to the colour clip: the camera-only reprojected depth is wrong for them (a
    // receding object would read as uncovered).
    float dis = 0.0;
    bool moving = false;
    vec2 object_px = vec2(0.0); // the dilated object motion in history pixels (ADR-1291)
    if (u.params.w > 0.5) {
        vec2 mv = textureLod(u_motion, closest_uv, 0.0).rg;
        moving = dot(mv, mv) > 0.0;
        object_px = mv / u.screen.zw;
    }
    if (u.depth_clip.x > 0.0) {
        // The far plane (sky) reprojects to itself; through the inverted matrices its linear depth
        // loses most of its precision (1 / (a d + b) with a d + b near zero) and would read as uncovered.
        float reprojected = linear_depth(closest >= 1.0 ? 1.0 : prev.z / prev.w);
        if (!moving) dis = u.depth_clip.x * disocclusion(prev_uv, reprojected);
    }

    vec3 mean = m1 / 9.0;
    vec3 sigma = sqrt(max(m2 / 9.0 - mean * mean, vec3(0.0))) * u.params.z;
    vec3 lo = mean - sigma, hi = mean + sigma;
    vec3 hw = to_ycocg(history / (1.0 + luma(history)));
    vec3 hw_unclipped = hw;
    vec3 centre = 0.5 * (lo + hi), extent = 0.5 * (hi - lo) + 1e-5;
    vec3 v = hw - centre;
    vec3 a = abs(v / extent);
    float m = max(a.x, max(a.y, a.z));
    if (m > 1.0) hw = centre + v / m;

    // A sample landing near this output pixel is trusted at the full current-frame weight; output
    // pixels between this frame's samples lean on the history until the jitter reaches them.
    // ADR-1296 (FSR 2's spatial sample weight): mix(ring.w, 1, wmax) scaled by ring.y keeps the mean
    // weight of the old mix(0.3, 1, wmax) while far samples count little: at 0.3 every frame averaged
    // samples about a pixel away into the pixel, which greyed detail near the render Nyquist limit.
    vec2 motion = (v_uv - prev_uv) * u.output_size.zw;
    float alpha = u.ring.z > 0.5 ? u.params.x * mix(u.ring.w, 1.0, wmax) * u.ring.y : u.params.x * mix(0.3, 1.0, wmax);
    alpha = clamp(alpha + length(motion) * 0.01, 0.01, 0.5);
    // Reactive mask (ADR-0143, render resolution, filtered): particles, water and rain have no motion
    // vectors and change every frame, so the history is mostly wrong there; trust this frame instead.
    // Last frame's mask at the reprojected position: where a particle was, the history holds it, so the
    // pixel it just left must also take this frame (FSR2 decays its accumulation there instead).
    float reactive = 0.0;
    if (u.quant.y > 0.5) reactive = textureLod(u_reactive, v_uv, 0.0).r;
    if (u.quant.w > 0.5) reactive = max(reactive, textureLod(u_reactive_prev, prev_uv, 0.0).r);
    alpha = max(alpha, reactive * u.quant.z);
    // Uncovered surfaces take this frame: their history belongs to the occluder (ADR-0147; a smaller
    // clip box or a partial weight measured worse in the stripes test, also when upscaling).
    alpha = mix(alpha, 1.0, dis);
    // Thin-feature locks (ADR-0148, FSR2): a locked pixel keeps its history unclipped, so a wire seen
    // in only some jitter phases accumulates its coverage instead of being clipped to the background
    // in the others. The lock lasts one jitter period after the ridge was last seen; uncovered and
    // reactive pixels drop it.
    // Moving objects drop it too: their unclipped history trails behind them.
    float lifetime = ridge;
    if (moving || reactive >= 0.1) lifetime = 0.0;
    else if (dis <= 0.0) lifetime = max(ridge, max(textureLod(u_depth_prev, prev_uv, 0.0).g, 0.0) - u.lock.y);
    // D3: only while the feature is visible this frame. A sub-pixel wire the jitter misses leaves its
    // accumulated coverage outside this frame's range too, and that is exactly what the lock keeps.
    if (ridge > 0.0 && !lock_trusted(lum, luma(history / (1.0 + luma(history))))) lifetime = 0.0;
    lifetime = clamp(lifetime, 0.0, 1.0);
    // D5: texels a moving object covers (its own motion, not the dilated one: the ring around it
    // is background) are marked for next frame's disocclusion test.
    bool covered_moving = false;
    if (u.params.w > 0.5) {
        vec2 own = textureLod(u_motion, v_uv, 0.0).rg;
        covered_moving = dot(own, own) > 0.0;
        // ADR-1291: a background pixel beside a moving object that took the object's dilated motion
        // fetched its history from where the object was, more than a pixel away, so the background in
        // it is another part of the surface. Mark it like a covered texel: next frame's disocclusion
        // test then counts only the marked taps (the object depth recorded below) instead of the plain
        // background around them and drops that history. Otherwise it lies inside the background's
        // clip box and fades at the blend rate, one stripe per frame along the object's path. Slower
        // objects fetch nearly the right place and keep it (resetting would alias their edges).
        if (moving && u.ring.x > 0.0 && dot(object_px, object_px) > u.ring.x * u.ring.x) covered_moving = true;
    }
    out_depth.y = covered_moving ? -1.0 : lifetime;
    // Pixels reprojected along an object's motion (its dilated ring and the holes of alpha-tested
    // cut-outs) took the object's history: record the object's depth for them, so the frame they
    // are uncovered the disocclusion test sees what their history really holds (D5, cut-out trail).
    if (moving) out_depth.x = linear_depth(closest);
    hw = mix(hw, hw_unclipped, clamp(4.0 * lifetime, 0.0, 1.0) * u.lock.x * (1.0 - dis));
    vec3 r = from_ycocg(mix(hw, to_ycocg(cur_w), alpha));
    r = r / max(1.0 - luma(r), 1e-4);
    out_color = vec4(safe(r), 1.0);
    if (u.quant.x > 0.0) out_color.rgb = hdr_quantize(out_color.rgb, u.quant.x);
}
