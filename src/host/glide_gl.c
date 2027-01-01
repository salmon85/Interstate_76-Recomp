/* glide_gl.c - OpenGL (GLES2 via headless EGL) render backend.
 *
 * Keeps two RGBA8 FBO targets and converts them to/from the guest's RGB565
 * LFB.  Loads EGL/GLES entry points at run time so the binary has no hard EGL
 * link dependency and falls back to the software backend on machines without
 * a usable EGL/GL driver.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glide_backend.h"

#if !defined(_WIN32) && defined(__has_include)
#if __has_include(<EGL/egl.h>) && __has_include(<EGL/eglext.h>) && \
    __has_include(<GLES2/gl2.h>) && __has_include(<dlfcn.h>)
#define GLIDE_HAVE_EGL 1
#endif
#endif

#ifndef GLIDE_HAVE_EGL

int glide_backend_gl_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    (void)b; (void)w; (void)h;
    if (err) snprintf(err, errlen, "OpenGL/EGL not available in this build");
    return -1;
}

#else

#include <dlfcn.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x313D
#endif
#ifndef EGL_OPENGL_ES2_BIT
#define EGL_OPENGL_ES2_BIT 0x0004
#endif

/* ---- dynamically loaded EGL/GLES entry points ---------------------------- */
#define EGL_FN(name, type) static type name##_p;
typedef EGLDisplay (*PFN_eglGetDisplay_t)(EGLNativeDisplayType);
typedef EGLDisplay (*PFN_eglGetPlatformDisplayEXT_t)(EGLenum, void *, const EGLint *);
typedef EGLBoolean (*PFN_eglInitialize_t)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*PFN_eglBindAPI_t)(EGLenum);
typedef EGLBoolean (*PFN_eglChooseConfig_t)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*PFN_eglCreateContext_t)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLSurface (*PFN_eglCreatePbufferSurface_t)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLBoolean (*PFN_eglMakeCurrent_t)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (*PFN_eglDestroySurface_t)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*PFN_eglDestroyContext_t)(EGLDisplay, EGLContext);
typedef EGLBoolean (*PFN_eglTerminate_t)(EGLDisplay);
typedef const char *(*PFN_eglQueryString_t)(EGLDisplay, EGLint);
typedef __eglMustCastToProperFunctionPointerType (*PFN_eglGetProcAddress_t)(const char *);

static PFN_eglGetDisplay_t p_eglGetDisplay;
static PFN_eglGetPlatformDisplayEXT_t p_eglGetPlatformDisplayEXT;
static PFN_eglInitialize_t p_eglInitialize;
static PFN_eglBindAPI_t p_eglBindAPI;
static PFN_eglChooseConfig_t p_eglChooseConfig;
static PFN_eglCreateContext_t p_eglCreateContext;
static PFN_eglCreatePbufferSurface_t p_eglCreatePbufferSurface;
static PFN_eglMakeCurrent_t p_eglMakeCurrent;
static PFN_eglDestroySurface_t p_eglDestroySurface;
static PFN_eglDestroyContext_t p_eglDestroyContext;
static PFN_eglTerminate_t p_eglTerminate;
static PFN_eglQueryString_t p_eglQueryString;
static PFN_eglGetProcAddress_t p_eglGetProcAddress;

static void *gl_proc(const char *name) {
    if (!p_eglGetProcAddress) return NULL;
    return (void *)p_eglGetProcAddress(name);
}

