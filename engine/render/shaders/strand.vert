#version 450
// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom strands (ADR-0369): the built-in vertex stage of render::strand_vertex_stage().
// Strands are drawn as skinned instances of a small "strand chunk" mesh (make_strand_chunk_mesh):
// each vertex names a strand of the chunk, a point along it and a side, and the joint palette
// (storage buffer, slot 0) holds the points instead of matrices. Per strand: `points` vec4s
// (xyz position, w full width in metres), its root colour (linear rgb) and its appearance
// (ADR-2624: tip colour, and in w root/middle/tip baked occlusion and a random, see
// render/strands.hpp). The colour runs from root to tip, and v_lightmap.z carries the strand's
// occlusion at this point and its random to the hair shading model as -(1 + 0.99 ao + 2 r),
// r = 0..63 (never > 0.5, which would mean lightmapped). The instance's palette
// base (in_normal0.w, in matrices = four vec4s) is where its chunk starts, so a groom is one
// instanced draw of many chunks and a level of detail is simply fewer chunks (the strands are
// stored shuffled, any prefix is an even thinning).
//
// Each segment becomes a ribbon that faces the viewer of the pass: its side vector is
// perpendicular to the strand and to the view ray through the point, which is derived from the
// pass's view-projection, so the same code faces the camera, the sun's orthographic cascades and
// local lights' perspective shadow maps. Strands thinner than `min_pixels` are widened to it and
// carry the ratio as coverage in the vertex alpha; the hair shading model (pbr.frag) keeps that
// share of the pixels with a per-frame dither that TAA resolves, so sub-pixel hair converges to its
// true density instead of aliasing or thickening.
//
// Variants (compile_shaders.py, GAMUT_STRAND_VARIANTS): strand.vert (forward), #shadow (shadow
// maps; also the depth pre-pass, which strands skip because their fragment discards) and #motion
// (object motion vectors: this frame's points and last frame's, from the previous palette base in
// in_normal1.w). gl_Position is computed by the same expressions in every variant.
//
// VertexMaterial params (Material::shader_params, written by the groom renderer each frame):
//   params[0].x  minimum width in pixels (forward and motion passes)
//   params[0].y  world size of one pixel per metre of view depth (2 tan(fov/2) / render height)
//   params[0].z  minimum width in metres in shadow passes (dense hair casts a solid shadow; the
//                hair shading model's layered shadow lookup turns it into transmittance)
//   params[0].w  coverage floor (0..1): without TAA to resolve the dither, 1 draws widened
//                strands solid (stable, slightly thicker hair) instead of as noise (ADR-0371)
//   params[1].x  anti-aliasing margin in pixels (ADR-0988, set by the renderer): the ribbon is
//                drawn this much wider and v_lightmap.xy carries its drawn and true width in
//                pixels, so the fragment computes the pixel's exact coverage (strand_alpha)
// GAMUT_STRAND_VARIANTS
layout(location = 0) in vec3 in_pos; // x strand in the chunk, y point along it, z side (-1 or +1)
layout(location = 2) in vec2 in_uv;  // x points per strand, y 0 at the root .. 1 at the tip
layout(location = 4) in vec4 in_model0;
layout(location = 5) in vec4 in_model1;
layout(location = 6) in vec4 in_model2;
layout(location = 7) in vec4 in_model3;
layout(location = 8) in vec4 in_normal0; // w: palette base of the chunk (matrices)
#ifdef VX_MOTION
layout(location = 9) in vec4 in_normal1; // w: previous frame's palette base
layout(location = 3) in vec4 in_prev_row0; // previous model matrix, affine rows
layout(location = 14) in vec4 in_prev_row1;
layout(location = 15) in vec4 in_prev_row2;
#endif
#if defined(GAMUT_ESSL)
// GLSL ES 3.00 has no storage buffers: the RHI mirrors the palette into an RGBA32UI texture
// (1024 texels of 16 bytes per row), one texel per strand point.
layout(set = 0, binding = 15) uniform highp usampler2D vx_storage0;
vec4 strand_vec4(uint t) { return uintBitsToFloat(texelFetch(vx_storage0, ivec2(int(t & 1023u), int(t >> 10u)), 0)); }
#elif defined(GAMUT_MSL)
// Metal (SDL_GPU): storage buffers follow the two uniform buffers, so the palette is buffer(2).
layout(std430, set = 0, binding = 2) readonly buffer Joints { mat4 joints[]; } palette;
vec4 strand_vec4(uint t) { return palette.joints[t >> 2u][int(t & 3u)]; }
#else
layout(std430, set = 0, binding = 0) readonly buffer Joints { mat4 joints[]; } palette;
vec4 strand_vec4(uint t) { return palette.joints[t >> 2u][int(t & 3u)]; }
#endif
layout(set = 1, binding = 0) uniform Frame {
    mat4 view_proj;
#ifdef VX_MOTION
    mat4 prev_view_proj; // previous frame, unjittered
#endif
} frame;
layout(set = 1, binding = 1) uniform VertexMaterial {
    vec4 time;      // x: seconds, y: 1 in shadow passes, z: previous frame's seconds
    vec4 params[4]; // see above
} vx_material;
invariant gl_Position;
#if defined(VX_MOTION)
layout(location = 0) out vec4 v_current;  // previous-camera clip position of the current point
layout(location = 1) out vec4 v_previous; // ... of the same point last frame
#elif defined(VX_SHADOW)
layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_coverage; // true width / drawn width: hair_opacity.frag (ADR-0986)
#else
layout(location = 0) out vec3 v_world_pos;
layout(location = 1) out vec3 v_normal;
layout(location = 2) out vec2 v_uv;
layout(location = 3) out vec4 v_tangent;
layout(location = 4) out vec4 v_color;
layout(location = 5) out vec3 v_lightmap;
layout(location = 6) out vec4 v_object;
#endif

