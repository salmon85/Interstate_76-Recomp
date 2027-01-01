/*
 * msvcrt.c - the MSVCRT.DLL the game's modules import, answered on the host.
 *
 * I76.EXE, I76SHELL.DLL and ZDX5DRAW.DLL are compiled against the dynamic
 * MSVC 5/6 C runtime (102 functions and a handful of data symbols). win32hle
 * has no MSVCRT shims, so this file answers them: libc behind the guest's
 * cdecl ABI, guest-memory buffers and guest callbacks (qsort, bsearch) taken
 * back into the lifted model. The data imports (_iob, _pctype, _mbctype,
 * _acmdln, __mb_cur_max, _adjust_fdiv) get guest variables made at start-up
 * (i76_msvcrt_init) and handed back by i76_data_import.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>

#include "win32hle.h"
#include "i76.h"

#define CRET(v)   RET((uint32_t)(v), 0)
#define CRETV()   RET(0, 0)

static char *G(uint32_t va) { return (char *)hle_ptr(va); }

static const char *hpath(const char *guest, char *out, size_t n, int for_write) {
    if (!guest) return NULL;
    if (hle_host_path(guest, out, n)) return out;
    if (for_write) { hle_host_path_for_write(guest, out, n, 0); return out; }
    return NULL;
}

/* ---- data imports --------------------------------------------------------- */
static uint32_t d_pctype_var, d_mbctype_var, d_mb_cur_max_var, d_acmdln_var;
static uint32_t d_iob_va, d_adjust_fdiv_var, d_errno_va;
static uint32_t d_cmdline_va;

uint32_t i76_data_import(const char *name) {
    if (!strcmp(name, "_pctype")) return d_pctype_var;
    if (!strcmp(name, "_mbctype")) return d_mbctype_var;
    if (!strcmp(name, "__mb_cur_max")) return d_mb_cur_max_var;
    if (!strcmp(name, "_acmdln")) return d_acmdln_var;
    if (!strcmp(name, "_iob")) return d_iob_va;
    if (!strcmp(name, "_adjust_fdiv")) return d_adjust_fdiv_var;
    return 0;
}

/* ctype masks of MSVC's <ctype.h> */
#define _UPPER 0x01u
#define _LOWER 0x02u
#define _DIGIT 0x04u
#define _SPACE 0x08u
#define _PUNCT 0x10u
#define _CNTRL 0x20u
#define _BLANK 0x40u
#define _HEX   0x80u
#define _ALPHA (_UPPER | _LOWER)

static uint32_t ctype_mask(unsigned char c) {
    if (c == ' ' || (c >= 0x09 && c <= 0x0d)) return _SPACE | (c == ' ' ? _BLANK : 0);
    if (c >= '0' && c <= '9') return _DIGIT | _HEX;
    if (c >= 'A' && c <= 'Z') return _UPPER | _ALPHA | (c <= 'F' ? _HEX : 0);
    if (c >= 'a' && c <= 'z') return _LOWER | _ALPHA | (c <= 'f' ? _HEX : 0);
    if (c >= 0x20 && c < 0x7f) return _PUNCT;
    if (c < 0x20 || c == 0x7f) return _CNTRL;
    return 0;
}

/* ---- streams -------------------------------------------------------------- */
#define NSTREAM 256
typedef struct { FILE *f; uint32_t va; int used; int guest; } mstream;
static mstream g_streams[NSTREAM];

static mstream *st_of(uint32_t va) {
    if (!va) return NULL;
    for (int i = 0; i < NSTREAM; i++)
        if (g_streams[i].used && g_streams[i].va == va) return &g_streams[i];
    /* a guest FILE handed in that is one of _iob's 3 entries? */
    if (va >= d_iob_va && va < d_iob_va + 3 * 32 && ((va - d_iob_va) % 32) == 0) {
        int k = (int)((va - d_iob_va) / 32);
        return &g_streams[k];
    }
    return NULL;
}

static uint32_t st_new(FILE *f) {
    for (int i = 3; i < NSTREAM; i++)
        if (!g_streams[i].used) {
            void *p = hle_alloc(64);
            g_streams[i].f = f, g_streams[i].va = hle_va(p), g_streams[i].used = 1, g_streams[i].guest = 1;
            return g_streams[i].va;
        }
    return 0;
}

void i76_msvcrt_init(const char *cmdline) {
    /* _pctype: 258 uint16 entries ([-1] = 0, [c] at +2*(c+1)) */
    uint16_t *pt = (uint16_t *)hle_alloc(258 * 2);
    for (int c = 0; c < 256; c++) pt[c + 1] = (uint16_t)ctype_mask((unsigned char)c);
    d_pctype_var = hle_va(hle_alloc(4));
    MEM32(d_pctype_var) = hle_va(pt) + 2;
    /* _mbctype: 257 bytes of zeros (single-byte locale) */
    uint8_t *mt = (uint8_t *)hle_alloc(258);
    d_mbctype_var = hle_va(hle_alloc(4));
    MEM32(d_mbctype_var) = hle_va(mt) + 1;
    /* __mb_cur_max: int variable, 1 */
    d_mb_cur_max_var = hle_va(hle_alloc(4));
    MEM32(d_mb_cur_max_var) = 1;
    /* _acmdln: char* variable -> the guest command line, including args */
    if (!cmdline || !*cmdline) cmdline = "\"C:\\I76.EXE\"";
    size_t clen = strlen(cmdline) + 1;
    char *cl = (char *)hle_alloc(clen);
    memcpy(cl, cmdline, clen);
    d_cmdline_va = hle_va(cl);
    d_acmdln_var = hle_va(hle_alloc(4));
    MEM32(d_acmdln_var) = d_cmdline_va;
    /* _iob: three 32-byte FILE structs for stdin/stdout/stderr */
    uint8_t *iob = (uint8_t *)hle_alloc(3 * 32);
    d_iob_va = hle_va(iob);
    g_streams[0].f = stdin,  g_streams[0].va = d_iob_va,      g_streams[0].used = 1;
    g_streams[1].f = stdout, g_streams[1].va = d_iob_va + 32, g_streams[1].used = 1;
    g_streams[2].f = stderr, g_streams[2].va = d_iob_va + 64, g_streams[2].used = 1;
    /* _adjust_fdiv: a dword holding a nonzero value */
    d_adjust_fdiv_var = hle_va(hle_alloc(4));
    MEM32(d_adjust_fdiv_var) = 1;
    /* errno cell */
    d_errno_va = hle_va(hle_alloc(4));
    MEM32(d_errno_va) = 0;
}