static PFNGLGETSTRINGPROC glGetString_p;
static PFNGLGETERRORPROC glGetError_p;
static PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers_p;
static PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer_p;
static PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D_p;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC glCheckFramebufferStatus_p;
static PFNGLGENTEXTURESPROC glGenTextures_p;
static PFNGLBINDTEXTUREPROC glBindTexture_p;
static PFNGLTEXPARAMETERIPROC glTexParameteri_p;
static PFNGLTEXIMAGE2DPROC glTexImage2D_p;
static PFNGLTEXSUBIMAGE2DPROC glTexSubImage2D_p;
static PFNGLDELETETEXTURESPROC glDeleteTextures_p;
static PFNGLDELETESHADERPROC glDeleteShader_p;
static PFNGLCREATESHADERPROC glCreateShader_p;
static PFNGLSHADERSOURCEPROC glShaderSource_p;
static PFNGLCOMPILESHADERPROC glCompileShader_p;
static PFNGLGETSHADERIVPROC glGetShaderiv_p;
static PFNGLGETSHADERINFOLOGPROC glGetShaderInfoLog_p;
static PFNGLCREATEPROGRAMPROC glCreateProgram_p;
static PFNGLATTACHSHADERPROC glAttachShader_p;
static PFNGLBINDATTRIBLOCATIONPROC glBindAttribLocation_p;
static PFNGLLINKPROGRAMPROC glLinkProgram_p;
static PFNGLGETPROGRAMIVPROC glGetProgramiv_p;
static PFNGLGETPROGRAMINFOLOGPROC glGetProgramInfoLog_p;
static PFNGLUSEPROGRAMPROC glUseProgram_p;
static PFNGLGETUNIFORMLOCATIONPROC glGetUniformLocation_p;
static PFNGLUNIFORM1IPROC glUniform1i_p;
static PFNGLUNIFORM1FPROC glUniform1f_p;
static PFNGLUNIFORM2FPROC glUniform2f_p;
static PFNGLUNIFORM4FPROC glUniform4f_p;
static PFNGLVIEWPORTPROC glViewport_p;
static PFNGLENABLEPROC glEnable_p;
static PFNGLDISABLEPROC glDisable_p;
static PFNGLBLENDFUNCPROC glBlendFunc_p;
static PFNGLCLEARCOLORPROC glClearColor_p;
static PFNGLCLEARPROC glClear_p;
static PFNGLDRAWARRAYSPROC glDrawArrays_p;
static PFNGLGENBUFFERSPROC glGenBuffers_p;
static PFNGLBINDBUFFERPROC glBindBuffer_p;
static PFNGLBUFFERDATAPROC glBufferData_p;
static PFNGLENABLEVERTEXATTRIBARRAYPROC glEnableVertexAttribArray_p;
static PFNGLVERTEXATTRIBPOINTERPROC glVertexAttribPointer_p;
static PFNGLREADPIXELSPROC glReadPixels_p;
static PFNGLFINISHPROC glFinish_p;
static PFNGLPIXELSTOREIPROC glPixelStorei_p;
static PFNGLDELETEFRAMEBUFFERSPROC glDeleteFramebuffers_p;
static PFNGLDELETEPROGRAMPROC glDeleteProgram_p;
static PFNGLDELETEBUFFERSPROC glDeleteBuffers_p;
static PFNGLACTIVETEXTUREPROC glActiveTexture_p;
static PFNGLDISABLEVERTEXATTRIBARRAYPROC glDisableVertexAttribArray_p;

static int load_gl_funcs(void) {
#define LL(name) do { name##_p = (void *)gl_proc(#name); if (!name##_p) return -1; } while (0)
    LL(glGetString); LL(glGetError); LL(glGenFramebuffers); LL(glBindFramebuffer);
    LL(glFramebufferTexture2D); LL(glCheckFramebufferStatus); LL(glGenTextures);
    LL(glBindTexture); LL(glTexParameteri); LL(glTexImage2D); LL(glTexSubImage2D);
    LL(glDeleteTextures); LL(glCreateShader); LL(glShaderSource); LL(glCompileShader);
    LL(glGetShaderiv); LL(glGetShaderInfoLog); LL(glCreateProgram); LL(glAttachShader);
    LL(glBindAttribLocation); LL(glLinkProgram); LL(glGetProgramiv); LL(glGetProgramInfoLog);
    LL(glUseProgram); LL(glGetUniformLocation); LL(glUniform1i); LL(glUniform1f);
    LL(glUniform2f); LL(glUniform4f); LL(glViewport); LL(glEnable); LL(glDisable);
    LL(glBlendFunc); LL(glClearColor); LL(glClear); LL(glDrawArrays); LL(glGenBuffers);
    LL(glBindBuffer); LL(glBufferData); LL(glEnableVertexAttribArray); LL(glVertexAttribPointer);
    LL(glReadPixels); LL(glFinish); LL(glPixelStorei); LL(glDeleteFramebuffers);
    LL(glDeleteProgram); LL(glDeleteBuffers); LL(glActiveTexture); LL(glDisableVertexAttribArray);
    LL(glDeleteShader);
#undef LL
    return 0;
}

/* ---- shaders ------------------------------------------------------------- */
static const char *k_vs =
    "attribute vec2 a_pos;\n"
    "attribute vec4 a_col;\n"
    "attribute vec3 a_tex;\n"
    "uniform vec2 u_view;\n"
    "varying vec4 v_col;\n"
    "varying vec3 v_tex;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos.x * u_view.x - 1.0, 1.0 - a_pos.y * u_view.y, 0.0, 1.0);\n"
    "  v_col = a_col; v_tex = a_tex;\n"
    "}\n";

