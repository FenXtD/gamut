#version 450
// SPDX-License-Identifier: Apache-2.0
// Copies one source texture into one layer of a 2D texture array (ADR-1282): drawn once per
// layer, sampling the source mip nearest the target size so a larger source is filtered down
// instead of aliasing. Colour sources and targets are both sRGB or both linear.
layout(location = 0) in vec2 v_uv;
layout(set = 2, binding = 0) uniform sampler2D u_src;
layout(set = 3, binding = 0) uniform Layer {
    vec4 params; // x: source mip level
} u;
layout(location = 0) out vec4 out_color;

void main() { out_color = textureLod(u_src, v_uv, u.params.x); }