/* ---- heap ----------------------------------------------------------------- */
static void m_malloc(void)  { CRET(hle_va(hle_alloc(A32(0)))); }
static void m_calloc(void)  { uint32_t n = A32(0) * A32(1); CRET(hle_va(hle_alloc(n ? n : 1))); }
static void m_realloc(void) { void *p = hle_ptr(A32(0)); CRET(hle_va(hle_heap_realloc(p, A32(1), 0))); }
static void m_free(void)    { void *p = hle_ptr(A32(0)); if (p) hle_heap_free(p); CRETV(); }
static void m_msize(void)   { CRET(hle_heap_size(hle_ptr(A32(0)))); }

/* ---- ctype / string ------------------------------------------------------- */
static void m_isctype(void) { int c = (int32_t)A32(0), mask = (int)A32(1);
    uint32_t tbl = MEM32(d_pctype_var);
    CRET((uint32_t)((uint8_t)MEM16(tbl + 2 * (c + 1)) & (uint32_t)mask)); }
static void m_tolower(void) { CRET((uint32_t)(tolower((int)A32(0) & 0xff))); }
static void m_toupper(void) { CRET((uint32_t)(toupper((int)A32(0) & 0xff))); }
static void m_isspace(void) { CRET((uint32_t)(isspace((int)A32(0)) != 0)); }

static void m_strchr(void)  { const char *s = G(A32(0)); int c = (int32_t)A32(1);
    const char *p = s ? strchr(s, c) : NULL; CRET(p ? hle_va(p) : 0); }
static void m_strrchr(void) { const char *s = G(A32(0)); int c = (int32_t)A32(1);
    const char *p = s ? strrchr(s, c) : NULL; CRET(p ? hle_va(p) : 0); }
static void m_strstr(void)  { const char *s = G(A32(0)), *n = G(A32(1));
    const char *p = s && n ? strstr(s, n) : NULL; CRET(p ? hle_va(p) : 0); }
static void m_strpbrk(void) { const char *s = G(A32(0)), *n = G(A32(1));
    const char *p = s && n ? strpbrk(s, n) : NULL; CRET(p ? hle_va(p) : 0); }
static void m_strtok(void) {
    static char *saved;
    char *s = A32(0) ? G(A32(0)) : saved;
    if (!s) CRET(0);
    char *p = strtok(s, G(A32(1)));
    saved = p ? NULL : NULL;    /* glibc strtok keeps its own state */
    CRET(p ? hle_va(p) : 0);
}
static void m_strncpy(void) { char *d = G(A32(0)); const char *s = G(A32(1)); size_t n = A32(2);
    if (d && s) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; }
    CRET(d ? hle_va(d) : 0); }
static void m_memmove(void) { char *d = G(A32(0)); const char *s = G(A32(1)); size_t n = A32(2);
    if (d && s) memmove(d, s, n); CRET(d ? hle_va(d) : 0); }
static void m_strncmp(void) { CRET(strncmp(G(A32(0)), G(A32(1)), A32(2))); }
static void m_stricmp(void) { CRET(strcasecmp(G(A32(0)), G(A32(1)))); }
static void m_strnicmp(void){ const char *a = G(A32(0)), *b = G(A32(1)); uint32_t n = A32(2);
    int r = strncasecmp(a, b, n);
    if (getenv("I76_DEBUG_CD")) fprintf(stderr, "[cd] _strnicmp(\"%s\", \"%s\", %u) = %d\n", a ? a : "(null)", b ? b : "(null)", n, r);
    CRET(r); }
static void m_strlwr(void)  { char *s = G(A32(0)); if (s) for (char *p = s; *p; p++) *p = (char)tolower((unsigned char)*p); CRET(s ? hle_va(s) : 0); }
static void m_ismbcalnum(void)  { int c = (int32_t)A32(0); CRET((uint32_t)(isalnum((unsigned char)c) != 0)); }
static void m_ismbcpunct(void)  { int c = (int32_t)A32(0); CRET((uint32_t)(ispunct((unsigned char)c) != 0)); }
static void m_ismbcspace(void)  { int c = (int32_t)A32(0); CRET((uint32_t)(isspace((unsigned char)c) != 0)); }
static void m_mbsicmp(void)     { CRET(strcasecmp(G(A32(0)), G(A32(1)))); }
static void m_mbsnbicmp(void)   { CRET(strncasecmp(G(A32(0)), G(A32(1)), A32(2))); }
static void m_mbsnbcpy(void)    { char *d = G(A32(0)); const char *s = G(A32(1)); size_t n = A32(2);
    if (d && s) memmove(d, s, n); CRET(d ? hle_va(d) : 0); }
static void m_mbsnbcat(void)    { char *d = G(A32(0)); const char *s = G(A32(1)); size_t n = A32(2);
    if (d && s) { size_t dl = strlen(d); size_t sl = strnlen(s, n); memcpy(d + dl, s, sl); d[dl + sl] = 0; }
    CRET(d ? hle_va(d) : 0); }