static const char *k_fs =
    "precision mediump float;\n"
    "varying vec4 v_col;\n"
    "varying vec3 v_tex;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_uvscale;\n"
    "uniform vec4 u_const;\n"
    "uniform vec4 u_chroma;\n"
    "uniform int u_has_tex, u_chroma_on, u_tex_alpha;\n"
    "uniform int u_cfn, u_cfac, u_cloc, u_coth, u_cinv;\n"
    "uniform int u_afn, u_afac, u_aloc, u_aoth, u_ainv;\n"
    "float factor_s(int fac, float la, float oa, float ta) {\n"
    "  if (fac == 0) return 0.0;\n"
    "  if (fac == 2) return oa;\n"
    "  if (fac == 3) return la;\n"
    "  if (fac == 4) return ta;\n"
    "  if (fac == 8) return 1.0;\n"
    "  if (fac == 9) return 1.0; /* one minus local handled per channel */\n"
    "  if (fac == 0x0a) return 1.0 - oa;\n"
    "  if (fac == 0x0b) return 1.0 - la;\n"
    "  if (fac == 0x0c) return 1.0 - ta;\n"
    "  if (fac == 0x0d) return 1.0;\n"
    "  return 0.0;\n"
    "}\n"
    "vec3 factor_v(int fac, vec3 lc, float la, float oa, float ta) {\n"
    "  if (fac == 1) return lc;\n"
    "  if (fac == 9) return vec3(1.0) - lc;\n"
    "  return vec3(factor_s(fac, la, oa, ta));\n"
    "}\n"
    "float comb_s(int fn, float f, float l, float o, float la) {\n"
    "  if (fn == 0) return 0.0;\n"
    "  if (fn == 1) return l;\n"
    "  if (fn == 2) return la;\n"
    "  if (fn == 3) return f * o;\n"
    "  if (fn == 4) return f * o + l;\n"
    "  if (fn == 5) return f * o + la;\n"
    "  if (fn == 6) return f * (o - l);\n"
    "  if (fn == 7) return f * (o - l) + l;\n"
    "  if (fn == 8) return f * (o - l) + la;\n"
    "  if (fn == 9) return f * (-l) + l;\n"
    "  if (fn == 0x10) return f * (-l) + la;\n"
    "  return o;\n"
    "}\n"
    "vec3 comb_v(int fn, vec3 f, vec3 l, vec3 o, float la) {\n"
    "  if (fn == 0) return vec3(0.0);\n"
    "  if (fn == 1) return l;\n"
    "  if (fn == 2) return vec3(la);\n"
    "  if (fn == 3) return f * o;\n"
    "  if (fn == 4) return f * o + l;\n"
    "  if (fn == 5) return f * o + vec3(la);\n"
    "  if (fn == 6) return f * (o - l);\n"
    "  if (fn == 7) return f * (o - l) + l;\n"
    "  if (fn == 8) return f * (o - l) + vec3(la);\n"
    "  if (fn == 9) return f * (-l) + l;\n"
    "  if (fn == 0x10) return f * (-l) + vec3(la);\n"
    "  return o;\n"
    "}\n"
    "void main() {\n"
    "  vec4 tex = vec4(1.0);\n"
    "  float ioow = v_tex.z;\n"
    "  if (abs(ioow) < 1e-9) ioow = 1.0;\n"
    "  vec2 uv = (v_tex.xy / ioow) * u_uvscale;\n"
    "  if (u_has_tex != 0) tex = texture2D(u_tex, uv);\n"
    "  if (u_chroma_on != 0) {\n"
    "    if (u_tex_alpha != 0) { if (tex.a < 0.5) discard; }\n"
    "    else if (abs(tex.r - u_chroma.r) < 0.02 && abs(tex.g - u_chroma.g) < 0.02 && abs(tex.b - u_chroma.b) < 0.02) discard;\n"
    "  }\n"
    "  vec3 cl = u_cloc == 0 ? v_col.rgb : (u_cloc == 1 ? u_const.rgb : vec3(0.0));\n"
    "  float cla = u_cloc == 0 ? v_col.a : (u_cloc == 1 ? u_const.a : 0.0);\n"
    "  vec3 co = u_coth == 0 ? v_col.rgb : (u_coth == 1 ? tex.rgb : u_const.rgb);\n"
    "  float coa = u_coth == 0 ? v_col.a : (u_coth == 1 ? tex.a : u_const.a);\n"
    "  vec3 cf = factor_v(u_cfac, cl, cla, coa, tex.a);\n"
    "  vec3 rgb = comb_v(u_cfn, cf, cl, co, cla);\n"
    "  if (u_cinv != 0) rgb = vec3(1.0) - rgb;\n"
    "  float al = u_aloc == 0 ? v_col.a : (u_aloc == 1 ? u_const.a : 0.0);\n"
    "  float ao = u_aoth == 0 ? v_col.a : (u_aoth == 1 ? tex.a : u_const.a);\n"
    "  float af = factor_s(u_afac, al, ao, tex.a);\n"
    "  float alpha = comb_s(u_afn, af, al, ao, al);\n"
    "  if (u_ainv != 0) alpha = 1.0 - alpha;\n"
    "  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), clamp(alpha, 0.0, 1.0));\n"
    "}\n";