struct StrandVertex {
    vec3 world;
    vec3 tangent;
    vec3 normal;   // across the ribbon, towards the viewer of the pass
    float coverage; // true width / drawn width (0..1]
    vec2 pixels;    // drawn ribbon width and true width, in pixels (forward passes)
};

// Expands point `i` of the strand starting at vec4 `first` (stride: `points` + 2).
// `along` > 0 (ADR-2625, subdivided chunk meshes): the point that far from point `i` towards i + 1 on
// the uniform Catmull-Rom curve through the strand's points (end points repeated), its width
// linear between them. along == 0 is exactly the point, as without subdivision.
StrandVertex strand_vertex(mat4 model, uint first, uint i, float along, uint points, float side) {
    uint last = points - 1u;
    vec4 p = strand_vec4(first + i);
    vec3 a = (model * vec4(strand_vec4(first + (i > 0u ? i - 1u : 0u)).xyz, 1.0)).xyz;
    vec3 b = (model * vec4(strand_vec4(first + min(i + 1u, last)).xyz, 1.0)).xyz;
    vec3 t = b - a;
    if (along > 0.0 && i < last) {
        vec3 p0 = strand_vec4(first + (i > 0u ? i - 1u : 0u)).xyz, p1 = p.xyz;
        vec4 q2 = strand_vec4(first + i + 1u);
        vec3 p2 = q2.xyz, p3 = strand_vec4(first + min(i + 2u, last)).xyz;
        float u1 = along, u2 = u1 * u1, u3 = u2 * u1;
        vec3 k1 = 2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3, k2 = 3.0 * p1 - p0 - 3.0 * p2 + p3;
        vec3 c = 0.5 * (2.0 * p1 + (p2 - p0) * u1 + k1 * u2 + k2 * u3);
        vec3 dc = 0.5 * ((p2 - p0) + k1 * (2.0 * u1) + k2 * (3.0 * u2));
        p = vec4(c, mix(p.w, q2.w, u1));
        t = mat3(model) * dc;
    }
    StrandVertex v;
    vec3 world = (model * vec4(p.xyz, 1.0)).xyz;
    float tl = length(t);
    v.tangent = tl > 1e-9 ? t / tl : vec3(0.0, 1.0, 0.0);
    // View ray through `world` for any projection: the line on which clip x/w and y/w stay
    // constant, i.e. the intersection of the planes (w r0 - x r3) and (w r1 - y r3).
    mat4 vp = frame.view_proj;
    vec4 c = vp * vec4(world, 1.0);
    vec3 r0 = vec3(vp[0][0], vp[1][0], vp[2][0]);
    vec3 r1 = vec3(vp[0][1], vp[1][1], vp[2][1]);
    vec3 r2 = vec3(vp[0][2], vp[1][2], vp[2][2]);
    vec3 r3 = vec3(vp[0][3], vp[1][3], vp[2][3]);
    vec3 ray = cross(c.w * r0 - c.x * r3, c.w * r1 - c.y * r3);
    // Towards the viewer: depth (clip w, or z for orthographic passes) decreases.
    float k = dot(r3, ray);
    if (abs(k) < 1e-12 * dot(ray, ray)) k = dot(r2, ray);
    vec3 to_viewer = k > 0.0 ? -ray : ray;
    // cross(viewer, tangent): with side -1 then +1 along the chunk mesh's (a, c, b) triangles the
    // ribbon winds counter-clockwise towards the viewer, so back-face culling keeps it.
    vec3 s = cross(to_viewer, v.tangent);
    float sl = length(s);
    s = sl > 1e-12 ? s / sl : normalize(cross(v.tangent, abs(v.tangent.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    v.normal = normalize(cross(s, v.tangent));
    if (dot(v.normal, to_viewer) < 0.0) v.normal = -v.normal;
    float width = max(p.w, 0.0);
    float drawn;
    v.pixels = vec2(0.0);
    float margin = 0.0;
    if (vx_material.time.y > 0.5) {
        drawn = max(width, vx_material.params[0].z);
    } else {
        float pixel = max(max(c.w, 1e-6) * vx_material.params[0].y, 1e-9);
        drawn = max(width, vx_material.params[0].x * pixel);
        margin = width > 0.0 ? max(vx_material.params[1].x, 0.0) * pixel : 0.0;
        v.pixels = vec2((drawn + margin) / pixel, width / pixel);
    }
    v.coverage = drawn > 0.0 ? clamp(width / drawn, 0.0, 1.0) : 0.0;
    if (width > 0.0) v.coverage = max(v.coverage, clamp(vx_material.params[0].w, 0.0, 1.0));
    drawn += margin;
    v.world = world + s * (0.5 * drawn * side);
    return v;
}

void main() {
    mat4 model = mat4(in_model0, in_model1, in_model2, in_model3);
    uint points = uint(in_uv.x + 0.5);
    uint strand = uint(in_pos.x + 0.5);
    // ADR-2625: subdivided meshes carry the fractional point; whole points are exact integers.
    uint point = uint(floor(in_pos.y + 1e-4));
    float along = max(in_pos.y - float(point), 0.0);
    if (along < 1e-3) along = 0.0;
    uint stride = points + 2u;
    uint first = uint(in_normal0.w + 0.5) * 4u + strand * stride;
    StrandVertex v = strand_vertex(model, first, point, along, points, in_pos.z);
    gl_Position = frame.view_proj * vec4(v.world, 1.0);
#if defined(VX_MOTION)
    mat4 prev_model = transpose(mat4(in_prev_row0, in_prev_row1, in_prev_row2, vec4(0.0, 0.0, 0.0, 1.0)));
    uint prev_first = uint(in_normal1.w + 0.5) * 4u + strand * stride;
    StrandVertex pv = strand_vertex(prev_model, prev_first, point, along, points, in_pos.z);
    v_current = frame.prev_view_proj * vec4(v.world, 1.0);
    v_previous = frame.prev_view_proj * vec4(pv.world, 1.0);
#elif defined(VX_SHADOW)
    v_uv = vec2(in_pos.z * 0.5 + 0.5, in_uv.y);
    v_coverage = v.coverage;
#else
    vec4 color = strand_vec4(first + points);
    vec4 look = strand_vec4(first + points + 1u);
    uint bits = uint(max(look.w, 0.0) + 0.5);
    float uu = in_uv.y;
    vec3 aos = vec3(float((bits >> 18u) & 63u), float((bits >> 12u) & 63u), float((bits >> 6u) & 63u)) * (1.0 / 63.0);
    // Quadratic through the root, middle and tip samples.
    float ao = clamp(aos.x * (2.0 * uu * uu - 3.0 * uu + 1.0) + aos.y * (4.0 * uu - 4.0 * uu * uu) + aos.z * (2.0 * uu * uu - uu), 0.0, 1.0);
    v_world_pos = v.world;
    v_normal = v.normal;
    v_uv = vec2(in_pos.z * 0.5 + 0.5, in_uv.y);
    v_tangent = vec4(v.tangent, 1.0);
    v_color = vec4(mix(color.rgb, look.rgb, uu), v.coverage);
    v_lightmap = vec3(v.pixels, -(1.0 + 0.99 * ao + 2.0 * float(bits & 63u))); // never lightmapped (z < 0.5)
    // w: a per-strand random offset for the coverage dither, so overlapping sub-pixel strands
    // keep different pixels and their coverage adds up instead of repeating one pattern.
    uint h = (strand + 0x9e37u * uint(in_normal0.w + 0.5)) * 2654435761u;
    v_object = vec4(v.world - in_model3.xyz, float(h >> 8u) * (1.0 / 16777216.0));
#endif
}