static void m_itoa(void)    { int v = (int32_t)A32(0); char *b = G(A32(1)); int radix = (int)A32(2);
    if (!b) CRET(0);
    char tmp[40]; int n = 0; unsigned u = v < 0 && radix == 10 ? (unsigned)(-(long)v) : (unsigned)v;
    if (radix < 2 || radix > 36) radix = 10;
    do { int d = (int)(u % (unsigned)radix); tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (unsigned)radix; } while (u);
    int k = 0; if (v < 0 && radix == 10) b[k++] = '-';
    while (n) b[k++] = tmp[--n];
    b[k] = 0; CRET(hle_va(b)); }

/* ---- C++ operator new/delete ---------------------------------------------- */
static void m_new(void)  { uint32_t n = A32(0); CRET(hle_va(hle_alloc(n ? n : 1))); }
static void m_delete(void){ void *p = hle_ptr(A32(0)); if (p) hle_heap_free(p); CRETV(); }

/* ---- stdio ---------------------------------------------------------------- */
static void m_fopen(void) {
    const char *gpath = G(A32(0)), *mode = G(A32(1));
    char hp[1024];
    int wr = mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+'));
    if (!hpath(gpath, hp, sizeof hp, wr)) {
        fprintf(stderr, "[msvcrt] fopen \"%s\" (%s): not found\n", gpath ? gpath : "(null)", mode ? mode : "?");
        CRET(0);
    }
    if (i76_verbose) fprintf(stderr, "[msvcrt] fopen \"%s\" -> %s\n", gpath, hp);
    char m[8]; size_t k = 0;
    for (const char *p = mode ? mode : "r"; *p && k < sizeof m - 1; p++) {
        if (*p == 't' || *p == 'c' || *p == 'n') continue;
        if (*p == 'b') continue;
        m[k++] = *p;
    }
    m[k] = 0;
    if (!m[0]) { m[0] = 'r'; m[1] = 0; }
    FILE *f = fopen(hp, m);
    if (!f) { MEM32(d_errno_va) = errno; CRET(0); }
    uint32_t va = st_new(f);
    if (!va) { fclose(f); CRET(0); }
    CRET(va);
}
static void m_fclose(void) { mstream *s = st_of(A32(0)); int r = -1;
    if (s && s->f) { if (s->guest) { r = fclose(s->f); hle_free(hle_ptr(s->va)); s->used = 0; s->f = NULL; }
                     else r = fflush(s->f); }
    CRET(r); }
static void m_fflush(void) { uint32_t va = A32(0); FILE *f = va ? (st_of(va) ? st_of(va)->f : NULL) : NULL;
    if (va && !f) CRET(-1);
    CRET(fflush(f)); }
static void m_fgetc(void) { mstream *s = st_of(A32(0)); CRET(s && s->f ? fgetc(s->f) : -1); }
static void m_getc(void)  { mstream *s = st_of(A32(0)); CRET(s && s->f ? fgetc(s->f) : -1); }
static void m_ungetc(void) { int c = (int32_t)A32(0); mstream *s = st_of(A32(1)); CRET(s && s->f ? ungetc(c, s->f) : -1); }
static void m_fputc(void) { int c = (int32_t)A32(0); mstream *s = st_of(A32(1)); CRET(s && s->f ? fputc(c, s->f) : -1); }
static void m_fputs(void) { const char *str = G(A32(0)); mstream *s = st_of(A32(1)); CRET(s && s->f && str ? fputs(str, s->f) : -1); }
static void m_fgets(void) { char *b = G(A32(0)); int n = (int32_t)A32(1); mstream *s = st_of(A32(2));
    if (!b || n <= 0 || !s || !s->f) CRET(0);
    CRET(fgets(b, n, s->f) ? hle_va(b) : 0); }
static void m_fread(void) { void *b = hle_ptr(A32(0)); size_t sz = A32(1), cnt = A32(2); mstream *s = st_of(A32(3));
    CRET(s && s->f && b ? fread(b, sz, cnt, s->f) : 0); }
static void m_fwrite(void) { const void *b = hle_ptr(A32(0)); size_t sz = A32(1), cnt = A32(2); mstream *s = st_of(A32(3));
    CRET(s && s->f && b ? fwrite(b, sz, cnt, s->f) : 0); }
static void m_fseek(void) { mstream *s = st_of(A32(0)); CRET(s && s->f ? fseek(s->f, (int32_t)A32(1), (int)A32(2)) : -1); }
static void m_ftell(void) { mstream *s = st_of(A32(0)); CRET(s && s->f ? ftell(s->f) : -1); }
static void m_setvbuf(void) { mstream *s = st_of(A32(0)); if (s && s->f && A32(1) == 0) setvbuf(s->f, NULL, _IONBF, 0); CRET(0); }

static void m_sprintf(void) {
    static char buf[65536];
    char *out = G(A32(0)); const char *fmt = G(A32(1));
    int n = hle_guest_format(buf, sizeof buf, fmt, g_esp + 12);
    if (out) memcpy(out, buf, (size_t)n + 1);
    CRET(n);
}
static void m_vsnprintf(void) {
    char *out = G(A32(0)); size_t n = A32(1); const char *fmt = G(A32(2)); uint32_t va = A32(3);
    if (!out || !n) CRET(0);
    int r = hle_guest_format(out, n, fmt, va);
    CRET(r);
}
static void m_fprintf(void) {
    static char buf[65536];
    mstream *s = st_of(A32(0)); const char *fmt = G(A32(1));
    int n = hle_guest_format(buf, sizeof buf, fmt, g_esp + 12);
    if (s && s->f) fwrite(buf, 1, (size_t)n, s->f);
    CRET(n);
}