/* ---- backend state ------------------------------------------------------- */
typedef struct {
    uint32_t id;
    GLuint tex;
    int w, h, has_alpha, used;
} gtex_t;

#define GL_TEX_HASH 4096
typedef struct {
    int w, h;
    void *egl_lib;
    EGLDisplay dpy;
    EGLContext ctx;
    EGLSurface surf;
    EGLConfig cfg;
    GLuint fbo[2], fbotex[2];
    GLuint prog, vbo, white_tex;
    GLuint elems[2];
    uint32_t elems_cap;
    int aloc_pos, aloc_col, aloc_tex;
    struct { GLint view, uvscale, tex, constc, chroma, hastex, chroma_on, tex_alpha;
             GLint cfn, cfac, cloc, coth, cinv, afn, afac, aloc, aoth, ainv; } u;
    gtex_t *tex;
    int ntex, captex;
    int texmap[GL_TEX_HASH];
    uint8_t *readbuf;
    uint8_t *upbuf;
} gl_priv_t;

static uint32_t gtex_hash(uint32_t id) {
    id ^= id >> 16; id *= 0x7feb352du; id ^= id >> 15; id *= 0x846ca68bu; id ^= id >> 16;
    return id & (GL_TEX_HASH - 1);
}
static int gtex_find(gl_priv_t *p, uint32_t id) {
    uint32_t h = gtex_hash(id);
    for (int i = 0; i < GL_TEX_HASH; i++) {
        int v = p->texmap[(h + (uint32_t)i) & (GL_TEX_HASH - 1)];
        if (!v) return -1;
        if (p->tex[v - 1].id == id && p->tex[v - 1].used) return v - 1;
    }
    return -1;
}
static int gtex_slot(gl_priv_t *p, uint32_t id) {
    uint32_t h = gtex_hash(id);
    for (int i = 0; i < GL_TEX_HASH; i++) {
        int slot = (int)((h + (uint32_t)i) & (GL_TEX_HASH - 1));
        int v = p->texmap[slot];
        if (!v || !p->tex[v - 1].used || p->tex[v - 1].id == id) return slot;
    }
    return -1;
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader_p(type);
    glShaderSource_p(s, 1, &src, NULL);
    glCompileShader_p(s);
    GLint ok = 0;
    glGetShaderiv_p(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog_p(s, sizeof log, NULL, log);
        fprintf(stderr, "[glide/gl] shader compile failed: %s\n", log);
        glDeleteShader_p(s);
        return 0;
    }
    return s;
}

