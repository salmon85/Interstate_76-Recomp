/* glide_d3d.c - Windows Direct3D 11 backend for the Glide shim.
 *
 * Only compiled on Windows.  Draws into two offscreen RGBA8 render targets,
 * with an HLSL translation of the same Glide combine equations used by the
 * OpenGL/Vulkan/software backends.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glide_backend.h"

#if !defined(_WIN32)

int glide_backend_d3d_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    (void)b; (void)w; (void)h;
    if (err) snprintf(err, errlen, "Direct3D backend is Windows-only");
    return -1;
}

#else

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

typedef struct {
    float x, y, r, g, b, a, sow, tow, oow;
} d3dv_t;

typedef struct {
    float const_c[4];
    float chroma[4];
    float uvscale[2];
    float view[2];
    int has_tex, chroma_on, tex_alpha;
    int cfn, cfac, cloc, coth, cinv;
    int afn, afac, aloc, aoth, ainv;
} d3d_pc_t;

typedef struct {
    uint32_t id;
    int used, w, h, has_alpha;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
} d3dtex_t;

typedef struct {
    int valid;
    int srgb, drgb, sa, da;
    ID3D11BlendState *bs;
} d3dpipe_t;

#define D3D_TEX_HASH 32768
typedef struct {
    int w, h;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11Texture2D *rt[2];
    ID3D11RenderTargetView *rtv[2];
    ID3D11VertexShader *vs;
    ID3D11PixelShader *fs;
    ID3D11InputLayout *il;
    ID3D11Buffer *cb;
    ID3D11SamplerState *samplers[8];
    ID3D11DepthStencilState *no_depth;
    ID3D11RasterizerState *rs;
    ID3D11Texture2D *white_tex;
    ID3D11ShaderResourceView *white_srv;
    ID3D11Texture2D *staging;
    ID3D11Buffer *vbo;
    uint32_t vbo_cap;
    uint8_t *conv;
    size_t conv_cap;
    d3dpipe_t pipes[64];
    int npipes;
    d3dtex_t *tex;
    int ntex, captex;
    int texmap[D3D_TEX_HASH];
} d3d_priv_t;

static uint32_t d3d_hash(uint32_t id) {
    id ^= id >> 16; id *= 0x7feb352du; id ^= id >> 15; id *= 0x846ca68bu; id ^= id >> 16;
    return id & (D3D_TEX_HASH - 1);
}
static int d3dtex_find(d3d_priv_t *p, uint32_t id) {
    uint32_t h = d3d_hash(id);
    for (int i = 0; i < D3D_TEX_HASH; i++) {
        int v = p->texmap[(h + (uint32_t)i) & (D3D_TEX_HASH - 1)];
        if (!v) return -1;
        if (p->tex[v - 1].id == id && p->tex[v - 1].used) return v - 1;
    }
    return -1;
}
static int d3dtex_slot(d3d_priv_t *p, uint32_t id) {
    uint32_t h = d3d_hash(id);
    for (int i = 0; i < D3D_TEX_HASH; i++) {
        int slot = (int)((h + (uint32_t)i) & (D3D_TEX_HASH - 1));
        int v = p->texmap[slot];
        if (!v || !p->tex[v - 1].used || p->tex[v - 1].id == id) return slot;
    }
    return -1;
}

static const char *k_vs =
    "cbuffer PC : register(b0) {\n"
    " float4 const_c; float4 chroma; float2 uvscale; float2 view;\n"
    " int has_tex; int chroma_on; int tex_alpha;\n"
    " int cfn; int cfac; int cloc; int coth; int cinv;\n"
    " int afn; int afac; int aloc; int aoth; int ainv;\n"
    "};\n"
    "struct VSIn { float2 pos : POSITION; float4 col : COLOR; float3 tex : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_Position; float4 col : COLOR; float3 tex : TEXCOORD0; };\n"
    "VSOut main(VSIn i) {\n"
    " VSOut o;\n"
    " o.pos = float4(i.pos.x * view.x - 1.0, 1.0 - i.pos.y * view.y, 0.0, 1.0);\n"
    " o.col = i.col; o.tex = i.tex; return o;\n"
    "}\n";

static const char *k_fs =
    "cbuffer PC : register(b0) {\n"
    " float4 const_c; float4 chroma; float2 uvscale; float2 view;\n"
    " int has_tex; int chroma_on; int tex_alpha;\n"
    " int cfn; int cfac; int cloc; int coth; int cinv;\n"
    " int afn; int afac; int aloc; int aoth; int ainv;\n"
    "};\n"
    "Texture2D u_tex : register(t0);\n"
    "SamplerState u_smp : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float4 col : COLOR; float3 tex : TEXCOORD0; };\n"
    "float4 factor_s(int fac, float la, float oa, float ta) {\n"
    " if (fac == 0) return 0.0;\n"
    " if (fac == 1) return la;\n"
    " if (fac == 2) return oa;\n"
    " if (fac == 3) return la;\n"
    " if (fac == 4) return ta;\n"
    " if (fac == 8) return 1.0;\n"
    " if (fac == 9) return 1.0 - la;\n"
    " if (fac == 10) return 1.0 - oa;\n"
    " if (fac == 11) return 1.0 - la;\n"
    " if (fac == 12) return 1.0 - ta;\n"
    " if (fac == 13) return 1.0;\n"
    " return 0.0;\n"
    "}\n"
    "float4 factor_v(int fac, float4 lc, float la, float oa, float ta) {\n"
    " if (fac == 1) return float4(lc.rgb, 1.0);\n"
    " if (fac == 9) return float4(1.0 - lc.rgb, 1.0);\n"
    " float f = factor_s(fac, la, oa, ta); return float4(f, f, f, 1.0);\n"
    "}\n"
    "float comb_s(int fn, float f, float l, float o, float la) {\n"
    " if (fn == 0) return 0.0; if (fn == 1) return l; if (fn == 2) return la;\n"
    " if (fn == 3) return f * o; if (fn == 4) return f * o + l;\n"
    " if (fn == 5) return f * o + la; if (fn == 6) return f * (o - l);\n"
    " if (fn == 7) return f * (o - l) + l; if (fn == 8) return f * (o - l) + la;\n"
    " if (fn == 9) return f * (-l) + l; if (fn == 16) return f * (-l) + la;\n"
    " return o;\n"
    "}\n"
    "float3 comb_v(int fn, float3 f, float3 l, float3 o, float la) {\n"
    " if (fn == 0) return float3(0.0,0.0,0.0); if (fn == 1) return l;\n"
    " if (fn == 2) return float3(la,la,la); if (fn == 3) return f * o;\n"
    " if (fn == 4) return f * o + l; if (fn == 5) return f * o + float3(la,la,la);\n"
    " if (fn == 6) return f * (o - l); if (fn == 7) return f * (o - l) + l;\n"
    " if (fn == 8) return f * (o - l) + float3(la,la,la);\n"
    " if (fn == 9) return f * (-l) + l; if (fn == 16) return f * (-l) + float3(la,la,la);\n"
    " return o;\n"
    "}\n"
    "float4 main(VSOut i) : SV_Target {\n"
    " float4 tex = float4(1.0,1.0,1.0,1.0);\n"
    " float ioow = i.tex.z; if (abs(ioow) < 1e-9) ioow = 1.0;\n"
    " float2 uv = (i.tex.xy / ioow) * uvscale;\n"
    " if (has_tex != 0) tex = u_tex.Sample(u_smp, uv);\n"
    " if (chroma_on != 0) {\n"
    "   if (tex_alpha != 0) { if (tex.a < 0.5) discard; }\n"
    "   else if (abs(tex.r-chroma.r)<0.02 && abs(tex.g-chroma.g)<0.02 && abs(tex.b-chroma.b)<0.02) discard;\n"
    " }\n"
    " float3 cl = cloc == 0 ? i.col.rgb : (cloc == 1 ? const_c.rgb : float3(0.0,0.0,0.0));\n"
    " float cla = cloc == 0 ? i.col.a : (cloc == 1 ? const_c.a : 0.0);\n"
    " float3 co = coth == 0 ? i.col.rgb : (coth == 1 ? tex.rgb : const_c.rgb);\n"
    " float coa = coth == 0 ? i.col.a : (coth == 1 ? tex.a : const_c.a);\n"
    " float4 cf = factor_v(cfac, float4(cl,cla), cla, coa, tex.a);\n"
    " float3 rgb = comb_v(cfn, cf.rgb, cl, co, cla);\n"
    " if (cinv != 0) rgb = float3(1.0,1.0,1.0) - rgb;\n"
    " float al = aloc == 0 ? i.col.a : (aloc == 1 ? const_c.a : 0.0);\n"
    " float ao = aoth == 0 ? i.col.a : (aoth == 1 ? tex.a : const_c.a);\n"
    " float af = factor_s(afac, al, ao, tex.a);\n"
    " float alpha = comb_s(afn, af, al, ao, al);\n"
    " if (ainv != 0) alpha = 1.0 - alpha;\n"
    " return float4(saturate(rgb), saturate(alpha));\n"
    "}\n";

static D3D11_BLEND d3d_blend(int f, int is_src) {
    switch (f) {
    case 0: return D3D11_BLEND_ZERO;
    case 1: return D3D11_BLEND_SRC_ALPHA;
    case 2: return is_src ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_SRC_COLOR;
    case 3: return D3D11_BLEND_DEST_ALPHA;
    case 4: return D3D11_BLEND_ONE;
    case 5: return D3D11_BLEND_INV_SRC_ALPHA;
    case 6: return is_src ? D3D11_BLEND_INV_DEST_COLOR : D3D11_BLEND_INV_SRC_COLOR;
    case 7: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0f: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ZERO;
    }
}

static int d3d_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    d3d_priv_t *p = (d3d_priv_t *)calloc(1, sizeof *p);
    if (!p) { if (err) snprintf(err, errlen, "Direct3D: out of memory"); return -1; }
    b->priv = p;
    p->w = w; p->h = h;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &p->dev, &fl, &p->ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                               D3D11_SDK_VERSION, &p->dev, &fl, &p->ctx);
    if (FAILED(hr)) { if (err) snprintf(err, errlen, "Direct3D 11 device creation failed (0x%08X)", (unsigned)hr); return -1; }

    ID3DBlob *vsb = NULL, *fsb = NULL, *errb = NULL;
    if (FAILED(D3DCompile(k_vs, strlen(k_vs), "glide.vs", NULL, NULL, "main", "vs_4_0", 0, 0, &vsb, &errb))) {
        if (err) snprintf(err, errlen, "D3D vertex shader compile failed");
        return -1;
    }
    if (FAILED(D3DCompile(k_fs, strlen(k_fs), "glide.fs", NULL, NULL, "main", "ps_4_0", 0, 0, &fsb, &errb))) {
        if (err) snprintf(err, errlen, "D3D pixel shader compile failed");
        return -1;
    }
    ID3D11Device_CreateVertexShader(p->dev, vsb->lpVtbl->GetBufferPointer(vsb), vsb->lpVtbl->GetBufferSize(vsb), NULL, &p->vs);
    ID3D11Device_CreatePixelShader(p->dev, fsb->lpVtbl->GetBufferPointer(fsb), fsb->lpVtbl->GetBufferSize(fsb), NULL, &p->fs);
    D3D11_INPUT_ELEMENT_DESC ied[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11Device_CreateInputLayout(p->dev, ied, 3, vsb->lpVtbl->GetBufferPointer(vsb),
                                   vsb->lpVtbl->GetBufferSize(vsb), &p->il);
    if (vsb) vsb->lpVtbl->Release(vsb);
    if (fsb) fsb->lpVtbl->Release(fsb);
    if (errb) errb->lpVtbl->Release(errb);

    D3D11_BUFFER_DESC cbd = { .ByteWidth = (sizeof(d3d_pc_t) + 15) & ~15u,
                              .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER,
                              .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE };
    ID3D11Device_CreateBuffer(p->dev, &cbd, NULL, &p->cb);
    p->vbo_cap = 32768;
    D3D11_BUFFER_DESC vbd = { .ByteWidth = p->vbo_cap * sizeof(d3dv_t),
                              .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_VERTEX_BUFFER,
                              .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE };
    ID3D11Device_CreateBuffer(p->dev, &vbd, NULL, &p->vbo);

    D3D11_TEXTURE2D_DESC td = { .Width = (UINT)w, .Height = (UINT)h, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE };
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(p->dev, &sd, NULL, &p->staging);
    for (int i = 0; i < 2; i++) {
        if (FAILED(ID3D11Device_CreateTexture2D(p->dev, &td, NULL, &p->rt[i]))) {
            if (err) snprintf(err, errlen, "Direct3D render target creation failed"); return -1;
        }
        ID3D11Device_CreateRenderTargetView(p->dev, (ID3D11Resource *)p->rt[i], NULL, &p->rtv[i]);
    }
    D3D11_TEXTURE2D_DESC wd = { .Width = 1, .Height = 1, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
    D3D11_SUBRESOURCE_DATA wsd = { .pSysMem = (const uint8_t[]){ 255, 255, 255, 255 },
        .SysMemPitch = 4, .SysMemSlicePitch = 4 };
    ID3D11Device_CreateTexture2D(p->dev, &wd, &wsd, &p->white_tex);
    ID3D11Device_CreateShaderResourceView(p->dev, (ID3D11Resource *)p->white_tex, NULL, &p->white_srv);

    for (int i = 0; i < 8; i++) {
        int linear = i & 1, cs = (i >> 1) & 1, ct = (i >> 2) & 1;
        D3D11_SAMPLER_DESC s = { .Filter = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT,
            .AddressU = cs ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP,
            .AddressV = ct ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP,
            .AddressW = D3D11_TEXTURE_ADDRESS_WRAP,
            .ComparisonFunc = D3D11_COMPARISON_ALWAYS,
            .MinLOD = 0, .MaxLOD = 0 };
        ID3D11Device_CreateSamplerState(p->dev, &s, &p->samplers[i]);
    }
    D3D11_DEPTH_STENCIL_DESC dsd = { .DepthEnable = FALSE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO,
                                     .StencilEnable = FALSE };
    ID3D11Device_CreateDepthStencilState(p->dev, &dsd, &p->no_depth);
    D3D11_RASTERIZER_DESC rd = { .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE,
                                 .DepthClipEnable = TRUE };
    ID3D11Device_CreateRasterizerState(p->dev, &rd, &p->rs);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_RSSetViewports(p->ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(p->ctx, p->rs);
    ID3D11DeviceContext_OMSetDepthStencilState(p->ctx, p->no_depth, 0);
    ID3D11DeviceContext_IASetInputLayout(p->ctx, p->il);
    ID3D11DeviceContext_VSSetShader(p->ctx, p->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(p->ctx, p->fs, NULL, 0);
    return 0;
}

static void d3d_shutdown(glide_backend_t *b) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    if (!p) return;
    for (int i = 0; i < p->ntex; i++) if (p->tex[i].used) {
        if (p->tex[i].srv) ID3D11ShaderResourceView_Release(p->tex[i].srv);
        if (p->tex[i].tex) ID3D11Texture2D_Release(p->tex[i].tex);
    }
    free(p->tex); free(p->conv);
    for (int i = 0; i < p->npipes; i++) if (p->pipes[i].valid && p->pipes[i].bs)
        ID3D11BlendState_Release(p->pipes[i].bs);
    for (int i = 0; i < 8; i++) if (p->samplers[i]) ID3D11SamplerState_Release(p->samplers[i]);
    if (p->no_depth) ID3D11DepthStencilState_Release(p->no_depth);
    if (p->rs) ID3D11RasterizerState_Release(p->rs);
    if (p->white_srv) ID3D11ShaderResourceView_Release(p->white_srv);
    if (p->white_tex) ID3D11Texture2D_Release(p->white_tex);
    if (p->staging) ID3D11Texture2D_Release(p->staging);
    if (p->cb) ID3D11Buffer_Release(p->cb);
    if (p->vbo) ID3D11Buffer_Release(p->vbo);
    if (p->il) ID3D11InputLayout_Release(p->il);
    if (p->vs) ID3D11VertexShader_Release(p->vs);
    if (p->fs) ID3D11PixelShader_Release(p->fs);
    for (int i = 0; i < 2; i++) {
        if (p->rtv[i]) ID3D11RenderTargetView_Release(p->rtv[i]);
        if (p->rt[i]) ID3D11Texture2D_Release(p->rt[i]);
    }
    if (p->ctx) ID3D11DeviceContext_Release(p->ctx);
    if (p->dev) ID3D11Device_Release(p->dev);
    free(p);
    b->priv = NULL;
}

static int d3d_upload_texture(glide_backend_t *b, uint32_t id, int w, int h, int has_alpha,
                              const uint8_t *rgba) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    int idx = d3dtex_find(p, id), slot = -1;
    if (idx < 0) {
        slot = d3dtex_slot(p, id);
        if (slot < 0) return 0;
        if (p->ntex >= p->captex) {
            int nc = p->captex ? p->captex * 2 : 64;
            d3dtex_t *nt = (d3dtex_t *)realloc(p->tex, (size_t)nc * sizeof *nt);
            if (!nt) return 0;
            p->tex = nt; p->captex = nc;
        }
        idx = p->ntex++;
        memset(&p->tex[idx], 0, sizeof p->tex[idx]);
        p->tex[idx].id = id;
        p->texmap[slot] = idx + 1;
    }
    d3dtex_t *t = &p->tex[idx];
    if (!t->used || t->w != w || t->h != h) {
        if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
        if (t->tex) ID3D11Texture2D_Release(t->tex);
        t->srv = NULL; t->tex = NULL;
        D3D11_TEXTURE2D_DESC td = { .Width = (UINT)w, .Height = (UINT)h, .MipLevels = 1,
            .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 },
            .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
        if (FAILED(ID3D11Device_CreateTexture2D(p->dev, &td, NULL, &t->tex))) { t->used = 0; return 0; }
        ID3D11Device_CreateShaderResourceView(p->dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
        t->w = w; t->h = h;
    }
    t->has_alpha = has_alpha;
    t->used = 1;
    D3D11_BOX box = { 0, 0, 0, (UINT)w, (UINT)h, 1 };
    ID3D11DeviceContext_UpdateSubresource(p->ctx, (ID3D11Resource *)t->tex, 0, &box, rgba,
                                          (UINT)w * 4, 0);
    return 1;
}

static ID3D11BlendState *d3d_get_blend(d3d_priv_t *p, const glide_batch_state_t *st) {
    for (int i = 0; i < p->npipes; i++) {
        d3dpipe_t *q = &p->pipes[i];
        if (q->valid && q->srgb == st->blend_src_rgb && q->drgb == st->blend_dst_rgb &&
            q->sa == st->blend_src_a && q->da == st->blend_dst_a) return q->bs;
    }
    if (p->npipes >= 64) return p->pipes[0].bs;
    D3D11_BLEND_DESC bd = { 0 };
    bd.RenderTarget[0].BlendEnable = !(st->blend_src_rgb == 4 && st->blend_dst_rgb == 0);
    bd.RenderTarget[0].SrcBlend = d3d_blend(st->blend_src_rgb, 1);
    bd.RenderTarget[0].DestBlend = d3d_blend(st->blend_dst_rgb, 0);
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = d3d_blend(st->blend_src_a, 1);
    bd.RenderTarget[0].DestBlendAlpha = d3d_blend(st->blend_dst_a, 0);
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11BlendState *bs = NULL;
    if (FAILED(ID3D11Device_CreateBlendState(p->dev, &bd, &bs))) return NULL;
    int idx = p->npipes++;
    p->pipes[idx].valid = 1;
    p->pipes[idx].srgb = st->blend_src_rgb; p->pipes[idx].drgb = st->blend_dst_rgb;
    p->pipes[idx].sa = st->blend_src_a; p->pipes[idx].da = st->blend_dst_a;
    p->pipes[idx].bs = bs;
    return bs;
}

static void d3d_draw_triangles(glide_backend_t *b, const glide_batch_state_t *st,
                               const glide_vertex_t *v, int ntris) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    if (ntris <= 0) return;
    int target = st->target == 0 ? 0 : 1;
    ID3D11RenderTargetView *rtv = p->rtv[target];
    ID3D11DeviceContext_OMSetRenderTargets(p->ctx, 1, &rtv, NULL);
    float blend[4] = { 1, 1, 1, 1 };
    ID3D11BlendState *bs = d3d_get_blend(p, st);
    ID3D11DeviceContext_OMSetBlendState(p->ctx, bs, blend, 0xffffffffu);
    ID3D11ShaderResourceView *srv = p->white_srv;
    int has_tex = 0;
    if (st->has_texture) {
        int idx = d3dtex_find(p, st->tex_id);
        if (idx >= 0 && p->tex[idx].used && p->tex[idx].srv) { srv = p->tex[idx].srv; has_tex = 1; }
    }
    int combo = (st->filter_linear ? 1 : 0) | (st->clamp_s ? 2 : 0) | (st->clamp_t ? 4 : 0);
    ID3D11DeviceContext_PSSetShaderResources(p->ctx, 0, 1, &srv);
    ID3D11DeviceContext_PSSetSamplers(p->ctx, 0, 1, &p->samplers[combo]);

    d3d_pc_t pc;
    memset(&pc, 0, sizeof pc);
    pc.const_c[0] = st->const_r; pc.const_c[1] = st->const_g; pc.const_c[2] = st->const_b; pc.const_c[3] = st->const_a;
    pc.chroma[0] = st->chroma_r; pc.chroma[1] = st->chroma_g; pc.chroma[2] = st->chroma_b; pc.chroma[3] = 1.0f;
    pc.uvscale[0] = st->u_scale; pc.uvscale[1] = st->v_scale;
    pc.view[0] = 2.0f / (float)p->w; pc.view[1] = 2.0f / (float)p->h;
    pc.has_tex = has_tex; pc.chroma_on = st->chroma_enable; pc.tex_alpha = st->tex_has_alpha;
    pc.cfn = st->combine_rgb_fn; pc.cfac = st->combine_rgb_fac; pc.cloc = st->combine_rgb_local;
    pc.coth = st->combine_rgb_other; pc.cinv = st->combine_rgb_invert;
    pc.afn = st->combine_a_fn; pc.afac = st->combine_a_fac; pc.aloc = st->combine_a_local;
    pc.aoth = st->combine_a_other; pc.ainv = st->combine_a_invert;
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(p->ctx, (ID3D11Resource *)p->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, &pc, sizeof pc);
        ID3D11DeviceContext_Unmap(p->ctx, (ID3D11Resource *)p->cb, 0);
    }
    ID3D11DeviceContext_VSSetConstantBuffers(p->ctx, 0, 1, &p->cb);
    ID3D11DeviceContext_PSSetConstantBuffers(p->ctx, 0, 1, &p->cb);

    int nverts = ntris * 3;
    if ((uint32_t)nverts > p->vbo_cap) return;
    D3D11_MAPPED_SUBRESOURCE vms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(p->ctx, (ID3D11Resource *)p->vbo, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &vms))) {
        d3dv_t *dst = (d3dv_t *)vms.pData;
        for (int i = 0; i < nverts; i++) {
            dst[i].x = v[i].x; dst[i].y = v[i].y;
            dst[i].r = v[i].r; dst[i].g = v[i].g; dst[i].b = v[i].b; dst[i].a = v[i].a;
            dst[i].sow = v[i].sow; dst[i].tow = v[i].tow; dst[i].oow = v[i].oow;
        }
        ID3D11DeviceContext_Unmap(p->ctx, (ID3D11Resource *)p->vbo, 0);
    }
    UINT stride = sizeof(d3dv_t), off = 0;
    ID3D11DeviceContext_IASetVertexBuffers(p->ctx, 0, 1, &p->vbo, &stride, &off);
    ID3D11DeviceContext_IASetPrimitiveTopology(p->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(p->ctx, (UINT)nverts, 0);
}

static void d3d_clear(glide_backend_t *b, int target, float r, float g, float bl, float a) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    if (target < 0 || target > 1) return;
    ID3D11RenderTargetView *rtv = p->rtv[target];
    ID3D11DeviceContext_OMSetRenderTargets(p->ctx, 1, &rtv, NULL);
    float c[4] = { r, g, bl, a };
    ID3D11DeviceContext_ClearRenderTargetView(p->ctx, p->rtv[target], c);
}

static int d3d_read_target(glide_backend_t *b, int target, uint16_t *dst, int w, int h) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    ID3D11DeviceContext_OMSetRenderTargets(p->ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopyResource(p->ctx, (ID3D11Resource *)p->staging,
                                     (ID3D11Resource *)p->rt[target]);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (FAILED(ID3D11DeviceContext_Map(p->ctx, (ID3D11Resource *)p->staging, 0,
                                       D3D11_MAP_READ, 0, &ms))) return 0;
    const uint8_t *src = (const uint8_t *)ms.pData;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * ms.RowPitch;
        uint16_t *d = dst + (size_t)y * w;
        for (int x = 0; x < w; x++)
            d[x] = glide_rgb888_to_565(s[x * 4], s[x * 4 + 1], s[x * 4 + 2]);
    }
    ID3D11DeviceContext_Unmap(p->ctx, (ID3D11Resource *)p->staging, 0);
    return 1;
}

static int d3d_upload_target(glide_backend_t *b, int target, const uint16_t *src, int w, int h) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    size_t need = (size_t)w * h * 4;
    if (p->conv_cap < need) {
        uint8_t *nc = (uint8_t *)realloc(p->conv, need);
        if (!nc) return 0;
        p->conv = nc; p->conv_cap = need;
    }
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (size_t)y * w;
        uint8_t *d = p->conv + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, bl;
            glide_565_to_888(s[x], &r, &g, &bl);
            d[x * 4] = r; d[x * 4 + 1] = g; d[x * 4 + 2] = bl; d[x * 4 + 3] = 255;
        }
    }
    ID3D11DeviceContext_OMSetRenderTargets(p->ctx, 0, NULL, NULL);
    D3D11_BOX box = { 0, 0, 0, (UINT)w, (UINT)h, 1 };
    ID3D11DeviceContext_UpdateSubresource(p->ctx, (ID3D11Resource *)p->rt[target], 0, &box,
                                          p->conv, (UINT)w * 4, 0);
    return 1;
}

static void d3d_swap(glide_backend_t *b) {
    d3d_priv_t *p = (d3d_priv_t *)b->priv;
    ID3D11Texture2D *t = p->rt[0]; p->rt[0] = p->rt[1]; p->rt[1] = t;
    ID3D11RenderTargetView *r = p->rtv[0]; p->rtv[0] = p->rtv[1]; p->rtv[1] = r;
}

int glide_backend_d3d_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    memset(b, 0, sizeof *b);
    if (d3d_init(b, w, h, err, errlen) != 0) return -1;
    b->name = "direct3d";
    b->shutdown = d3d_shutdown;
    b->upload_texture = d3d_upload_texture;
    b->draw_triangles = d3d_draw_triangles;
    b->clear = d3d_clear;
    b->read_target = d3d_read_target;
    b->upload_target = d3d_upload_target;
    b->swap_targets = d3d_swap;
    return 0;
}
#endif