/* ---- mini scanf ----------------------------------------------------------- */
typedef struct { const char *s; size_t pos; FILE *f; } scan_src;
static int sc_get(scan_src *c) { if (c->f) return fgetc(c->f); unsigned char ch = (unsigned char)c->s[c->pos];
    if (!ch) return EOF; c->pos++; return ch; }
static void sc_unget(scan_src *c, int ch) { if (ch == EOF) return; if (c->f) ungetc(ch, c->f);
    else if (c->pos) c->pos--; }

static int g_scan_assigned;
static int do_scanf(scan_src *c, const char *fmt, uint32_t args) {
    int assigned = 0;
    const char *p = fmt;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\n') { int ch; do { ch = sc_get(c); } while (ch != EOF && isspace(ch)); sc_unget(c, ch); while (isspace((unsigned char)*p)) p++; continue; }
        if (*p != '%') { int ch = sc_get(c); if (ch != (unsigned char)*p) { sc_unget(c, ch); break; } p++; continue; }
        p++;
        if (*p == '%') { int ch = sc_get(c); if (ch != '%') { sc_unget(c, ch); break; } p++; continue; }
        int suppress = 0; if (*p == '*') { suppress = 1; p++; }
        int width = 0; while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        int lng = 0; while (*p == 'h' || *p == 'l' || *p == 'L') { if (*p == 'l') lng = 1; p++; }
        char conv = *p++;
        if (conv == 'n') { if (!suppress) { MEM32(MEM32(args)) = (uint32_t)c->pos; args += 4; } continue; }
        if (conv == '[') { /* scan set */
            int neg = 0; if (*p == '^') { neg = 1; p++; }
            unsigned char set[256] = {0};
            if (*p == ']') { set[']'] = 1; p++; }
            while (*p && *p != ']') {
                if (p[1] == '-' && p[2] && p[2] != ']') { for (int k = (unsigned char)p[0]; k <= (unsigned char)p[2]; k++) set[k] = 1; p += 3; }
                else set[(unsigned char)*p++] = 1;
            }
            if (*p == ']') p++;
            char *out = suppress ? NULL : G(MEM32(args));
            int n = 0, ch;
            while (width == 0 || n < width) {
                ch = sc_get(c);
                if (ch == EOF) break;
                int hit = set[(unsigned char)ch];
                if (neg ? hit : !hit) { sc_unget(c, ch); break; }
                if (out) out[n] = (char)ch;
                n++;
            }
            if (n == 0 && !suppress) break;
            if (!suppress) { if (out) out[n] = 0; args += 4; assigned++; }
            continue;
        }
        if (conv == 'c') { int w = width ? width : 1; char *out = suppress ? NULL : G(MEM32(args));
            int n = 0; for (; n < w; n++) { int ch = sc_get(c); if (ch == EOF) break; if (out) out[n] = (char)ch; }
            if (!suppress) { args += 4; assigned++; }
            continue; }
        if (conv == 's') { int ch; do { ch = sc_get(c); } while (ch != EOF && isspace(ch));
            if (ch == EOF) break;
            char *out = suppress ? NULL : G(MEM32(args)); int n = 0;
            while (ch != EOF && !isspace(ch) && (width == 0 || n < width)) { if (out) out[n] = (char)ch; n++; ch = sc_get(c); }
            sc_unget(c, ch);
            if (n == 0 && !suppress) break;
            if (!suppress) { if (out) out[n] = 0; args += 4; assigned++; }
            continue; }
        /* numeric */
        {
            int ch; do { ch = sc_get(c); } while (ch != EOF && isspace(ch));
            if (ch == EOF) break;
            char tok[128]; int n = 0;
            if (conv == 'i' || conv == 'd' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o' || conv == 'p') {
                if (ch == '-' || ch == '+') { if (n < 127) tok[n++] = (char)ch; ch = sc_get(c); }
                if ((conv == 'x' || conv == 'X' || conv == 'i' || conv == 'p') && ch == '0') {
                    if (n < 127) tok[n++] = (char)ch; ch = sc_get(c);
                    if (ch == 'x' || ch == 'X') { if (n < 127) tok[n++] = (char)ch; ch = sc_get(c); }
                    else sc_unget(c, ch), ch = sc_get(c);
                }
                while (ch != EOF && (width == 0 || n < width) && n < 127 &&
                       (isalnum(ch) || (conv == 'x' || conv == 'X' || conv == 'i' || conv == 'p' ? (ch == 'x' || ch == 'X') : 0))) {
                    tok[n++] = (char)ch; ch = sc_get(c);
                }
                sc_unget(c, ch); tok[n] = 0;
                if (n == 0) break;
                long long v; int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : conv == 'i' ? 0 : 10;
                v = strtoll(tok, NULL, base);
                if (!suppress) {
                    if (lng) { uint32_t dst = MEM32(args); MEM32(dst) = (uint32_t)v; MEM32(dst + 4) = (uint32_t)((unsigned long long)v >> 32); args += 8; }
                    else if (conv == 'p') { MEM32(MEM32(args)) = (uint32_t)v; args += 4; }
                    else { MEM32(MEM32(args)) = (uint32_t)v; args += 4; }
                    assigned++;
                }
                continue;
            }
            /* float */
            if (ch == '-' || ch == '+') { if (n < 127) tok[n++] = (char)ch; ch = sc_get(c); }
            while (ch != EOF && (width == 0 || n < width) && n < 127 && (isdigit(ch) || ch == '.' || ch == 'e' || ch == 'E' || ch == '+' || ch == '-')) {
                if ((ch == '+' || ch == '-') && n && tok[n-1] != 'e' && tok[n-1] != 'E') break;
                tok[n++] = (char)ch; ch = sc_get(c);
            }
            sc_unget(c, ch); tok[n] = 0;
            if (n == 0) break;
            double d = strtod(tok, NULL);
            if (!suppress) { if (lng) { memcpy(G(MEM32(args)), &d, 8); } else { float f = (float)d; memcpy(G(MEM32(args)), &f, 4); } args += 4; assigned++; }
            continue;
        }
    }
    g_scan_assigned = assigned;
    return assigned;
}

