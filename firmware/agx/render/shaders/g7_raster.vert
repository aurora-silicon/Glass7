#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

/* SPDX-License-Identifier: MIT
 * Native G15C hardware vertex shader for the Glass7 AGX self-test.
 *
 * Pulls clip-space position (vec4) and linear RGBA color (vec4) for
 * gl_VertexIndex from a 64-bit GPU vertex buffer address passed in uniform
 * u0..u3 (via VS Ioto stage program), and writes gl_Position + smooth v_color
 * into UVS outputs 0..7.
 */
struct G7Vertex {
    vec4 pos;
    vec4 color;
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer G7VertexBuffer {
    G7Vertex verts[];
};

layout(push_constant, scalar) uniform G7PushConstants {
    G7VertexBuffer vb;
} pc;

layout(location = 0) out vec4 v_color;

void main() {
    G7Vertex v = pc.vb.verts[gl_VertexIndex];
    gl_Position = v.pos;
    v_color = v.color;
}