static int gl_load_libs(gl_priv_t *p, char *err, size_t errlen) {
    void *lib = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) lib = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) lib = dlopen("/usr/lib/x86_64-linux-gnu/libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) { if (err) snprintf(err, errlen, "cannot open libEGL"); return -1; }
    p->egl_lib = lib;
#define SYM(var, name) do { *(void **)&var = dlsym(lib, name); if (!var) { if (err) snprintf(err, errlen, "EGL symbol %s missing", name); return -1; } } while (0)
    SYM(p_eglGetDisplay, "eglGetDisplay");
    SYM(p_eglInitialize, "eglInitialize");
    SYM(p_eglBindAPI, "eglBindAPI");
    SYM(p_eglChooseConfig, "eglChooseConfig");
    SYM(p_eglCreateContext, "eglCreateContext");
    SYM(p_eglCreatePbufferSurface, "eglCreatePbufferSurface");
    SYM(p_eglMakeCurrent, "eglMakeCurrent");
    SYM(p_eglDestroySurface, "eglDestroySurface");
    SYM(p_eglDestroyContext, "eglDestroyContext");
    SYM(p_eglTerminate, "eglTerminate");
    SYM(p_eglQueryString, "eglQueryString");
    SYM(p_eglGetProcAddress, "eglGetProcAddress");
#undef SYM
    p_eglGetPlatformDisplayEXT = (PFN_eglGetPlatformDisplayEXT_t)gl_proc("eglGetPlatformDisplayEXT");

    EGLDisplay dpy = EGL_NO_DISPLAY;
    if (p_eglGetPlatformDisplayEXT)
        dpy = p_eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY && p_eglGetPlatformDisplayEXT)
        dpy = p_eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT, EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) { if (err) snprintf(err, errlen, "eglGetDisplay failed"); return -1; }
    EGLint maj = 0, min = 0;
    if (!p_eglInitialize(dpy, &maj, &min)) { if (err) snprintf(err, errlen, "eglInitialize failed"); return -1; }
    p->dpy = dpy;
    if (!p_eglBindAPI(EGL_OPENGL_ES_API)) { if (err) snprintf(err, errlen, "eglBindAPI ES failed"); return -1; }
    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = NULL; EGLint ncfg = 0;
    EGLBoolean have_cfg = p_eglChooseConfig(dpy, cfg_attribs, &cfg, 1, &ncfg) && ncfg > 0;
    if (!have_cfg) {
        const EGLint cfg_attribs2[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE
        };
        have_cfg = p_eglChooseConfig(dpy, cfg_attribs2, &cfg, 1, &ncfg) && ncfg > 0;
    }
    if (!have_cfg) { if (err) snprintf(err, errlen, "eglChooseConfig found no ES2 config"); return -1; }
    p->cfg = cfg;
    const EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = p_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT) { if (err) snprintf(err, errlen, "eglCreateContext failed"); return -1; }
    p->ctx = ctx;
    const EGLint pb_attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLSurface surf = EGL_NO_SURFACE;
    if (have_cfg) surf = p_eglCreatePbufferSurface(dpy, cfg, pb_attribs);
    if (surf == EGL_NO_SURFACE) {
        const char *ext = p_eglQueryString(dpy, EGL_EXTENSIONS);
        if (!ext || !strstr(ext, "EGL_KHR_surfaceless_context")) {
            if (err) snprintf(err, errlen, "no EGL pbuffer/surfaceless context support");
            return -1;
        }
    }
    p->surf = surf;
    if (!p_eglMakeCurrent(dpy, surf, surf, ctx)) { if (err) snprintf(err, errlen, "eglMakeCurrent failed"); return -1; }
    if (load_gl_funcs() != 0) { if (err) snprintf(err, errlen, "GLES2 entry points missing"); return -1; }

    const char *vendor = (const char *)glGetString_p(GL_VENDOR);
    const char *renderer = (const char *)glGetString_p(GL_RENDERER);
    fprintf(stderr, "[glide/gl] EGL %s / %s (%s)\n", vendor ? vendor : "?", renderer ? renderer : "?", p_eglQueryString(dpy, EGL_VERSION) ? p_eglQueryString(dpy, EGL_VERSION) : "?");
    return 0;
}