static void m_sscanf(void) {
    const char *s = G(A32(0)); const char *fmt = G(A32(1));
    scan_src c = { s, 0, NULL };
    if (!s || !fmt) CRET(-1);
    int r = do_scanf(&c, fmt, g_esp + 12);
    CRET(r == 0 && s[0] == 0 ? -1 : r);
}
static void m_fscanf(void) {
    mstream *s = st_of(A32(0)); const char *fmt = G(A32(1));
    if (!s || !s->f || !fmt) CRET(-1);
    scan_src c = { NULL, 0, s->f };
    int r = do_scanf(&c, fmt, g_esp + 12);
    if (getenv("I76_SCAN_TRACE")) {
        char esc[4][32]; int k = 0;
        for (const char *q = fmt; *q && k < 4; q++) {
            int n = 0;
            if (*q == '\n') { esc[k][n++] = '\\'; esc[k][n++] = 'n'; }
            else if (*q == '\r') { esc[k][n++] = '\\'; esc[k][n++] = 'r'; }
            else if (*q == '\t') { esc[k][n++] = '\\'; esc[k][n++] = 't'; }
            else esc[k][n++] = *q;
            esc[k][n] = 0; k++;
        }
        fprintf(stderr, "[fscanf] esp=%08X fmt=\"%s%s%s%s\" -> %d (tell %ld) [arg0ptr=%08X]\n", g_esp, esc[0], k > 1 ? esc[1] : "", k > 2 ? esc[2] : "", k > 3 ? esc[3] : "", r, ftell(s->f), r > 0 ? MEM32(g_esp + 12) : 0u);
    }
    CRET(r);
}

/* ---- conversions ---------------------------------------------------------- */
static void m_atoi(void) { CRET(atoi(G(A32(0)))); }
static void m_atol(void) { CRET((uint32_t)atol(G(A32(0)))); }
/* MSVCRT rand(): 15-bit results (RAND_MAX 0x7FFF) from the LCG below. Games
 * scale rand() by 1/32767, so the libc (31-bit) sequence breaks their ranges. */
static uint32_t g_rand_state = 1;
static void m_rand(void) {
    g_rand_state = g_rand_state * 214013u + 2531011u;
    CRET((g_rand_state >> 16) & 0x7FFFu);
}
static void m_srand(void){ g_rand_state = A32(0); CRETV(); }
static int32_t qs_cmpv(uint32_t base, uint32_t sz, uint32_t cmp, uint32_t i, uint32_t j) {
    uint32_t a[2]; a[0] = base + i * sz; a[1] = base + j * sz;
    return (int32_t)hle_call_guest(cmp, 2, a);
}
static void qs_swapv(uint8_t *b, uint32_t sz, uint32_t i, uint32_t j) {
    if (i == j) return;
    uint8_t *p = b + (size_t)i * sz, *q = b + (size_t)j * sz;
    for (uint32_t k = 0; k < sz; k++) { uint8_t t = p[k]; p[k] = q[k]; q[k] = t; }
}
static void m_qsort(void) {
    uint32_t base = A32(0), n = A32(1), sz = A32(2), cmp = A32(3);
    uint8_t *b = hle_ptr(base);
    if (n < 2 || !sz || !cmp) CRETV();
    /* iterative quicksort (Lomuto, median-of-three) with the guest comparator */
    struct { uint32_t lo, hi; } st[64];
    int sp = 0;
    st[sp].lo = 0; st[sp].hi = n - 1; sp++;
    while (sp > 0) {
        uint32_t lo = st[--sp].lo, hi = st[sp].hi;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (qs_cmpv(base, sz, cmp, lo, mid) > 0) qs_swapv(b, sz, lo, mid);
            if (qs_cmpv(base, sz, cmp, lo, hi) > 0) qs_swapv(b, sz, lo, hi);
            if (qs_cmpv(base, sz, cmp, mid, hi) > 0) qs_swapv(b, sz, mid, hi);
            qs_swapv(b, sz, mid, hi);          /* median as pivot, at hi */
            uint32_t i = lo;
            for (uint32_t j = lo; j < hi; j++)
                if (qs_cmpv(base, sz, cmp, j, hi) < 0) { qs_swapv(b, sz, i, j); i++; }
            qs_swapv(b, sz, i, hi);
            if (i - lo < hi - i) {
                if (i > lo + 1) { st[sp].lo = lo; st[sp].hi = i - 1; sp++; }
                lo = i + 1;
            } else {
                if (i + 1 < hi) { st[sp].lo = i + 1; st[sp].hi = hi; sp++; }
                if (i == 0) break;
                hi = i - 1;
            }
        }
    }
    CRETV();
}
static void m_bsearch(void) {
    uint32_t key = A32(0), base = A32(1), n = A32(2), sz = A32(3), cmp = A32(4);
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, elem = base + mid * sz;
        int32_t r = (int32_t)hle_call_guest(cmp, 2, (uint32_t[]){ key, elem });
        if (r == 0) CRET(elem);
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    CRET(0);
}
static void m_div(void) {
    int32_t a = (int32_t)A32(0), b = (int32_t)A32(1);
    int32_t q = a / b, r = a % b;
    g_edx = (uint32_t)r;
    CRET(q);
}
/* floor(double) is cdecl: the argument is a qword on the guest stack and the
 * result comes back on the x87 stack (the caller then calls _ftol). _isnan
 * likewise takes its double on the stack and returns an int in eax. */
