#version 450
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec4 a_col;
layout(location = 2) in vec3 a_tex;
layout(push_constant) uniform PC {
    vec4 const_c;
    vec4 chroma;
    vec2 uvscale;
    vec2 view;
    int has_tex;
    int chroma_on;
    int tex_alpha;
    int cfn;
    int cfac;
    int cloc;
    int coth;
    int cinv;
    int afn;
    int afac;
    int aloc;
    int aoth;
    int ainv;
} pc;
layout(location = 0) out vec4 v_col;
layout(location = 1) out vec3 v_tex;
void main() {
    gl_Position = vec4(a_pos.x * pc.view.x - 1.0, a_pos.y * pc.view.y - 1.0, 0.0, 1.0);
    v_col = a_col;
    v_tex = a_tex;
}
