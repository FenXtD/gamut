#version 450
// SPDX-License-Identifier: Apache-2.0
// Deep opacity map accumulation for groom strands (ADR-0986; Yuksel and Keyser 2008, as in
// Frostbite's strand hair, 2019). The strands are drawn from the sun into a map whose depth pass
// (the strand shadow variant into a depth target) holds the first hair along each light ray; here
// every strand fragment adds its coverage (true width / drawn width, the expected number of fibres
// the texel's ray crosses) to the layer its distance behind that first hair falls in. pbr.frag
// sums the layers in front of a receiver into a fibre count n and lights it with exp(-n).
layout(location = 0) in vec2 v_uv;
layout(location = 1) in float v_coverage;
layout(set = 2, binding = 0) uniform sampler2D u_front; // first hair depth (0..1, linear: orthographic)
layout(set = 3, binding = 0) uniform HairOpacity {
    vec4 layers; // x depth range of the map (m), y end of layer 0 (m), z end of layer 1 (m)
    // ADR-1928: local lights' tiles are perspective: x 1, and the depth d of a point at distance
    // w along the light's axis is -y + z / w, so w = z / (d + y).
    vec4 persp;
} u;
layout(location = 0) out vec4 o_layers;
void main() {
    float front = texelFetch(u_front, ivec2(gl_FragCoord.xy), 0).r;
    float d = u.persp.x > 0.5 ? max(u.persp.z / (gl_FragCoord.z + u.persp.y) - u.persp.z / (front + u.persp.y), 0.0)
                              : max(gl_FragCoord.z - front, 0.0) * u.layers.x;
    float c = clamp(v_coverage, 0.0, 1.0);
    // Additive blending multiplies rgb by alpha: alpha 1 adds the layers as they are.
    o_layers = vec4(d < u.layers.y ? c : 0.0, d >= u.layers.y && d < u.layers.z ? c : 0.0, d >= u.layers.z ? c : 0.0, 1.0);
}