static void m_floor(void) {
    double x;
    memcpy(&x, (const void *)ADDR(g_esp + 4), sizeof x);
    fp_push_ring(floor(x), 0);
    CRETV();
}
static void m_isnan(void) {
    double x;
    memcpy(&x, (const void *)ADDR(g_esp + 4), sizeof x);
    CRET(isnan(x) ? 1 : 0);
}
/* the _CI* functions: arguments on the FP stack, result in st(0) */
static void m_CIacos(void)  { double x = g_stp[0]; fp_pop_ring(); fp_push_ring(acos(x), 0); CRETV(); }
static void m_CIasin(void)  { double x = g_stp[0]; fp_pop_ring(); fp_push_ring(asin(x), 0); CRETV(); }
static void m_CIatan2(void) { double x = g_stp[0], y = g_stp[1]; fp_pop_ring(); fp_pop_ring(); fp_push_ring(atan2(y, x), 0); CRETV(); }
static void m_CIfmod(void)  { double x = g_stp[0], y = g_stp[1]; fp_pop_ring(); fp_pop_ring(); fp_push_ring(fmod(y, x), 0); CRETV(); }
static void m_CIpow(void)   { double y = g_stp[0], x = g_stp[1]; fp_pop_ring(); fp_pop_ring(); fp_push_ring(pow(x, y), 0); CRETV(); }
static void m_ftol(void) {
    double v = g_stp[0];
    int64_t r = (int64_t)v;
    fp_pop_ring();
    g_edx = (uint32_t)((uint64_t)r >> 32);
    CRET((uint32_t)r);
}

/* ---- time ----------------------------------------------------------------- */
static void m_time(void) {
    time_t t = time(NULL);
    if (A32(0)) *(time_t *)hle_ptr(A32(0)) = t;
    CRET((uint32_t)t);
}
static void m_clock(void) { CRET((uint32_t)(clock() * 1000 / CLOCKS_PER_SEC)); }
static void m_difftime(void) {
    CRET((uint32_t)(int32_t)difftime((time_t)(int32_t)A32(0), (time_t)(int32_t)A32(1)));
}

/* ---- CRT start-up and exit ------------------------------------------------ */
/* Split a Windows command line the way the MSVC CRT does: whitespace
 * separates arguments, double quotes group, and backslashes before a quote
 * follow the backslash/quote rules. */
static int split_cmdline(const char *cmd, char ***out) {
    size_t cap = 16, n = 0;
    char **v = (char **)malloc(cap * sizeof *v);
    if (!v) return 0;
    const char *p = cmd ? cmd : "";
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        size_t blen = 0, bcap = 64;
        char *b = (char *)malloc(bcap);
        if (!b) break;
        int in_quote = 0;
        while (*p) {
            if (!in_quote && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) break;
            if (*p == '\\') {
                const char *q = p;
                while (*q == '\\') q++;
                size_t bs = (size_t)(q - p);
                if (*q == '"') {
                    while (bs >= 2) {
                        if (blen + 1 >= bcap) { bcap *= 2; b = (char *)realloc(b, bcap); }
                        b[blen++] = '\\'; bs -= 2;
                    }
                    if (bs) { in_quote = !in_quote; q++; bs = 0; }
                    else { p = q; continue; }
                    p = q;
                    continue;
                }
                while (bs--) {
                    if (blen + 1 >= bcap) { bcap *= 2; b = (char *)realloc(b, bcap); }
                    b[blen++] = '\\';
                }
                p = q;
                continue;
            }
            if (*p == '"') {
                if (in_quote && p[1] == '"') {
                    if (blen + 1 >= bcap) { bcap *= 2; b = (char *)realloc(b, bcap); }
                    b[blen++] = '"'; p += 2; continue;
                }
                in_quote = !in_quote; p++; continue;
            }
            if (blen + 1 >= bcap) { bcap *= 2; b = (char *)realloc(b, bcap); }
            b[blen++] = *p++;
        }
        if (blen + 1 >= bcap) { bcap *= 2; b = (char *)realloc(b, bcap); }
        b[blen++] = 0;
        if (n + 2 > cap) { cap *= 2; v = (char **)realloc(v, cap * sizeof *v); }
        v[n++] = b;
    }
    if (n == 0) {
        v[n++] = strdup("I76.EXE");
    }
    *out = v;
    return (int)n;
}
static void m_getmainargs(void) {
    /* (int *argc, char ***argv, char ***env, int doWildCard, _startupinfo *si) */
    uint32_t pargc = A32(0), pargv = A32(1), penv = A32(2);
    char **args = NULL;
    int argc = split_cmdline(G(d_cmdline_va), &args);
    if (argc <= 0) argc = 1;
    uint32_t vec = hle_va(hle_alloc((uint32_t)(argc + 1) * 4u));
    for (int i = 0; i < argc; i++) {
        MEM32(vec + (uint32_t)i * 4u) = hle_guest_strdup(args[i]);
        free(args[i]);
    }
    free(args);
    MEM32(vec + (uint32_t)argc * 4u) = 0;
    if (pargc) MEM32(pargc) = (uint32_t)argc;
    if (pargv) MEM32(pargv) = vec;
    if (penv) { uint32_t env = hle_va(hle_alloc(8)); MEM32(env) = 0; MEM32(env + 4) = 0; MEM32(penv) = env; }
    CRET(0);
}
static void m_initterm(void) {
    uint32_t a = A32(0), b = A32(1);
    for (uint32_t p = a; p + 4 <= b; p += 4) {
        uint32_t fn = MEM32(p);
        if (fn) hle_call_guest(fn, 0, NULL);
    }
    CRETV();
}
static void m_acmdln_ptr(void) { CRET(d_cmdline_va); }
static void m_p_fmode(void) { static uint32_t v; if (!v) v = hle_va(hle_alloc(4)); CRET(v); }
static void m_p_commode(void) { static uint32_t v; if (!v) v = hle_va(hle_alloc(4)); CRET(v); }
static void m_errno(void) { CRET(d_errno_va); }
static void m_noop_v(void) { CRETV(); }
static void m_ret0(void) { CRET(0); }
static void m_ret1(void) { CRET(1); }
static void m_setlocale(void) { CRET(hle_guest_strdup("C")); }
static void m_controlfp(void) { CRET(0); }
static void m_assert(void) {
    fprintf(stderr, "[msvcrt] _assert: %s (%s:%u)\n", G(A32(0)) ? G(A32(0)) : "?", G(A32(1)) ? G(A32(1)) : "?", A32(2));
    CRETV();
}
static void m_exit(void) { hle_exit((int)A32(0)); CRETV(); }
static void m_abort(void) { fprintf(stderr, "[msvcrt] abort()\n"); hle_exit(3); CRETV(); }
static void m_putch(void) { int c = (int32_t)A32(0); putchar(c); CRET(c); }

