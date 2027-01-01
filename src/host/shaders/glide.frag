#version 450
layout(location = 0) in vec4 v_col;
layout(location = 1) in vec3 v_tex;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 0) uniform sampler2D u_tex;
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

float factor_s(int fac, float la, float oa, float ta) {
    if (fac == 0) return 0.0;
    if (fac == 1) return la;
    if (fac == 2) return oa;
    if (fac == 3) return la;
    if (fac == 4) return ta;
    if (fac == 8) return 1.0;
    if (fac == 9) return 1.0 - la;
    if (fac == 0x0a) return 1.0 - oa;
    if (fac == 0x0b) return 1.0 - la;
    if (fac == 0x0c) return 1.0 - ta;
    if (fac == 0x0d) return 1.0;
    return 0.0;
}
vec3 factor_v(int fac, vec3 lc, float la, float oa, float ta) {
    if (fac == 1) return lc;
    if (fac == 9) return vec3(1.0) - lc;
    return vec3(factor_s(fac, la, oa, ta));
}
float comb_s(int fn, float f, float l, float o, float la) {
    if (fn == 0) return 0.0;
    if (fn == 1) return l;
    if (fn == 2) return la;
    if (fn == 3) return f * o;
    if (fn == 4) return f * o + l;
    if (fn == 5) return f * o + la;
    if (fn == 6) return f * (o - l);
    if (fn == 7) return f * (o - l) + l;
    if (fn == 8) return f * (o - l) + la;
    if (fn == 9) return f * (-l) + l;
    if (fn == 0x10) return f * (-l) + la;
    return o;
}
vec3 comb_v(int fn, vec3 f, vec3 l, vec3 o, float la) {
    if (fn == 0) return vec3(0.0);
    if (fn == 1) return l;
    if (fn == 2) return vec3(la);
    if (fn == 3) return f * o;
    if (fn == 4) return f * o + l;
    if (fn == 5) return f * o + vec3(la);
    if (fn == 6) return f * (o - l);
    if (fn == 7) return f * (o - l) + l;
    if (fn == 8) return f * (o - l) + vec3(la);
    if (fn == 9) return f * (-l) + l;
    if (fn == 0x10) return f * (-l) + vec3(la);
    return o;
}
void main() {
    vec4 tex = vec4(1.0);
    float ioow = v_tex.z;
    if (abs(ioow) < 1e-9) ioow = 1.0;
    vec2 uv = (v_tex.xy / ioow) * pc.uvscale;
    if (pc.has_tex != 0) tex = texture(u_tex, uv);
    if (pc.chroma_on != 0) {
        if (pc.tex_alpha != 0) { if (tex.a < 0.5) discard; }
        else if (abs(tex.r - pc.chroma.r) < 0.02 && abs(tex.g - pc.chroma.g) < 0.02 && abs(tex.b - pc.chroma.b) < 0.02) discard;
    }
    vec3 cl = pc.cloc == 0 ? v_col.rgb : (pc.cloc == 1 ? pc.const_c.rgb : vec3(0.0));
    float cla = pc.cloc == 0 ? v_col.a : (pc.cloc == 1 ? pc.const_c.a : 0.0);
    vec3 co = pc.coth == 0 ? v_col.rgb : (pc.coth == 1 ? tex.rgb : pc.const_c.rgb);
    float coa = pc.coth == 0 ? v_col.a : (pc.coth == 1 ? tex.a : pc.const_c.a);
    vec3 cf = factor_v(pc.cfac, cl, cla, coa, tex.a);
    vec3 rgb = comb_v(pc.cfn, cf, cl, co, cla);
    if (pc.cinv != 0) rgb = vec3(1.0) - rgb;
    float al = pc.aloc == 0 ? v_col.a : (pc.aloc == 1 ? pc.const_c.a : 0.0);
    float ao = pc.aoth == 0 ? v_col.a : (pc.aoth == 1 ? tex.a : pc.const_c.a);
    float af = factor_s(pc.afac, al, ao, tex.a);
    float alpha = comb_s(pc.afn, af, al, ao, al);
    if (pc.ainv != 0) alpha = 1.0 - alpha;
    out_color = vec4(clamp(rgb, 0.0, 1.0), clamp(alpha, 0.0, 1.0));
}