static int gl_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    gl_priv_t *p = (gl_priv_t *)calloc(1, sizeof *p);
    if (!p) { if (err) snprintf(err, errlen, "OpenGL: out of memory"); return -1; }
    b->priv = p;
    p->w = w; p->h = h;
    if (gl_load_libs(p, err, errlen) != 0) { free(p); b->priv = NULL; return -1; }
    GLuint vs = compile_shader(GL_VERTEX_SHADER, k_vs);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, k_fs);
    if (!vs || !fs) { if (err) snprintf(err, errlen, "OpenGL shader compile failed"); return -1; }
    p->prog = glCreateProgram_p();
    glAttachShader_p(p->prog, vs);
    glAttachShader_p(p->prog, fs);
    glBindAttribLocation_p(p->prog, 0, "a_pos");
    glBindAttribLocation_p(p->prog, 1, "a_col");
    glBindAttribLocation_p(p->prog, 2, "a_tex");
    glBindAttribLocation_p(p->prog, 3, "a_tex2");
    glLinkProgram_p(p->prog);
    GLint ok = 0;
    glGetProgramiv_p(p->prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog_p(p->prog, sizeof log, NULL, log);
        if (err) snprintf(err, errlen, "OpenGL link: %s", log);
        return -1;
    }
    p->u.view = glGetUniformLocation_p(p->prog, "u_view");
    p->u.uvscale = glGetUniformLocation_p(p->prog, "u_uvscale");
    p->u.tex = glGetUniformLocation_p(p->prog, "u_tex");
    p->u.constc = glGetUniformLocation_p(p->prog, "u_const");
    p->u.chroma = glGetUniformLocation_p(p->prog, "u_chroma");
    p->u.hastex = glGetUniformLocation_p(p->prog, "u_has_tex");
    p->u.chroma_on = glGetUniformLocation_p(p->prog, "u_chroma_on");
    p->u.tex_alpha = glGetUniformLocation_p(p->prog, "u_tex_alpha");
    p->u.cfn = glGetUniformLocation_p(p->prog, "u_cfn");
    p->u.cfac = glGetUniformLocation_p(p->prog, "u_cfac");
    p->u.cloc = glGetUniformLocation_p(p->prog, "u_cloc");
    p->u.coth = glGetUniformLocation_p(p->prog, "u_coth");
    p->u.cinv = glGetUniformLocation_p(p->prog, "u_cinv");
    p->u.afn = glGetUniformLocation_p(p->prog, "u_afn");
    p->u.afac = glGetUniformLocation_p(p->prog, "u_afac");
    p->u.aloc = glGetUniformLocation_p(p->prog, "u_aloc");
    p->u.aoth = glGetUniformLocation_p(p->prog, "u_aoth");
    p->u.ainv = glGetUniformLocation_p(p->prog, "u_ainv");

    glGenFramebuffers_p(2, p->fbo);
    glGenTextures_p(2, p->fbotex);
    for (int i = 0; i < 2; i++) {
        glBindTexture_p(GL_TEXTURE_2D, p->fbotex[i]);
        glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D_p(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindFramebuffer_p(GL_FRAMEBUFFER, p->fbo[i]);
        glFramebufferTexture2D_p(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p->fbotex[i], 0);
        if (glCheckFramebufferStatus_p(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            if (err) snprintf(err, errlen, "OpenGL FBO incomplete");
            return -1;
        }
    }
    glBindFramebuffer_p(GL_FRAMEBUFFER, 0);
    glGenBuffers_p(1, &p->vbo);
    glGenTextures_p(1, &p->white_tex);
    glBindTexture_p(GL_TEXTURE_2D, p->white_tex);
    uint8_t white[4] = { 255, 255, 255, 255 };
    glTexImage2D_p(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p->readbuf = (uint8_t *)malloc((size_t)w * h * 4);
    p->upbuf = (uint8_t *)malloc((size_t)w * h * 4);
    if (!p->readbuf || !p->upbuf) { if (err) snprintf(err, errlen, "OpenGL out of memory"); return -1; }
    glDisable_p(GL_DEPTH_TEST);
    glDisable_p(GL_CULL_FACE);
    glDisable_p(GL_DITHER);
    for (int i = 0; i < 2; i++) {
        glBindFramebuffer_p(GL_FRAMEBUFFER, p->fbo[i]);
        glClearColor_p(0, 0, 0, 1);
        glClear_p(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer_p(GL_FRAMEBUFFER, 0);
    return 0;
}

static void gl_shutdown(glide_backend_t *b) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    if (!p) return;
    if (p->prog) glDeleteProgram_p(p->prog);
    if (p->vbo) glDeleteBuffers_p(1, &p->vbo);
    if (p->white_tex) glDeleteTextures_p(1, &p->white_tex);
    for (int i = 0; i < p->ntex; i++)
        if (p->tex[i].used && p->tex[i].tex) glDeleteTextures_p(1, &p->tex[i].tex);
    free(p->tex);
    free(p->readbuf); free(p->upbuf);
    if (p->fbotex[0]) glDeleteTextures_p(2, p->fbotex);
    if (p->fbo[0]) glDeleteFramebuffers_p(2, p->fbo);
    if (p->dpy != EGL_NO_DISPLAY) {
        p_eglMakeCurrent(p->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (p->surf != EGL_NO_SURFACE) p_eglDestroySurface(p->dpy, p->surf);
        if (p->ctx != EGL_NO_CONTEXT) p_eglDestroyContext(p->dpy, p->ctx);
        p_eglTerminate(p->dpy);
    }
    if (p->egl_lib) dlclose(p->egl_lib);
    free(p);
    b->priv = NULL;
}

static int gl_upload_texture(glide_backend_t *b, uint32_t id, int w, int h, int has_alpha,
                             const uint8_t *rgba) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    int idx = gtex_find(p, id), slot = -1;
    if (idx < 0) {
        slot = gtex_slot(p, id);
        if (slot < 0) return 0;
        if (p->ntex >= p->captex) {
            int nc = p->captex ? p->captex * 2 : 64;
            gtex_t *nt = (gtex_t *)realloc(p->tex, (size_t)nc * sizeof *nt);
            if (!nt) return 0;
            p->tex = nt; p->captex = nc;
        }
        idx = p->ntex++;
        memset(&p->tex[idx], 0, sizeof p->tex[idx]);
        p->tex[idx].id = id;
        p->texmap[slot] = idx + 1;
    }
    gtex_t *t = &p->tex[idx];
    if (!t->used || !t->tex) {
        glGenTextures_p(1, &t->tex);
        t->used = 1;
    }
    glBindTexture_p(GL_TEXTURE_2D, t->tex);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glPixelStorei_p(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D_p(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    t->w = w; t->h = h; t->has_alpha = has_alpha;
    return 1;
}

static GLenum gl_blend_factor(int f, int is_src) {
    switch (f) {
    case 0: return GL_ZERO;
    case 1: return GL_SRC_ALPHA;
    case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return GL_DST_ALPHA;
    case 4: return GL_ONE;
    case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 7: return GL_ONE_MINUS_DST_ALPHA;
    case 0x0f: return GL_SRC_ALPHA_SATURATE;
    default: return GL_ZERO;
    }
}

typedef struct { float x, y, r, g, b, a, sow, tow, oow; } glv_t;

static void gl_draw_triangles(glide_backend_t *b, const glide_batch_state_t *st,
                              const glide_vertex_t *v, int ntris) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    if (ntris <= 0) return;
    int target = st->target == 0 ? 0 : 1;
    glBindFramebuffer_p(GL_FRAMEBUFFER, p->fbo[target]);
    glViewport_p(0, 0, p->w, p->h);
    glDisable_p(GL_DEPTH_TEST);
    glDisable_p(GL_CULL_FACE);
    glUseProgram_p(p->prog);

    int has_tex = 0;
    if (st->has_texture) {
        int idx = gtex_find(p, st->tex_id);
        if (idx >= 0 && p->tex[idx].used && p->tex[idx].tex) {
            glBindTexture_p(GL_TEXTURE_2D, p->tex[idx].tex);
            glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, st->filter_linear ? GL_LINEAR : GL_NEAREST);
            glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, st->filter_linear ? GL_LINEAR : GL_NEAREST);
            glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st->clamp_s ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexParameteri_p(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st->clamp_t ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            has_tex = 1;
        }
    }
    if (!has_tex) glBindTexture_p(GL_TEXTURE_2D, p->white_tex);

    glUniform2f_p(p->u.view, 2.0f / (float)p->w, 2.0f / (float)p->h);
    glUniform2f_p(p->u.uvscale, st->u_scale, st->v_scale);
    glUniform4f_p(p->u.constc, st->const_r, st->const_g, st->const_b, st->const_a);
    glUniform4f_p(p->u.chroma, st->chroma_r, st->chroma_g, st->chroma_b, 1.0f);
    glUniform1i_p(p->u.hastex, has_tex);
    glUniform1i_p(p->u.chroma_on, st->chroma_enable);
    glUniform1i_p(p->u.tex_alpha, st->tex_has_alpha);
    glUniform1i_p(p->u.cfn, st->combine_rgb_fn);
    glUniform1i_p(p->u.cfac, st->combine_rgb_fac);
    glUniform1i_p(p->u.cloc, st->combine_rgb_local);
    glUniform1i_p(p->u.coth, st->combine_rgb_other);
    glUniform1i_p(p->u.cinv, st->combine_rgb_invert);
    glUniform1i_p(p->u.afn, st->combine_a_fn);
    glUniform1i_p(p->u.afac, st->combine_a_fac);
    glUniform1i_p(p->u.aloc, st->combine_a_local);
    glUniform1i_p(p->u.aoth, st->combine_a_other);
    glUniform1i_p(p->u.ainv, st->combine_a_invert);
    glUniform1i_p(p->u.tex, 0);
    glActiveTexture_p(GL_TEXTURE0);
    if (st->blend_src_rgb == 4 && st->blend_dst_rgb == 0) {
        glDisable_p(GL_BLEND);
    } else {
        glEnable_p(GL_BLEND);
        glBlendFunc_p(gl_blend_factor(st->blend_src_rgb, 1), gl_blend_factor(st->blend_dst_rgb, 0));
    }

    size_t need = (size_t)ntris * 3 * sizeof(glv_t);
    if (need > p->elems_cap) {
        p->elems_cap = (uint32_t)need;
        glBindBuffer_p(GL_ARRAY_BUFFER, p->vbo);
        glBufferData_p(GL_ARRAY_BUFFER, need, NULL, GL_STREAM_DRAW);
    }
    glv_t *tmp = (glv_t *)malloc(need);
    if (!tmp) return;
    for (int i = 0; i < ntris * 3; i++) {
        tmp[i].x = v[i].x; tmp[i].y = v[i].y;
        tmp[i].r = v[i].r; tmp[i].g = v[i].g; tmp[i].b = v[i].b; tmp[i].a = v[i].a;
        tmp[i].sow = v[i].sow; tmp[i].tow = v[i].tow; tmp[i].oow = v[i].oow;
    }
    glBindBuffer_p(GL_ARRAY_BUFFER, p->vbo);
    glBufferData_p(GL_ARRAY_BUFFER, need, tmp, GL_STREAM_DRAW);
    free(tmp);
    glEnableVertexAttribArray_p(0);
    glEnableVertexAttribArray_p(1);
    glEnableVertexAttribArray_p(2);
    glVertexAttribPointer_p(0, 2, GL_FLOAT, GL_FALSE, sizeof(glv_t), (const void *)0);
    glVertexAttribPointer_p(1, 4, GL_FLOAT, GL_FALSE, sizeof(glv_t), (const void *)8);
    glVertexAttribPointer_p(2, 3, GL_FLOAT, GL_FALSE, sizeof(glv_t), (const void *)24);
    glDrawArrays_p(GL_TRIANGLES, 0, ntris * 3);
    glDisableVertexAttribArray_p(0);
    glDisableVertexAttribArray_p(1);
    glDisableVertexAttribArray_p(2);
}

static void gl_clear(glide_backend_t *b, int target, float r, float g, float bl, float a) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    if (target < 0 || target > 1) return;
    glBindFramebuffer_p(GL_FRAMEBUFFER, p->fbo[target]);
    glDisable_p(GL_BLEND);
    glClearColor_p(r, g, bl, a);
    glClear_p(GL_COLOR_BUFFER_BIT);
}

static int gl_read_target(glide_backend_t *b, int target, uint16_t *dst, int w, int h) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    glBindFramebuffer_p(GL_FRAMEBUFFER, p->fbo[target]);
    glFinish_p();
    glPixelStorei_p(GL_PACK_ALIGNMENT, 1);
    glReadPixels_p(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p->readbuf);
    for (int y = 0; y < h; y++) {
        const uint8_t *s = p->readbuf + (size_t)(h - 1 - y) * w * 4;
        uint16_t *d = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) d[x] = glide_rgb888_to_565(s[x * 4], s[x * 4 + 1], s[x * 4 + 2]);
    }
    glBindFramebuffer_p(GL_FRAMEBUFFER, 0);
    return 1;
}