/* ---- low-level file I/O --------------------------------------------------- */
static int g_fd_flags(int flags) {
    int f = 0;
    if ((flags & 3) == 0) f |= O_RDONLY;
    else if ((flags & 3) == 1) f |= O_WRONLY;
    else f |= O_RDWR;
    if (flags & 0x0100) f |= O_CREAT;
    if (flags & 0x0200) f |= O_TRUNC;
    if (flags & 0x0008) f |= O_APPEND;
    return f;
}
static void m_open(void) {
    const char *g = G(A32(0)); int flags = (int)A32(1), pmode = (int)A32(2);
    char hp[1024];
    if (!hpath(g, hp, sizeof hp, (flags & 0x0100) != 0)) CRET(0xFFFFFFFFu);
    int fd = open(hp, g_fd_flags(flags), pmode);
    if (fd < 0) { MEM32(d_errno_va) = errno; CRET(0xFFFFFFFFu); }
    CRET(fd);
}
static void m_close(void) { CRET(close((int)A32(0))); }
static void m_read(void)  { CRET((int32_t)read((int)A32(0), hle_ptr(A32(1)), A32(2))); }
static void m_write(void) { CRET((int32_t)write((int)A32(0), hle_ptr(A32(1)), A32(2))); }
static void m_lseek(void) { CRET((int32_t)lseek((int)A32(0), (int32_t)A32(1), (int)A32(2))); }
static void m_access(void) {
    char hp[1024]; const char *g = G(A32(0));
    if (!g || !hpath(g, hp, sizeof hp, 0)) CRET(0xFFFFFFFFu);
    CRET(access(hp, A32(1)) == 0 ? 0u : 0xFFFFFFFFu);
}
static void m_unlink(void) {
    char hp[1024]; const char *g = G(A32(0));
    if (!g || !hpath(g, hp, sizeof hp, 0)) CRET(0xFFFFFFFFu);
    CRET(unlink(hp) == 0 ? 0u : 0xFFFFFFFFu);
}
static void m_mkdir(void) {
    char hp[1024]; const char *g = G(A32(0));
    if (!g) CRET(0xFFFFFFFFu);
    hle_host_path_for_write(g, hp, sizeof hp, 0);
    CRET(mkdir(hp, 0755) == 0 ? 0u : 0xFFFFFFFFu);
}
/* MSVC 6 32-bit struct _stat, 36 bytes: dev, ino, mode, nlink, uid, gid, rdev, size, atime, mtime, ctime */
static void m_stat(void) {
    char hp[1024]; const char *g = G(A32(0)); uint32_t out = A32(1);
    if (!g || !out || !hpath(g, hp, sizeof hp, 0)) CRET(0xFFFFFFFFu);
    struct stat st;
    if (stat(hp, &st) != 0) CRET(0xFFFFFFFFu);
    memset(hle_ptr(out), 0, 36);
    uint32_t mode = 0;
    if (S_ISDIR(st.st_mode)) mode |= 0x0010; else mode |= 0x8000;
    mode |= (S_ISDIR(st.st_mode) ? 0 : 0100);
    MEM32(out + 0) = 0;                      /* st_dev */
    MEM16(out + 4) = 0;                      /* st_ino */
    MEM16(out + 6) = (uint16_t)mode;         /* st_mode */
    MEM16(out + 8) = (uint16_t)st.st_nlink;
    MEM16(out + 10) = 0; MEM16(out + 12) = 0;
    MEM32(out + 16) = 0;                     /* st_rdev */
    MEM32(out + 20) = (uint32_t)st.st_size;
    MEM32(out + 24) = (uint32_t)st.st_atime;
    MEM32(out + 28) = (uint32_t)st.st_mtime;
    MEM32(out + 32) = (uint32_t)st.st_ctime;
    CRET(0);
}

