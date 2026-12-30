#version 450

/* SPDX-License-Identifier: MIT
 * Native G15C hardware fragment shader for the Glass7 AGX self-test.
 *
 * Interpolates smooth perspective-correct v_color via linked VIT coefficient
 * registers and stores RGBA8_UNORM directly into the 32x32 8B/sample native
 * imageblock (RT0 offset 0).
 */
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 out_color;

void main() {
    out_color = v_color;
}