static int gl_upload_target(glide_backend_t *b, int target, const uint16_t *src, int w, int h) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (size_t)y * w;
        uint8_t *d = p->upbuf + (size_t)(h - 1 - y) * w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, bl;
            glide_565_to_888(s[x], &r, &g, &bl);
            d[x * 4] = r; d[x * 4 + 1] = g; d[x * 4 + 2] = bl; d[x * 4 + 3] = 255;
        }
    }
    glBindTexture_p(GL_TEXTURE_2D, p->fbotex[target]);
    glPixelStorei_p(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D_p(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p->upbuf);
    return 1;
}

static void gl_swap(glide_backend_t *b) {
    gl_priv_t *p = (gl_priv_t *)b->priv;
    GLuint t = p->fbo[0]; p->fbo[0] = p->fbo[1]; p->fbo[1] = t;
    t = p->fbotex[0]; p->fbotex[0] = p->fbotex[1]; p->fbotex[1] = t;
}

int glide_backend_gl_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    memset(b, 0, sizeof *b);
    if (gl_init(b, w, h, err, errlen) != 0) return -1;
    b->name = "opengl";
    b->shutdown = gl_shutdown;
    b->upload_texture = gl_upload_texture;
    b->draw_triangles = gl_draw_triangles;
    b->clear = gl_clear;
    b->read_target = gl_read_target;
    b->upload_target = gl_upload_target;
    b->swap_targets = gl_swap;
    return 0;
}

#endif /* GLIDE_HAVE_EGL */