/* ---- _findfirst / _findnext: ANSI find data of MSVC 6 (44 bytes) ---------- */
#define NFIND 32
static struct { DIR *d; char dir[1024]; int used; } g_find[NFIND];
typedef struct { long handle; unsigned attrib; long time_create, time_access, time_write; long size; char name[260]; } finddata_t;
static void m_findfirst(void) {
    const char *pat = G(A32(0)); uint32_t out = A32(1);
    if (!pat || !out) CRET(-1);
    char hp[1024];
    if (!hle_host_path(pat, hp, sizeof hp)) CRET(-1);
    struct stat st; if (stat(hp, &st) != 0) CRET(-1);
    memset(hle_ptr(out), 0, sizeof(finddata_t));
    const char *bn = strrchr(hp, '/'); bn = bn ? bn + 1 : hp;
    strncpy((char *)hle_ptr(out) + 20, bn, 259);
    MEM32(out + 4) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
    MEM32(out + 16) = (uint32_t)st.st_size;
    MEM32(out + 12) = (uint32_t)st.st_mtime;
    CRET(1);
}
static void m_findnext(void)  { CRET(-1); }
static void m_findclose(void) { CRET(0); }

static void m_splitpath(void) {
    const char *p = G(A32(0));
    char *drv = G(A32(1)), *dir = G(A32(2)), *fn = G(A32(3)), *ext = G(A32(4));
    if (drv) drv[0] = 0;
    if (dir) dir[0] = 0;
    if (fn) fn[0] = 0;
    if (ext) ext[0] = 0;
    if (!p) CRETV();
    const char *q = p;
    if (q[0] && q[1] == ':') { if (drv) { drv[0] = q[0]; drv[1] = ':'; drv[2] = 0; } q += 2; }
    const char *last = NULL;
    for (const char *s = q; *s; s++) if (*s == '/' || *s == '\\') last = s;
    if (last) { size_t n = (size_t)(last - q) + 1; if (dir) { memcpy(dir, q, n); dir[n] = 0; } q = last + 1; }
    const char *dot = strrchr(q, '.');
    if (dot) { if (fn) { size_t n = (size_t)(dot - q); memcpy(fn, q, n); fn[n] = 0; } if (ext) strcpy(ext, dot); }
    else if (fn) strcpy(fn, q);
    CRETV();
}

/* ---- shim table ----------------------------------------------------------- */
const win32hle_shim i76_msvcrt_shims[] = {
    { "malloc", m_malloc }, { "calloc", m_calloc }, { "realloc", m_realloc }, { "free", m_free },
    { "_msize", m_msize },
    { "??2@YAPAXI@Z", m_new }, { "??3@YAXPAX@Z", m_delete },
    { "_isctype", m_isctype }, { "tolower", m_tolower }, { "toupper", m_toupper }, { "isspace", m_isspace },
    { "strchr", m_strchr }, { "strrchr", m_strrchr }, { "strstr", m_strstr }, { "strpbrk", m_strpbrk },
    { "strtok", m_strtok }, { "strncpy", m_strncpy }, { "memmove", m_memmove }, { "strncmp", m_strncmp },
    { "_stricmp", m_stricmp }, { "_strnicmp", m_strnicmp }, { "_strlwr", m_strlwr }, { "_itoa", m_itoa },
    { "_ismbcalnum", m_ismbcalnum }, { "_ismbcpunct", m_ismbcpunct }, { "_ismbcspace", m_ismbcspace },
    { "_mbsicmp", m_mbsicmp }, { "_mbsnbicmp", m_mbsnbicmp }, { "_mbsnbcpy", m_mbsnbcpy },
    { "_mbsnbcat", m_mbsnbcat },
    { "fopen", m_fopen }, { "fclose", m_fclose }, { "fflush", m_fflush }, { "fgetc", m_fgetc }, { "getc", m_getc },
    { "ungetc", m_ungetc }, { "fputc", m_fputc }, { "fputs", m_fputs }, { "fgets", m_fgets }, { "fread", m_fread },
    { "fwrite", m_fwrite }, { "fseek", m_fseek }, { "ftell", m_ftell }, { "setvbuf", m_setvbuf },
    { "sprintf", m_sprintf }, { "_vsnprintf", m_vsnprintf }, { "fprintf", m_fprintf },
    { "sscanf", m_sscanf }, { "fscanf", m_fscanf },
    { "atoi", m_atoi }, { "atol", m_atol }, { "rand", m_rand }, { "srand", m_srand },
    { "qsort", m_qsort }, { "bsearch", m_bsearch }, { "div", m_div },
    { "floor", m_floor }, { "_isnan", m_isnan },
    { "_CIacos", m_CIacos }, { "_CIasin", m_CIasin }, { "_CIatan2", m_CIatan2 }, { "_CIfmod", m_CIfmod },
    { "_CIpow", m_CIpow }, { "_ftol", m_ftol },
    { "time", m_time }, { "clock", m_clock }, { "difftime", m_difftime },
    { "__getmainargs", m_getmainargs }, { "_initterm", m_initterm }, { "__set_app_type", m_noop_v },
    { "__setusermatherr", m_noop_v }, { "_adjust_fdiv", m_noop_v }, { "_controlfp", m_controlfp },
    { "_acmdln", m_acmdln_ptr }, { "__p__fmode", m_p_fmode }, { "__p__commode", m_p_commode },
    { "_errno", m_errno }, { "setlocale", m_setlocale }, { "_assert", m_assert },
    { "exit", m_exit }, { "_exit", m_exit }, { "abort", m_abort }, { "_putch", m_putch },
    { "_open", m_open }, { "_close", m_close }, { "_read", m_read }, { "_lseek", m_lseek },
    { "_access", m_access }, { "_unlink", m_unlink }, { "_mkdir", m_mkdir }, { "_stat", m_stat },
    { "_findfirst", m_findfirst }, { "_findnext", m_findnext }, { "_findclose", m_findclose },
    { "_splitpath", m_splitpath },
    { "__CxxFrameHandler", m_ret1 }, { "_except_handler3", m_ret1 }, { "_XcptFilter", m_ret0 },
    { NULL, NULL }
};
