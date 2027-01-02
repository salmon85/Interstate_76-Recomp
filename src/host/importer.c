/*
 * importer.c - built-in game data importer for the Interstate '76 recomp.
 *
 * Two source layouts are supported:
 *   - the three retail CD images:
 *       I76_CD1.ISO (ISO9660),
 *       I76_CD2.BIN + I76_CD2.CUE (MODE1/2352 track 1 + CDDA 2..17),
 *       Nitro_Pack_for_Interstate76.bin + .cue (MODE1/2352 UPGRADE + CDDA);
 *   - the two GOG Inno Setup installers (setup_interstate76_2.1.0.17.exe and
 *     setup_interstate76_nitro_pack_2.1.0.17.exe), parsed in-process for
 *     Inno Setup 5.5.0 (unicode) with LZMA1 header blocks and LZMA2 chunks.
 *
 * CDDA audio tracks are encoded to MP3 with the bundled shine encoder.
 * Imported files go to <config root>/game: ~/.config/i76-recomp/game on
 * Linux (honouring XDG_CONFIG_HOME) and %APPDATA%/i76-recomp/game on Windows.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

#include "importer.h"
#include "LzmaDec.h"
#include "Lzma2Dec.h"
#include "shine.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ---- small portability helpers ------------------------------------------- */

static int i76_fseek64(FILE *f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (__int64)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

static uint64_t i76_filesize(FILE *f) {
#ifdef _WIN32
    __int64 cur = _ftelli64(f);
    _fseeki64(f, 0, SEEK_END);
    __int64 end = _ftelli64(f);
    _fseeki64(f, cur, SEEK_SET);
    return end > 0 ? (uint64_t)end : 0;
#else
    off_t cur = ftello(f);
    fseeko(f, 0, SEEK_END);
    off_t end = ftello(f);
    fseeko(f, cur, SEEK_SET);
    return end > 0 ? (uint64_t)end : 0;
#endif
}

static int path_is_dir(const char *p) {
    struct stat st;
    if (!p || !*p) return 0;
    if (stat(p, &st) != 0) return 0;
#ifdef S_ISDIR
    return S_ISDIR(st.st_mode) ? 1 : 0;
#else
    return (st.st_mode & S_IFMT) == S_IFDIR;
#endif
}

static int file_readable(const char *p) {
    FILE *f = p && *p ? fopen(p, "rb") : NULL;
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int i76_mkdir_one(const char *p) {
    if (path_is_dir(p)) return 0;
#ifdef _WIN32
    if (_mkdir(p) == 0) return 0;
#else
    if (mkdir(p, 0755) == 0) return 0;
#endif
    return path_is_dir(p) ? 0 : -1;
}

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t n = strlen(path);
    if (!n || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            if (i == 2 && tmp[1] == ':') continue;   /* drive letter */
            char save = tmp[i];
            tmp[i] = 0;
            if (*tmp && i76_mkdir_one(tmp) != 0) return -1;
            tmp[i] = save;
        }
    }
    return i76_mkdir_one(tmp);
}

static int ensure_parent_dir(const char *path) {
    char tmp[PATH_MAX];
    size_t n = strlen(path);
    if (!n || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    char *slash = NULL;
    for (size_t i = 0; i < n; i++)
        if (tmp[i] == '/' || tmp[i] == '\\') slash = tmp + i;
    if (!slash) return 0;
    *slash = 0;
    if (!slash[1] && slash == tmp + 2 && tmp[1] == ':') return 0;
    return mkdir_p(tmp);
}

static void path_dirname(const char *path, char *out, size_t n) {
    snprintf(out, n, "%s", path);
    char *slash = NULL;
    for (char *p = out; *p; p++) if (*p == '/' || *p == '\\') slash = p;
    if (!slash) { snprintf(out, n, "."); return; }
    if (slash == out) slash[1] = 0;
    else *slash = 0;
}

static void trim_line(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') { memmove(s, s + 1, n - 2); s[n - 2] = 0; }
}

typedef struct {
    char **names;
    int n;
} dir_list_t;

static void dir_list_free(dir_list_t *l) {
    for (int i = 0; i < l->n; i++) free(l->names[i]);
    free(l->names);
    l->names = NULL;
    l->n = 0;
}

static int dir_list(const char *dir, dir_list_t *out) {
    out->names = NULL;
    out->n = 0;
    int cap = 0;
#ifdef _WIN32
    char pat[PATH_MAX];
    snprintf(pat, sizeof pat, "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (out->n == cap) {
            cap = cap ? cap * 2 : 64;
            out->names = (char **)realloc(out->names, (size_t)cap * sizeof *out->names);
            if (!out->names) { FindClose(h); return -1; }
        }
        out->names[out->n++] = strdup(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (out->n == cap) {
            cap = cap ? cap * 2 : 64;
            out->names = (char **)realloc(out->names, (size_t)cap * sizeof *out->names);
            if (!out->names) { closedir(d); return -1; }
        }
        out->names[out->n++] = strdup(e->d_name);
    }
    closedir(d);
#endif
    return 0;
}

static int join_path(char *out, size_t n, const char *a, const char *b) {
    int r;
    if (!a || !*a) r = snprintf(out, n, "%s", b);
    else if (b && *b) r = snprintf(out, n, "%s/%s", a, b);
    else r = snprintf(out, n, "%s", a);
    return r > 0 && (size_t)r < n;
}

static int find_in_dir_ci(const char *dir, const char *want, char *out, size_t n, int *is_dir) {
    dir_list_t l;
    if (dir_list(dir, &l) != 0) return 0;
    int found = 0;
    for (int i = 0; i < l.n && !found; i++) {
        if (strcasecmp(l.names[i], want) == 0) {
            join_path(out, n, dir, l.names[i]);
            if (is_dir) {
                struct stat st;
                *is_dir = 0;
                if (stat(out, &st) == 0)
#ifdef S_ISDIR
                    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
#else
                    *is_dir = (st.st_mode & S_IFMT) == S_IFDIR;
#endif
            }
            found = 1;
        }
    }
    dir_list_free(&l);
    return found;
}

/* If the parent directory already has an entry differing only in case, return
 * that existing path so a later overlay overwrites it instead of creating a
 * second case-variant file (which breaks Linux and confuses the loader). */
static void use_case_existing_path(char *path, size_t n) {
    char dir[PATH_MAX], base[PATH_MAX];
    path_dirname(path, dir, sizeof dir);
    const char *bn = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') bn = p + 1;
    snprintf(base, sizeof base, "%s", bn);
    char actual[PATH_MAX];
    if (find_in_dir_ci(dir, base, actual, sizeof actual, NULL))
        snprintf(path, n, "%s", actual);
}

static int ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (b > a) return 0;
    return strcasecmp(s + a - b, suf) == 0;
}

static int contains_ci(const char *s, const char *sub) {
    size_t n = strlen(sub);
    for (const char *p = s; *p; p++)
        if (strncasecmp(p, sub, n) == 0) return 1;
    return 0;
}

/* ---- config root --------------------------------------------------------- */

int i76_config_root(char *out, size_t n) {
#ifdef _WIN32
    const char *base = getenv("APPDATA");
    if (!base || !*base) base = getenv("USERPROFILE");
    if (!base || !*base) base = ".";
    return snprintf(out, n, "%s/i76-recomp", base) > 0 ? 0 : -1;
#else
    const char *base = getenv("XDG_CONFIG_HOME");
    if (!base || !*base) {
        const char *home = getenv("HOME");
        if (!home || !*home) home = ".";
        return snprintf(out, n, "%s/.config/i76-recomp", home) > 0 ? 0 : -1;
    }
    return snprintf(out, n, "%s/i76-recomp", base) > 0 ? 0 : -1;
#endif
}

static int exe_dir(char *out, size_t n) {
#ifdef _WIN32
    char buf[PATH_MAX];
    DWORD r = GetModuleFileNameA(NULL, buf, sizeof buf);
    if (!r || r >= sizeof buf) return -1;
    path_dirname(buf, out, n);
    return 0;
#else
    char buf[PATH_MAX];
    ssize_t r = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (r <= 0) { snprintf(out, n, "."); return 0; }
    buf[r] = 0;
    path_dirname(buf, out, n);
    return 0;
#endif
}

/* ---- required game data check -------------------------------------------- */

int i76_game_data_ok(const char *dir) {
    if (!path_is_dir(dir)) return 0;
    static const char *const files[] = {
        "I76.EXE", "I76SHELL.DLL", "STRLKUP.DLL", "ZDX5DRAW.DLL", "ZGLIDE.DLL",
        "I76.ZFS", "I76.ZIX"
    };
    char full[PATH_MAX];
    for (size_t i = 0; i < sizeof files / sizeof *files; i++)
        if (!find_in_dir_ci(dir, files[i], full, sizeof full, NULL)) return 0;
    int have_m8 = find_in_dir_ci(dir, "MISS8", full, sizeof full, NULL) ||
                  find_in_dir_ci(dir, "MISSIONS", full, sizeof full, NULL);
    int have_m16 = find_in_dir_ci(dir, "MISS16", full, sizeof full, NULL) ||
                   find_in_dir_ci(dir, "MISSIONS", full, sizeof full, NULL);
    int have_mov = find_in_dir_ci(dir, "CUTSCENE", full, sizeof full, NULL) ||
                   find_in_dir_ci(dir, "smk", full, sizeof full, NULL);
    return have_m8 && have_m16 && have_mov;
}

/* ---- source detection ---------------------------------------------------- */

typedef struct {
    char cd1[PATH_MAX];
    char cd2_bin[PATH_MAX], cd2_cue[PATH_MAX];
    char nitro_bin[PATH_MAX], nitro_cue[PATH_MAX];
    char gog_base[PATH_MAX], gog_nitro[PATH_MAX];
} sources_t;

static int disc_complete(const sources_t *s) {
    return s->cd1[0] && s->cd2_bin[0] && s->cd2_cue[0] && s->nitro_bin[0] && s->nitro_cue[0];
}
static int gog_complete(const sources_t *s) {
    return s->gog_base[0] && s->gog_nitro[0];
}

static void set_if_empty(char *slot, size_t n, const char *dir, const char *name) {
    if (slot[0]) return;
    join_path(slot, n, dir, name);
}

static void scan_source_dir(const char *dir, sources_t *s) {
    dir_list_t l;
    if (dir_list(dir, &l) != 0) return;
    for (int i = 0; i < l.n; i++) {
        const char *name = l.names[i];
        if (strcasecmp(name, "I76_CD1.ISO") == 0)
            set_if_empty(s->cd1, sizeof s->cd1, dir, name);
        else if (strcasecmp(name, "I76_CD2.BIN") == 0)
            set_if_empty(s->cd2_bin, sizeof s->cd2_bin, dir, name);
        else if (strcasecmp(name, "I76_CD2.CUE") == 0)
            set_if_empty(s->cd2_cue, sizeof s->cd2_cue, dir, name);
        else if (strcasecmp(name, "Nitro_Pack_for_Interstate76.bin") == 0)
            set_if_empty(s->nitro_bin, sizeof s->nitro_bin, dir, name);
        else if (strcasecmp(name, "Nitro_Pack_for_Interstate76.cue") == 0)
            set_if_empty(s->nitro_cue, sizeof s->nitro_cue, dir, name);
        else if (strcasecmp(name, "setup_interstate76_2.1.0.17.exe") == 0)
            set_if_empty(s->gog_base, sizeof s->gog_base, dir, name);
        else if (strcasecmp(name, "setup_interstate76_nitro_pack_2.1.0.17.exe") == 0)
            set_if_empty(s->gog_nitro, sizeof s->gog_nitro, dir, name);
    }
    /* Looser matching for other file names / versions. */
    for (int i = 0; i < l.n; i++) {
        const char *name = l.names[i];
        if (!s->cd1[0] && contains_ci(name, "i76_cd1") && ends_with_ci(name, ".iso"))
            set_if_empty(s->cd1, sizeof s->cd1, dir, name);
        if (!s->cd2_bin[0] && contains_ci(name, "i76_cd2") && ends_with_ci(name, ".bin"))
            set_if_empty(s->cd2_bin, sizeof s->cd2_bin, dir, name);
        if (!s->cd2_cue[0] && contains_ci(name, "i76_cd2") && ends_with_ci(name, ".cue"))
            set_if_empty(s->cd2_cue, sizeof s->cd2_cue, dir, name);
        if (!s->nitro_bin[0] && contains_ci(name, "nitro_pack") && ends_with_ci(name, ".bin"))
            set_if_empty(s->nitro_bin, sizeof s->nitro_bin, dir, name);
        if (!s->nitro_cue[0] && contains_ci(name, "nitro_pack") && ends_with_ci(name, ".cue"))
            set_if_empty(s->nitro_cue, sizeof s->nitro_cue, dir, name);
        if (!s->gog_nitro[0] && contains_ci(name, "setup_interstate76") &&
            contains_ci(name, "nitro") && ends_with_ci(name, ".exe"))
            set_if_empty(s->gog_nitro, sizeof s->gog_nitro, dir, name);
        if (!s->gog_base[0] && contains_ci(name, "setup_interstate76") &&
            !contains_ci(name, "nitro_pack") && ends_with_ci(name, ".exe"))
            set_if_empty(s->gog_base, sizeof s->gog_base, dir, name);
    }
    dir_list_free(&l);
}

static void scan_file_candidate(const char *path, sources_t *s) {
    char dir[PATH_MAX], base[PATH_MAX];
    path_dirname(path, dir, sizeof dir);
    const char *bn = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') bn = p + 1;
    snprintf(base, sizeof base, "%s", bn);
    char stem[PATH_MAX];
    snprintf(stem, sizeof stem, "%s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    if (strcasecmp(base, "I76_CD1.ISO") == 0 || (contains_ci(base, "i76_cd1") && ends_with_ci(base, ".iso"))) {
        if (!s->cd1[0]) snprintf(s->cd1, sizeof s->cd1, "%s", path);
    } else if (strcasecmp(base, "setup_interstate76_2.1.0.17.exe") == 0 ||
               (contains_ci(base, "setup_interstate76") && !contains_ci(base, "nitro"))) {
        if (!s->gog_base[0]) snprintf(s->gog_base, sizeof s->gog_base, "%s", path);
    } else if (contains_ci(base, "setup_interstate76") && contains_ci(base, "nitro")) {
        if (!s->gog_nitro[0]) snprintf(s->gog_nitro, sizeof s->gog_nitro, "%s", path);
    } else if (contains_ci(base, "nitro_pack") && ends_with_ci(base, ".cue")) {
        if (!s->nitro_cue[0]) snprintf(s->nitro_cue, sizeof s->nitro_cue, "%s", path);
        if (!s->nitro_bin[0]) {
            char b[PATH_MAX];
            snprintf(b, sizeof b, "%s.bin", stem);
            if (file_readable(b)) snprintf(s->nitro_bin, sizeof s->nitro_bin, "%s", b);
            else { snprintf(b, sizeof b, "%s.BIN", stem); if (file_readable(b)) snprintf(s->nitro_bin, sizeof s->nitro_bin, "%s", b); }
        }
    } else if (contains_ci(base, "nitro_pack") && ends_with_ci(base, ".bin")) {
        if (!s->nitro_bin[0]) snprintf(s->nitro_bin, sizeof s->nitro_bin, "%s", path);
        if (!s->nitro_cue[0]) {
            char b[PATH_MAX];
            snprintf(b, sizeof b, "%s.cue", stem);
            if (file_readable(b)) snprintf(s->nitro_cue, sizeof s->nitro_cue, "%s", b);
            else { snprintf(b, sizeof b, "%s.CUE", stem); if (file_readable(b)) snprintf(s->nitro_cue, sizeof s->nitro_cue, "%s", b); }
        }
    } else if (contains_ci(base, "i76_cd2") && ends_with_ci(base, ".cue")) {
        if (!s->cd2_cue[0]) snprintf(s->cd2_cue, sizeof s->cd2_cue, "%s", path);
        if (!s->cd2_bin[0]) {
            char b[PATH_MAX];
            snprintf(b, sizeof b, "%s.bin", stem);
            if (file_readable(b)) snprintf(s->cd2_bin, sizeof s->cd2_bin, "%s", b);
            else { snprintf(b, sizeof b, "%s.BIN", stem); if (file_readable(b)) snprintf(s->cd2_bin, sizeof s->cd2_bin, "%s", b); }
        }
    } else if (contains_ci(base, "i76_cd2") && ends_with_ci(base, ".bin")) {
        if (!s->cd2_bin[0]) snprintf(s->cd2_bin, sizeof s->cd2_bin, "%s", path);
        if (!s->cd2_cue[0]) {
            char b[PATH_MAX];
            snprintf(b, sizeof b, "%s.cue", stem);
            if (file_readable(b)) snprintf(s->cd2_cue, sizeof s->cd2_cue, "%s", b);
            else { snprintf(b, sizeof b, "%s.CUE", stem); if (file_readable(b)) snprintf(s->cd2_cue, sizeof s->cd2_cue, "%s", b); }
        }
    }
}

static void detect_sources(const char *source_dir, sources_t *s) {
    memset(s, 0, sizeof *s);
    char cwd[PATH_MAX], ed[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
    if (exe_dir(ed, sizeof ed) != 0) snprintf(ed, sizeof ed, ".");
    const char *dirs[12];
    int nd = 0;
    if (source_dir && *source_dir) {
        dirs[nd++] = source_dir;
        static char sc[PATH_MAX];
        if (join_path(sc, sizeof sc, source_dir, "Disc Images") && path_is_dir(sc))
            dirs[nd++] = sc;
        for (int i = 0; i < nd; i++) scan_source_dir(dirs[i], s);
        return;
    }
    dirs[nd++] = cwd;
    dirs[nd++] = ed;
    static char cand[8][PATH_MAX];
    int nc = 0;
    const char *bases[2] = { cwd, ed };
    const char *subs[4] = { "Disc Images", "disc images", "discs", "gog" };
    for (int b = 0; b < 2; b++)
        for (int k = 0; k < 4 && nc < 8; k++)
            if (join_path(cand[nc], sizeof cand[nc], bases[b], subs[k]) && path_is_dir(cand[nc]))
                dirs[nd++] = cand[nc++];
    for (int i = 0; i < nd; i++) scan_source_dir(dirs[i], s);
}

static void print_missing(const sources_t *s) {
    printf("[import] Game data sources needed (either complete disc set or both GOG installers):\n");
    printf("  discs: I76_CD1.ISO %s\n         I76_CD2.BIN %s  I76_CD2.CUE %s\n"
           "         Nitro_Pack_for_Interstate76.bin %s  .cue %s\n",
           s->cd1[0] ? "[found]" : "[missing]",
           s->cd2_bin[0] ? "[found]" : "[missing]", s->cd2_cue[0] ? "[found]" : "[missing]",
           s->nitro_bin[0] ? "[found]" : "[missing]", s->nitro_cue[0] ? "[found]" : "[missing]");
    printf("  GOG:   setup_interstate76_2.1.0.17.exe %s\n"
           "         setup_interstate76_nitro_pack_2.1.0.17.exe %s\n",
           s->gog_base[0] ? "[found]" : "[missing]",
           s->gog_nitro[0] ? "[found]" : "[missing]");
}

static int prompt_sources(sources_t *s, int interactive) {
    if (!interactive) return -1;
    for (;;) {
        if (disc_complete(s) || gog_complete(s)) return 0;
        print_missing(s);
        printf("[import] Enter the folder containing the missing source files, or a path to one of them\n"
               "         (leave blank to cancel): ");
        fflush(stdout);
        char line[PATH_MAX];
        if (!fgets(line, sizeof line, stdin)) return -1;
        trim_line(line);
        if (!*line) return -1;
        if (path_is_dir(line)) {
            scan_source_dir(line, s);
        } else if (file_readable(line)) {
            scan_file_candidate(line, s);
        } else {
            printf("[import] not found: %s\n", line);
        }
    }
}

/* ---- ISO9660 reader ------------------------------------------------------ */

typedef struct {
    FILE *f;
    int raw;                /* 1: MODE1/2352 sectors, 2048 data bytes at +16 */
    uint32_t sector_size;
    uint32_t data_off;
    uint32_t max_sectors;
} iso_src_t;

static int iso_open(iso_src_t *s, const char *path, int raw, uint32_t max_sectors) {
    memset(s, 0, sizeof *s);
    s->f = fopen(path, "rb");
    if (!s->f) return -1;
    s->raw = raw;
    s->sector_size = raw ? 2352 : 2048;
    s->data_off = raw ? 16 : 0;
    uint64_t sz = i76_filesize(s->f);
    uint64_t sectors = sz / s->sector_size;
    if (max_sectors && max_sectors < sectors) sectors = max_sectors;
    s->max_sectors = (uint32_t)sectors;
    uint8_t pvd[2048];
    if (i76_fseek64(s->f, (uint64_t)16 * s->sector_size + s->data_off) != 0 ||
        fread(pvd, 1, 2048, s->f) != 2048 || memcmp(pvd + 1, "CD001", 5) != 0) {
        fclose(s->f); s->f = NULL;
        return -1;
    }
    return 0;
}

static int iso_read_sectors(iso_src_t *s, uint32_t lba, uint32_t count, uint8_t *buf) {
    if (lba >= s->max_sectors) return -1;
    if (count > s->max_sectors - lba) count = s->max_sectors - lba;
    if (i76_fseek64(s->f, (uint64_t)lba * s->sector_size) != 0) return -1;
    if (!s->raw) {
        size_t want = (size_t)count * 2048u;
        return fread(buf, 1, want, s->f) == want ? 0 : -1;
    }
    uint8_t raw[2352 * 32];
    uint32_t done = 0;
    while (done < count) {
        uint32_t batch = count - done;
        if (batch > 32) batch = 32;
        size_t want = (size_t)batch * 2352u;
        if (fread(raw, 1, want, s->f) != want) return -1;
        for (uint32_t i = 0; i < batch; i++)
            memcpy(buf + (size_t)(done + i) * 2048u, raw + i * 2352u + 16, 2048);
        done += batch;
    }
    return 0;
}

static void iso_close(iso_src_t *s) {
    if (s->f) fclose(s->f);
    s->f = NULL;
}

/* Extract files from an ISO9660 image.
 * mode 0: all files except top-level DEMO/DIRECTX
 * mode 1: only CUTSCENE and MISSIONS (CD2 data track)
 * mode 2: only UPGRADE, stripping that prefix (Nitro disc)
 */
static int iso_extract(iso_src_t *s, const char *dest_root, int mode, const char *label) {
    uint8_t pvd[2048];
    if (iso_read_sectors(s, 16, 1, pvd) != 0) return -1;
    uint32_t root_lba = pvd[156 + 2] | (pvd[156 + 3] << 8) | (pvd[156 + 4] << 16) | ((uint32_t)pvd[156 + 5] << 24);
    uint32_t root_size = pvd[156 + 10] | (pvd[156 + 11] << 8) | (pvd[156 + 12] << 16) | ((uint32_t)pvd[156 + 13] << 24);
    int files_done = 0;
    uint64_t bytes_done = 0;

    typedef struct { const char *prefix; } walk_ctx_t;
    /* iterative recursion using explicit stack */
    struct frame { uint32_t lba, size; int depth; char prefix[1024]; };
    int cap = 32, sp = 0;
    struct frame *stack = (struct frame *)malloc((size_t)cap * sizeof *stack);
    if (!stack) return -1;
    stack[sp].lba = root_lba; stack[sp].size = root_size; stack[sp].depth = 0; stack[sp].prefix[0] = 0; sp++;
    while (sp > 0) {
        struct frame fr = stack[--sp];
        uint32_t nsec = (fr.size + 2047u) / 2048u;
        uint8_t *data = (uint8_t *)malloc((size_t)nsec * 2048u);
        if (!data || iso_read_sectors(s, fr.lba, nsec, data) != 0) { free(data); free(stack); return -1; }
        uint32_t pos = 0;
        while (pos + 34 <= nsec * 2048u) {
            uint8_t ln = data[pos];
            if (ln == 0) {
                pos = (pos / 2048u + 1u) * 2048u;
                continue;
            }
            if (pos + ln > nsec * 2048u || ln < 34) break;
            const uint8_t *rec = data + pos;
            uint32_t lba = rec[2] | (rec[3] << 8) | (rec[4] << 16) | ((uint32_t)rec[5] << 24);
            uint32_t sz = rec[10] | (rec[11] << 8) | (rec[12] << 16) | ((uint32_t)rec[13] << 24);
            uint8_t flags = rec[25];
            uint8_t nlen = rec[32];
            char name[256];
            name[0] = 0;
            if (nlen > 0 && nlen < sizeof name) {
                if (!(nlen == 1 && (rec[33] == 0 || rec[33] == 1))) {
                    memcpy(name, rec + 33, nlen);
                    name[nlen] = 0;
                    char *semi = strchr(name, ';');
                    if (semi) *semi = 0;
                    size_t nl = strlen(name);
                    if (nl && name[nl - 1] == '.') name[nl - 1] = 0;
                }
            }
            pos += ln;
            if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) continue;
            char rel[1024];
            if (fr.prefix[0]) snprintf(rel, sizeof rel, "%s/%s", fr.prefix, name);
            else snprintf(rel, sizeof rel, "%s", name);
            if (flags & 2) {
                if (mode == 1) {
                    if (fr.depth == 0 && strcasecmp(name, "CUTSCENE") && strcasecmp(name, "MISSIONS")) continue;
                } else if (mode == 2) {
                    if (fr.depth == 0 && strcasecmp(name, "UPGRADE")) continue;
                } else {
                    if (fr.depth == 0 && (strcasecmp(name, "DEMO") == 0 || strcasecmp(name, "DIRECTX") == 0)) continue;
                }
                if (sp == cap) {
                    cap *= 2;
                    struct frame *ns = (struct frame *)realloc(stack, (size_t)cap * sizeof *stack);
                    if (!ns) { free(data); free(stack); return -1; }
                    stack = ns;
                }
                stack[sp].lba = lba; stack[sp].size = sz; stack[sp].depth = fr.depth + 1;
                if (mode == 2 && fr.depth == 0 && strcasecmp(name, "UPGRADE") == 0) stack[sp].prefix[0] = 0;
                else snprintf(stack[sp].prefix, sizeof stack[sp].prefix, "%s", rel);
                sp++;
            } else {
                const char *out_rel = rel;
                if (mode == 2 && strncasecmp(rel, "UPGRADE/", 8) == 0) out_rel = rel + 8;
                char outpath[PATH_MAX];
                if (!join_path(outpath, sizeof outpath, dest_root, out_rel)) continue;
                if (ensure_parent_dir(outpath) != 0) { free(data); free(stack); return -1; }
                use_case_existing_path(outpath, sizeof outpath);
                FILE *fo = fopen(outpath, "wb");
                if (!fo) { free(data); free(stack); return -1; }
                uint32_t remaining = sz, clba = lba;
                uint8_t fbuf[2048];
                while (remaining > 0) {
                    uint32_t chunk = remaining < 2048 ? remaining : 2048;
                    if (chunk == 2048) {
                        if (iso_read_sectors(s, clba, 1, fbuf) != 0) { fclose(fo); free(data); free(stack); return -1; }
                    } else {
                        uint8_t sec[2048];
                        memset(sec, 0, sizeof sec);
                        if (iso_read_sectors(s, clba, 1, sec) != 0) { fclose(fo); free(data); free(stack); return -1; }
                        memcpy(fbuf, sec, chunk);
                    }
                    if (fwrite(fbuf, 1, chunk, fo) != chunk) { fclose(fo); free(data); free(stack); return -1; }
                    remaining -= chunk; clba++;
                }
                fclose(fo);
                files_done++; bytes_done += sz;
                if ((files_done % 200) == 0) {
                    printf("[import] %s: %d files, %.1f MB\n", label, files_done, (double)bytes_done / (1024.0 * 1024.0));
                    fflush(stdout);
                }
            }
        }
        free(data);
    }
    free(stack);
    printf("[import] %s: extracted %d files (%.1f MB)\n", label, files_done, (double)bytes_done / (1024.0 * 1024.0));
    fflush(stdout);
    return 0;
}

/* ---- CUE parsing and CDDA -> MP3 ---------------------------------------- */

typedef struct {
    int num;
    int audio;
    uint32_t index01;
    int has_index01;
} cue_track_t;

typedef struct {
    cue_track_t tr[64];
    int n;
} cue_data_t;

static int parse_msf(const char *s, uint32_t *out) {
    unsigned m, sec, fr;
    if (sscanf(s, "%u:%u:%u", &m, &sec, &fr) != 3) return -1;
    *out = (m * 60u + sec) * 75u + fr;
    return 0;
}

static void trim_cue_line(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static int parse_cue_file(const char *cue_path, cue_data_t *out) {
    memset(out, 0, sizeof *out);
    FILE *f = fopen(cue_path, "r");
    if (!f) return -1;
    char line[1024];
    int cur = -1;
    while (fgets(line, sizeof line, f)) {
        trim_cue_line(line);
        if (!line[0]) continue;
        if (!strncasecmp(line, "TRACK", 5) && isspace((unsigned char)line[5])) {
            int num; char type[64];
            if (sscanf(line + 5, "%d %63s", &num, type) == 2 && out->n < 64) {
                cur = out->n++;
                out->tr[cur].num = num;
                out->tr[cur].audio = strcasecmp(type, "AUDIO") == 0;
            }
        } else if (!strncasecmp(line, "INDEX", 5) && isspace((unsigned char)line[5]) && cur >= 0) {
            int idx; char msf[64];
            if (sscanf(line + 5, "%d %63s", &idx, msf) == 2 && idx == 1) {
                if (parse_msf(msf, &out->tr[cur].index01) == 0)
                    out->tr[cur].has_index01 = 1;
            }
        }
    }
    fclose(f);
    return out->n > 0 ? 0 : -1;
}

static int encode_cdda_track(FILE *bin, uint32_t start_sec, uint32_t end_sec, const char *out_path) {
    if (end_sec <= start_sec) return -1;
    if (ensure_parent_dir(out_path) != 0) return -1;
    shine_config_t cfg;
    shine_set_config_mpeg_defaults(&cfg.mpeg);
    cfg.wave.channels = 2;
    cfg.wave.samplerate = 44100;
    cfg.mpeg.mode = SHINE_JOINT_STEREO;
    cfg.mpeg.bitrate = 128;
    cfg.mpeg.quality = 1;
    if (shine_check_config(cfg.wave.samplerate, cfg.mpeg.bitrate) < 0) return -1;
    shine_t enc = shine_initialise(&cfg);
    if (!enc) return -1;
    FILE *fo = fopen(out_path, "wb");
    if (!fo) { shine_close(enc); return -1; }
    int spp = shine_samples_per_pass(enc);
    if (spp <= 0 || spp > 4096) { fclose(fo); shine_close(enc); return -1; }
    int16_t *pcm = (int16_t *)calloc((size_t)spp * 2u, sizeof(int16_t));
    uint8_t sec[2352];
    if (!pcm) { fclose(fo); shine_close(enc); return -1; }
    if (i76_fseek64(bin, (uint64_t)start_sec * 2352u) != 0) {
        free(pcm); fclose(fo); shine_close(enc); return -1;
    }
    int fill = 0, ok = 0;
    uint32_t nsec = end_sec - start_sec;
    for (uint32_t s = 0; s < nsec; s++) {
        if (fread(sec, 1, 2352, bin) != 2352) goto done;
        /* 2352 bytes = 588 stereo 16-bit frames */
        const int16_t *src = (const int16_t *)sec;
        int frames = 588;
        int off = 0;
        while (off < frames) {
            int take = spp - fill;
            if (take > frames - off) take = frames - off;
            memcpy(pcm + (size_t)fill * 2u, src + (size_t)off * 2u, (size_t)take * 2u * sizeof(int16_t));
            fill += take; off += take;
            if (fill == spp) {
                int written = 0;
                unsigned char *data = shine_encode_buffer_interleaved(enc, pcm, &written);
                if (written < 0) goto done;
                if (written > 0 && fwrite(data, 1, (size_t)written, fo) != (size_t)written) goto done;
                fill = 0;
            }
        }
    }
    if (fill > 0) {
        memset(pcm + (size_t)fill * 2u, 0, (size_t)(spp - fill) * 2u * sizeof(int16_t));
        int written = 0;
        unsigned char *data = shine_encode_buffer_interleaved(enc, pcm, &written);
        if (written < 0) goto done;
        if (written > 0 && fwrite(data, 1, (size_t)written, fo) != (size_t)written) goto done;
    }
    {
        int written = 0;
        unsigned char *data = shine_flush(enc, &written);
        if (written < 0) goto done;
        if (written > 0 && fwrite(data, 1, (size_t)written, fo) != (size_t)written) goto done;
    }
    ok = 1;
done:
    free(pcm);
    fclose(fo);
    shine_close(enc);
    if (!ok) remove(out_path);
    return ok ? 0 : -1;
}

/* GOG file numbers for disc tracks 2..17 (same table mci.c uses). */
static int disc_track_to_gog_file(int t) {
    switch (t) {
    case 3: return 16;
    case 15: return 17;
    case 16: return 15;
    case 17: return 3;
    default: return t;
    }
}

static int extract_bin_audio(const char *bin_path, const char *cue_path, const char *dest_dir,
                             int gog_remap, int only_tracks_max, const char *label) {
    cue_data_t cue;
    if (parse_cue_file(cue_path, &cue) != 0) {
        fprintf(stderr, "[import] cannot parse cue sheet %s\n", cue_path);
        return -1;
    }
    FILE *bin = fopen(bin_path, "rb");
    if (!bin) { fprintf(stderr, "[import] cannot open %s\n", bin_path); return -1; }
    uint64_t file_sectors = i76_filesize(bin) / 2352u;
    if (mkdir_p(dest_dir) != 0) { fclose(bin); return -1; }
    int done = 0;
    for (int i = 0; i < cue.n; i++) {
        if (!cue.tr[i].audio || !cue.tr[i].has_index01) continue;
        int t = cue.tr[i].num;
        if (only_tracks_max && t > only_tracks_max) continue;
        uint32_t start = cue.tr[i].index01;
        uint32_t end = (uint32_t)file_sectors;
        for (int j = i + 1; j < cue.n; j++) {
            if (cue.tr[j].has_index01) { end = cue.tr[j].index01; break; }
        }
        int file_no = gog_remap ? disc_track_to_gog_file(t) : t;
        char out[PATH_MAX];
        snprintf(out, sizeof out, "%s/%d.mp3", dest_dir, file_no);
        printf("[import] %s track %d -> %s (%u sectors)\n", label, t, out, end - start);
        fflush(stdout);
        if (encode_cdda_track(bin, start, end, out) != 0) {
            fprintf(stderr, "[import] failed encoding %s track %d\n", label, t);
            fclose(bin);
            return -1;
        }
        done++;
    }
    fclose(bin);
    return done > 0 ? 0 : -1;
}

/* ---- Inno Setup 5.5.0 (unicode) extractor -------------------------------- */

static uint32_t g_crc_table[256];
static int g_crc_ready;
static void crc32_init(void) {
    if (g_crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        g_crc_table[i] = c;
    }
    g_crc_ready = 1;
}
static uint32_t crc32_buf(const uint8_t *p, size_t n) {
    crc32_init();
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) c = g_crc_table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

static void *lzma_alloc_impl(ISzAllocPtr p, size_t size) { (void)p; return malloc(size); }
static void lzma_free_impl(ISzAllocPtr p, void *addr) { (void)p; free(addr); }
static const ISzAlloc g_lzma_alloc = { lzma_alloc_impl, lzma_free_impl };

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64le(const uint8_t *p) { return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32); }

/* LZMA1 raw stream with unknown output length (5-byte props header). */
static int lzma1_decode_alloc(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len) {
    if (in_len < 5) return -1;
    CLzmaProps prop;
    if (LzmaProps_Decode(&prop, in, 5) != SZ_OK) return -1;
    CLzmaDec dec;
    LzmaDec_Construct(&dec);
    if (LzmaDec_Allocate(&dec, in, 5, &g_lzma_alloc) != SZ_OK) return -1;
    LzmaDec_Init(&dec);
    size_t cap = 1u << 17, used = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { LzmaDec_Free(&dec, &g_lzma_alloc); return -1; }
    const uint8_t *src = in + 5;
    SizeT src_avail = in_len - 5;
    int ok = 0;
    for (;;) {
        if (used == cap) {
            size_t ncap = cap * 2u;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb; cap = ncap;
        }
        SizeT dest_len = cap - used;
        SizeT src_used = src_avail;
        ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
        SRes r = LzmaDec_DecodeToBuf(&dec, buf + used, &dest_len, src, &src_used,
                                     LZMA_FINISH_ANY, &status);
        used += dest_len;
        src += src_used;
        src_avail -= src_used;
        if (r != SZ_OK) break;
        if (status == LZMA_STATUS_FINISHED_WITH_MARK) { ok = 1; break; }
        if (src_avail == 0 && (dest_len < (SizeT)(cap - (used - dest_len)) || dest_len == 0)) { ok = 1; break; }
    }
    LzmaDec_Free(&dec, &g_lzma_alloc);
    if (!ok) { free(buf); return -1; }
    *out = buf; *out_len = used;
    return 0;
}

static int lzma2_decode_buf(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len) {
    if (in_len < 1) return -1;
    Byte prop = in[0];
    CLzma2Dec dec;
    Lzma2Dec_Construct(&dec);
    if (Lzma2Dec_Allocate(&dec, prop, &g_lzma_alloc) != SZ_OK) return -1;
    Lzma2Dec_Init(&dec);
    SizeT dest_len = out_len, src_len = in_len - 1;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    SRes r = Lzma2Dec_DecodeToBuf(&dec, out, &dest_len, in + 1, &src_len,
                                  LZMA_FINISH_END, &status);
    Lzma2Dec_Free(&dec, &g_lzma_alloc);
    if (r != SZ_OK || dest_len != out_len) return -1;
    return 0;
}

static int lzma1_decode_buf(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len) {
    if (in_len < 5) return -1;
    SizeT dest_len = out_len, src_len = in_len - 5;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    SRes r = LzmaDecode(out, &dest_len, in + 5, &src_len, in, 5,
                        LZMA_FINISH_END, &status, &g_lzma_alloc);
    if (r != SZ_OK && r != SZ_ERROR_INPUT_EOF) return -1;
    return dest_len == out_len ? 0 : -1;
}

/* Read one Inno Setup header block at file offset off.  Returns decompressed
 * bytes and sets *next_off to the offset after the stored block. */
static int inno_read_block(FILE *f, uint64_t off, uint64_t *next_off, uint8_t **out, size_t *out_len) {
    uint8_t hdr[9];
    if (i76_fseek64(f, off) != 0 || fread(hdr, 1, 9, f) != 9) return -1;
    uint32_t expected = rd32le(hdr);
    uint32_t stored = rd32le(hdr + 4);
    uint8_t compressed = hdr[8];
    if (crc32_buf(hdr + 4, 5) != expected) return -1;
    if (stored > 256u * 1024u * 1024u) return -1;
    uint8_t *raw = (uint8_t *)malloc(stored ? stored : 1);
    if (!raw) return -1;
    if (stored && fread(raw, 1, stored, f) != stored) { free(raw); return -1; }
    *next_off = off + 9u + stored;
    /* Strip the 4-byte CRC32 prefix of every 4096-byte sub-block. */
    uint8_t *stripped = (uint8_t *)malloc(stored ? stored : 1);
    if (!stripped) { free(raw); return -1; }
    size_t sp = 0, rp = 0;
    while (rp < stored) {
        if (stored - rp < 4) { free(raw); free(stripped); return -1; }
        uint32_t crc = rd32le(raw + rp); rp += 4;
        size_t n = stored - rp;
        if (n > 4096) n = 4096;
        if (crc32_buf(raw + rp, n) != crc) { free(raw); free(stripped); return -1; }
        memcpy(stripped + sp, raw + rp, n);
        sp += n; rp += n;
    }
    free(raw);
    if (!compressed) {
        *out = stripped; *out_len = sp;
        return 0;
    }
    uint8_t *dec = NULL; size_t dlen = 0;
    if (lzma1_decode_alloc(stripped, sp, &dec, &dlen) != 0) { free(stripped); return -1; }
    free(stripped);
    *out = dec; *out_len = dlen;
    return 0;
}

typedef struct {
    const uint8_t *p;
    size_t n, pos;
    int err;
} rdr_t;

static void rd_skip(rdr_t *r, size_t n) {
    if (r->err) return;
    if (n > r->n - r->pos) { r->err = 1; return; }
    r->pos += n;
}
static uint8_t rd_u8(rdr_t *r) {
    if (r->err || r->pos + 1 > r->n) { r->err = 1; return 0; }
    return r->p[r->pos++];
}
static uint16_t rd_u16(rdr_t *r) {
    if (r->err || r->pos + 2 > r->n) { r->err = 1; return 0; }
    uint16_t v = rd16le(r->p + r->pos); r->pos += 2; return v;
}
static uint32_t rd_u32(rdr_t *r) {
    if (r->err || r->pos + 4 > r->n) { r->err = 1; return 0; }
    uint32_t v = rd32le(r->p + r->pos); r->pos += 4; return v;
}
static uint64_t rd_u64(rdr_t *r) {
    if (r->err || r->pos + 8 > r->n) { r->err = 1; return 0; }
    uint64_t v = rd64le(r->p + r->pos); r->pos += 8; return v;
}
static const uint8_t *rd_bytes(rdr_t *r, size_t n) {
    if (r->err || n > r->n - r->pos) { r->err = 1; return NULL; }
    const uint8_t *p = r->p + r->pos; r->pos += n; return p;
}
static void rd_skip_str(rdr_t *r) {
    uint32_t n = rd_u32(r);
    if (!r->err) rd_skip(r, n);
}
static char *rd_str_dup(rdr_t *r) {
    uint32_t n = rd_u32(r);
    if (r->err || n > r->n - r->pos) { r->err = 1; return NULL; }
    const uint8_t *b = r->p + r->pos; r->pos += n;
    char *s = (char *)malloc(n / 2u + 2u);
    if (!s) { r->err = 1; return NULL; }
    size_t o = 0;
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        uint16_t ch = rd16le(b + i);
        s[o++] = (ch < 128 && ch != 0) ? (char)ch : '?';
    }
    s[o] = 0;
    return s;
}
static uint64_t rd_flags_bits(rdr_t *r, int bits) {
    int nbytes = (bits + 7) / 8;
    uint64_t v = 0;
    for (int i = 0; i < nbytes; i++) v |= (uint64_t)rd_u8(r) << (i * 8);
    if (nbytes == 3) rd_u8(r);
    return v;
}

typedef struct {
    uint32_t offset;
    uint64_t file_size;
    uint64_t chunk_size;
    uint8_t flags;
} inno_data_t;

typedef struct {
    char *dest;
    uint32_t location;
} inno_file_t;

/* Minimal PE32 resource lookup: type 10 ("RT_DATA"), id 11111, lang 0. */
typedef struct {
    uint32_t va, vsize, raw, rsize;
} pe_sec_t;

static int pe_find_inno_resource(FILE *f, uint32_t *out_off, uint32_t *out_size) {
    uint8_t buf[4096];
    if (i76_fseek64(f, 0x3c) != 0 || fread(buf, 1, 4, f) != 4) return -1;
    uint32_t pe_off = rd32le(buf);
    if (i76_fseek64(f, pe_off) != 0 || fread(buf, 1, 24, f) != 24) return -1;
    if (memcmp(buf, "PE\0\0", 4) != 0) return -1;
    uint16_t nsec = rd16le(buf + 6);
    uint16_t opt_size = rd16le(buf + 20);
    uint8_t opt[256];
    if (opt_size > sizeof opt) return -1;
    if (i76_fseek64(f, (uint64_t)pe_off + 24) != 0 || fread(opt, 1, opt_size, f) != opt_size) return -1;
    uint16_t magic = rd16le(opt);
    if (magic != 0x10b) return -1;
    uint32_t res_rva = rd32le(opt + 96 + 2 * 8);
    uint32_t res_size = rd32le(opt + 96 + 2 * 8 + 4);
    if (!res_rva || !res_size) return -1;
    if (nsec > 64) return -1;
    pe_sec_t secs[64];
    uint64_t sec_off = (uint64_t)pe_off + 24 + opt_size;
    if (i76_fseek64(f, sec_off) != 0) return -1;
    for (int i = 0; i < nsec; i++) {
        uint8_t sb[40];
        if (fread(sb, 1, 40, f) != 40) return -1;
        secs[i].vsize = rd32le(sb + 8);
        secs[i].va = rd32le(sb + 12);
        secs[i].rsize = rd32le(sb + 16);
        secs[i].raw = rd32le(sb + 20);
    }
    uint32_t res_file = 0;
    for (int i = 0; i < nsec; i++) {
        if (res_rva >= secs[i].va && res_rva < secs[i].va + secs[i].vsize) {
            res_file = secs[i].raw + (res_rva - secs[i].va);
            break;
        }
    }
    if (!res_file) return -1;
#define PE_RVA_TO_OFF(rva, dst) do { \
        uint32_t _r = (rva); (dst) = 0; \
        for (int _i = 0; _i < nsec; _i++) { \
            if (_r >= secs[_i].va && _r < secs[_i].va + secs[_i].vsize) { \
                (dst) = secs[_i].raw + (_r - secs[_i].va); break; } \
        } \
    } while (0)
    /* helper: find resource entry id in directory at relative offset */
    uint32_t cur_dir = res_file;
    uint32_t ids[3] = { 10, 11111, 0 };
    for (int level = 0; level < 3; level++) {
        uint8_t dh[16];
        if (i76_fseek64(f, cur_dir) != 0 || fread(dh, 1, 16, f) != 16) return -1;
        uint16_t nbnames = rd16le(dh + 12);
        uint16_t nbids = rd16le(dh + 14);
        uint32_t entries = cur_dir + 16u + (uint32_t)nbnames * 8u;
        uint32_t next_rel = 0;
        for (uint16_t i = 0; i < nbids; i++) {
            uint8_t eb[8];
            if (i76_fseek64(f, entries + (uint64_t)i * 8u) != 0 || fread(eb, 1, 8, f) != 8) return -1;
            uint32_t id = rd32le(eb);
            uint32_t off = rd32le(eb + 4);
            if (level == 2) { /* language: take first entry */
                next_rel = off; break;
            }
            if (id == ids[level]) { next_rel = off; break; }
        }
        if (!next_rel) return -1;
        if ((next_rel & 0x80000000u) && level < 2) {
            cur_dir = res_file + (next_rel & 0x7fffffffu);
        } else if (level == 2) {
            uint32_t leaf = res_file + (next_rel & 0x7fffffffu);
            uint8_t lf[16];
            if (i76_fseek64(f, leaf) != 0 || fread(lf, 1, 16, f) != 16) return -1;
            uint32_t rva = rd32le(lf);
            uint32_t sz = rd32le(lf + 4);
            uint32_t file_off = 0;
            PE_RVA_TO_OFF(rva, file_off);
            if (!file_off) return -1;
            *out_off = file_off; *out_size = sz;
            return 0;
        } else {
            return -1;
        }
    }
#undef PE_RVA_TO_OFF
    return -1;
}

/* Inno exe call/jmp filter decoder (5.3.9+, flip high byte). */
static void inno_exe_filter(uint8_t *data, size_t n) {
    size_t i = 0, o = 0;
    uint32_t offset = 0;
    while (i < n) {
        uint8_t b = data[i++];
        data[o++] = b;
        offset++;
        if (b != 0xe8 && b != 0xe9) continue;
        size_t left = 0x10000u - ((offset - 1u) % 0x10000u);
        if (left < 5) continue;
        if (i + 4 > n) {
            while (i < n) data[o++] = data[i++];
            break;
        }
        uint8_t a0 = data[i], a1 = data[i+1], a2 = data[i+2], a3 = data[i+3];
        i += 4; offset += 4;
        if (a3 == 0x00 || a3 == 0xff) {
            uint32_t addr = offset & 0xffffffu;
            uint32_t rel = ((uint32_t)a0 | ((uint32_t)a1 << 8) | ((uint32_t)a2 << 16)) - addr;
            rel &= 0xffffffu;
            a0 = (uint8_t)rel; a1 = (uint8_t)(rel >> 8); a2 = (uint8_t)(rel >> 16);
            if (rel & 0x800000u) a3 = (uint8_t)~a3;
        }
        data[o++] = a0; data[o++] = a1; data[o++] = a2; data[o++] = a3;
    }
}

typedef int (*inno_select_fn)(const char *relpath, void *ctx);

static int inno_extract_installer(const char *installer, const char *dest_root,
                                  inno_select_fn select, void *sel_ctx, const char *label) {
    FILE *f = fopen(installer, "rb");
    if (!f) { fprintf(stderr, "[import] cannot open %s\n", installer); return -1; }
    uint32_t res_off = 0, res_size = 0;
    if (pe_find_inno_resource(f, &res_off, &res_size) != 0 || res_size < 44) {
        fprintf(stderr, "[import] %s: not a supported Inno Setup installer\n", installer);
        fclose(f); return -1;
    }
    uint8_t hd[44];
    if (i76_fseek64(f, res_off) != 0 || fread(hd, 1, 44, f) != 44) { fclose(f); return -1; }
    static const uint8_t magic[12] = { 'r','D','l','P','t','S',0xcd,0xe6,0xd7,'{',0x0b,'*' };
    if (memcmp(hd, magic, 12) != 0) {
        fprintf(stderr, "[import] %s: unexpected Inno loader header\n", installer);
        fclose(f); return -1;
    }
    uint32_t revision = rd32le(hd + 12);
    (void)revision;
    uint32_t exe_offset = rd32le(hd + 20);
    (void)exe_offset;
    uint32_t header_offset = rd32le(hd + 32);
    uint32_t data_offset = rd32le(hd + 36);
    if (!header_offset || !data_offset) { fclose(f); return -1; }

    uint8_t ver[64];
    if (i76_fseek64(f, header_offset) != 0 || fread(ver, 1, 64, f) != 64) { fclose(f); return -1; }
    if (memcmp(ver, "Inno Setup Setup Data (5.5.0)", 29) != 0) {
        fprintf(stderr, "[import] %s: unsupported Inno Setup data version\n", installer);
        fclose(f); return -1;
    }

    uint64_t next = 0;
    uint8_t *h1 = NULL; size_t h1len = 0;
    if (inno_read_block(f, (uint64_t)header_offset + 64u, &next, &h1, &h1len) != 0) {
        fprintf(stderr, "[import] %s: cannot decode setup headers\n", installer);
        fclose(f); return -1;
    }
    rdr_t r = { h1, h1len, 0, 0 };
    for (int i = 0; i < 31; i++) rd_skip_str(&r);
    uint32_t language_count = rd_u32(&r);
    uint32_t message_count = rd_u32(&r);
    uint32_t permission_count = rd_u32(&r);
    uint32_t type_count = rd_u32(&r);
    uint32_t component_count = rd_u32(&r);
    uint32_t task_count = rd_u32(&r);
    uint32_t directory_count = rd_u32(&r);
    uint32_t file_count = rd_u32(&r);
    uint32_t data_count = rd_u32(&r);
    uint32_t icon_count = rd_u32(&r);
    uint32_t ini_count = rd_u32(&r);
    uint32_t registry_count = rd_u32(&r);
    uint32_t delete_count = rd_u32(&r);
    uint32_t uninst_delete_count = rd_u32(&r);
    uint32_t run_count = rd_u32(&r);
    uint32_t uninst_run_count = rd_u32(&r);
    rd_skip(&r, 20);          /* winver range */
    rd_skip(&r, 12);          /* back colors */
    rd_skip(&r, 20);          /* password SHA1 */
    rd_skip(&r, 8);           /* password salt */
    rd_skip(&r, 12);          /* extra disk space + slices */
    rd_skip(&r, 5);           /* uninstall log, dir warning, privileges, language dialog/detect */
    uint8_t compression = rd_u8(&r);
    rd_skip(&r, 2);           /* architecture flags x2 */
    rd_skip(&r, 2);           /* disable dir/group pages */
    rd_skip(&r, 8);           /* uninstall display size */
    uint64_t hflags = rd_flags_bits(&r, 46);
    int encrypted = (int)((hflags >> 37) & 1);
    if (compression != 3 && compression != 4 && compression != 0) {
        fprintf(stderr, "[import] %s: unsupported setup compression %u\n", installer, compression);
        free(h1); fclose(f); return -1;
    }
    for (uint32_t i = 0; i < language_count; i++) {
        for (int k = 0; k < 10; k++) rd_skip_str(&r);
        rd_skip(&r, 5 * 4 + 1);
    }
    for (uint32_t i = 0; i < message_count; i++) { rd_skip_str(&r); rd_skip_str(&r); rd_skip(&r, 4); }
    for (uint32_t i = 0; i < permission_count; i++) rd_skip_str(&r);
    for (uint32_t i = 0; i < type_count; i++) {
        for (int k = 0; k < 4; k++) rd_skip_str(&r);
        rd_skip(&r, 20); rd_flags_bits(&r, 1); rd_skip(&r, 1 + 8);
    }
    for (uint32_t i = 0; i < component_count; i++) {
        for (int k = 0; k < 5; k++) rd_skip_str(&r);
        rd_skip(&r, 8 + 4 + 1 + 20); rd_flags_bits(&r, 5); rd_skip(&r, 8);
    }
    for (uint32_t i = 0; i < task_count; i++) {
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 4 + 1 + 20); rd_flags_bits(&r, 5);
    }
    for (uint32_t i = 0; i < directory_count; i++) {
        rd_skip_str(&r);
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 4 + 20 + 2); rd_flags_bits(&r, 5);
    }
    inno_file_t *files = (inno_file_t *)calloc(file_count ? file_count : 1, sizeof *files);
    if (!files) { free(h1); fclose(f); return -1; }
    for (uint32_t i = 0; i < file_count; i++) {
        rd_skip_str(&r);                 /* source */
        files[i].dest = rd_str_dup(&r);  /* destination */
        rd_skip_str(&r);                 /* font */
        rd_skip_str(&r);                 /* assembly */
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 20);
        files[i].location = rd_u32(&r);
        rd_skip(&r, 4 + 8 + 2);
        rd_flags_bits(&r, 32);
        rd_skip(&r, 1);
    }
    for (uint32_t i = 0; i < icon_count; i++) {
        for (int k = 0; k < 13; k++) rd_skip_str(&r);
        rd_skip(&r, 20 + 4 + 4 + 1 + 2); rd_flags_bits(&r, 6);
    }
    for (uint32_t i = 0; i < ini_count; i++) {
        for (int k = 0; k < 10; k++) rd_skip_str(&r);
        rd_skip(&r, 20); rd_flags_bits(&r, 5);
    }
    for (uint32_t i = 0; i < registry_count; i++) {
        rd_skip_str(&r); rd_skip_str(&r); rd_skip_str(&r);
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 20 + 4 + 2 + 1); rd_flags_bits(&r, 12);
    }
    for (uint32_t i = 0; i < delete_count + uninst_delete_count; i++) {
        rd_skip_str(&r);
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 20 + 1);
    }
    for (uint32_t i = 0; i < run_count + uninst_run_count; i++) {
        for (int k = 0; k < 7; k++) rd_skip_str(&r);
        for (int k = 0; k < 6; k++) rd_skip_str(&r);
        rd_skip(&r, 20 + 4 + 1); rd_flags_bits(&r, 10);
    }
    rd_skip_str(&r); rd_skip_str(&r);   /* wizard images */
    if (compression == 2) rd_skip_str(&r);
    if (encrypted) rd_skip_str(&r);
    if (r.err) {
        fprintf(stderr, "[import] %s: malformed setup header\n", installer);
        for (uint32_t i = 0; i < file_count; i++) free(files[i].dest);
        free(files); free(h1); fclose(f); return -1;
    }
    free(h1);

    uint64_t next2 = 0;
    uint8_t *h2 = NULL; size_t h2len = 0;
    if (inno_read_block(f, next, &next2, &h2, &h2len) != 0) {
        fprintf(stderr, "[import] %s: cannot decode data headers\n", installer);
        for (uint32_t i = 0; i < file_count; i++) free(files[i].dest);
        free(files); fclose(f); return -1;
    }
    rdr_t r2 = { h2, h2len, 0, 0 };
    inno_data_t *datas = (inno_data_t *)calloc(data_count ? data_count : 1, sizeof *datas);
    if (!datas) { for (uint32_t i = 0; i < file_count; i++) free(files[i].dest); free(files); free(h2); fclose(f); return -1; }
    for (uint32_t i = 0; i < data_count; i++) {
        rd_u32(&r2); rd_u32(&r2);              /* first/last slice */
        datas[i].offset = rd_u32(&r2);
        rd_u64(&r2);                            /* file offset inside chunk */
        datas[i].file_size = rd_u64(&r2);
        datas[i].chunk_size = rd_u64(&r2);
        rd_skip(&r2, 20);                       /* SHA1 */
        rd_skip(&r2, 8 + 8);                    /* timestamp + file version */
        datas[i].flags = (uint8_t)rd_flags_bits(&r2, 9);
    }
    free(h2);
    if (r2.err) {
        fprintf(stderr, "[import] %s: malformed data header\n", installer);
        for (uint32_t i = 0; i < file_count; i++) free(files[i].dest);
        free(files); free(datas); fclose(f); return -1;
    }

    int extracted = 0;
    uint64_t bytes_done = 0;
    for (uint32_t i = 0; i < file_count; i++) {
        const char *dest = files[i].dest;
        if (!dest) continue;
        if (strncasecmp(dest, "{app}\\", 6) != 0 && strncasecmp(dest, "{app}/", 6) != 0) continue;
        const char *rel = dest + 6;
        while (*rel == '\\' || *rel == '/') rel++;
        if (!*rel) continue;
        char rel_slash[PATH_MAX];
        size_t rl = strlen(rel);
        if (rl >= sizeof rel_slash) continue;
        int bad = 0;
        for (size_t k = 0; k < rl; k++) {
            char c = rel[k];
            if (c == '\\') c = '/';
            rel_slash[k] = c;
            if (c == ':') bad = 1;
        }
        rel_slash[rl] = 0;
        if (bad || rel_slash[0] == '/' || strstr(rel_slash, "..")) continue;
        if (!select || !select(rel_slash, sel_ctx)) continue;
        if (files[i].location >= data_count) continue;
        const inno_data_t *d = &datas[files[i].location];
        if (d->flags & 0x40) continue;          /* encrypted chunk */
        if (d->file_size > (uint64_t)512 * 1024 * 1024) continue;
        size_t fsz = (size_t)d->file_size;
        uint8_t *buf = (uint8_t *)malloc(fsz ? fsz : 1);
        if (!buf) { for (uint32_t k = i; k < file_count; k++) free(files[k].dest); free(files); free(datas); fclose(f); return -1; }
        uint64_t chunk_pos = (uint64_t)data_offset + d->offset;
        uint8_t mz[4];
        if (i76_fseek64(f, chunk_pos) != 0 || fread(mz, 1, 4, f) != 4 || memcmp(mz, "zlb\x1a", 4) != 0) {
            free(buf);
            fprintf(stderr, "[import] %s: bad chunk for %s\n", installer, rel_slash);
            for (uint32_t k = i; k < file_count; k++) free(files[k].dest);
            free(files); free(datas); fclose(f); return -1;
        }
        if (d->flags & 0x80) {
            if (!compression) {
                if (fread(buf, 1, fsz, f) != fsz) { free(buf); continue; }
            } else {
                size_t csz = (size_t)d->chunk_size;
                uint8_t *cbuf = (uint8_t *)malloc(csz ? csz : 1);
                if (!cbuf || (csz && fread(cbuf, 1, csz, f) != csz)) { free(cbuf); free(buf); continue; }
                int rc;
                if (compression == 4) rc = lzma2_decode_buf(cbuf, csz, buf, fsz);
                else if (compression == 3) rc = lzma1_decode_buf(cbuf, csz, buf, fsz);
                else rc = -1;
                free(cbuf);
                if (rc != 0) {
                    fprintf(stderr, "[import] %s: cannot decompress %s\n", installer, rel_slash);
                    free(buf);
                    for (uint32_t k = i; k < file_count; k++) free(files[k].dest);
                    free(files); free(datas); fclose(f); return -1;
                }
            }
        } else {
            if (fread(buf, 1, fsz, f) != fsz) { free(buf); continue; }
        }
        if (d->flags & 0x10) inno_exe_filter(buf, fsz);
        char outpath[PATH_MAX];
        if (!join_path(outpath, sizeof outpath, dest_root, rel_slash) || ensure_parent_dir(outpath) != 0) {
            free(buf);
        } else {
            use_case_existing_path(outpath, sizeof outpath);
            FILE *fo = fopen(outpath, "wb");
            if (!fo || (fsz && fwrite(buf, 1, fsz, fo) != fsz)) {
                if (fo) fclose(fo);
                free(buf);
                fprintf(stderr, "[import] %s: cannot write %s\n", installer, outpath);
                for (uint32_t k = i; k < file_count; k++) free(files[k].dest);
                free(files); free(datas); fclose(f); return -1;
            }
            fclose(fo);
            free(buf);
            extracted++; bytes_done += fsz;
            if ((extracted % 100) == 0) {
                printf("[import] %s: %d files, %.1f MB\n", label, extracted, (double)bytes_done / (1024.0 * 1024.0));
                fflush(stdout);
            }
        }
    }
    for (uint32_t i = 0; i < file_count; i++) free(files[i].dest);
    free(files); free(datas); fclose(f);
    printf("[import] %s: extracted %d files (%.1f MB)\n", label, extracted, (double)bytes_done / (1024.0 * 1024.0));
    fflush(stdout);
    return 0;
}

/* ---- import drivers ------------------------------------------------------ */

static int select_all_app(const char *rel, void *ctx) {
    (void)ctx;
    /* Skip GOG wrapper/launcher extras that the game does not use. */
    const char *bn = strrchr(rel, '/');
    bn = bn ? bn + 1 : rel;
    if (!strcasecmp(bn, "GOGLauncher.exe")) return 0;
    if (!strcasecmp(bn, "GameuxInstallHelper.dll")) return 0;
    if (!strncasecmp(bn, "goggame-", 8)) return 0;
    if (!strcasecmp(bn, "Manual.pdf")) return 0;
    if (!strcasecmp(bn, "Customer_support.htm")) return 0;
    if (!strcasecmp(bn, "webcache.zip")) return 0;
    if (!strcasecmp(bn, "msvcp90.dll") || !strcasecmp(bn, "msvcr90.dll")) return 0;
    return 1;
}

static int select_zglide(const char *rel, void *ctx) {
    (void)ctx;
    const char *bn = strrchr(rel, '/');
    bn = bn ? bn + 1 : rel;
    return strcasecmp(bn, "zglide.dll") == 0;
}

static int import_disc(const sources_t *s, const char *game_dir) {
    printf("[import] Importing from disc images into %s\n", game_dir);
    fflush(stdout);
    /* 1. CD1 base files. */
    iso_src_t iso;
    if (iso_open(&iso, s->cd1, 0, 0) != 0) {
        fprintf(stderr, "[import] cannot open ISO %s\n", s->cd1);
        return -1;
    }
    if (iso_extract(&iso, game_dir, 0, "CD1") != 0) { iso_close(&iso); return -1; }
    iso_close(&iso);
    /* 2. Nitro Pack UPGRADE overlay (1998 build modules, ZFS, missions). */
    if (iso_open(&iso, s->nitro_bin, 1, 0) != 0) {
        fprintf(stderr, "[import] cannot open %s\n", s->nitro_bin);
        return -1;
    }
    if (iso_extract(&iso, game_dir, 2, "Nitro UPGRADE") != 0) { iso_close(&iso); return -1; }
    iso_close(&iso);
    /* 3. CD2 data track: cutscenes and missions. */
    if (iso_open(&iso, s->cd2_bin, 1, 0) != 0) {
        fprintf(stderr, "[import] cannot open %s\n", s->cd2_bin);
        return -1;
    }
    if (iso_extract(&iso, game_dir, 1, "CD2") != 0) { iso_close(&iso); return -1; }
    iso_close(&iso);
    /* 4. CD2 CDDA tracks 2..17 -> music/<GOG file number>.mp3 */
    char music_dir[PATH_MAX];
    join_path(music_dir, sizeof music_dir, game_dir, "music");
    if (extract_bin_audio(s->cd2_bin, s->cd2_cue, music_dir, 1, 17, "CD2") != 0) return -1;
    /* 5. Nitro Pack CDDA tracks 2..11 -> nitro_music/<track>.mp3 */
    char nitro_music[PATH_MAX];
    join_path(nitro_music, sizeof nitro_music, game_dir, "nitro_music");
    if (extract_bin_audio(s->nitro_bin, s->nitro_cue, nitro_music, 0, 11, "Nitro") != 0) {
        fprintf(stderr, "[import] warning: Nitro Pack CD audio was not extracted\n");
    }
    return 0;
}

static int import_gog(const sources_t *s, const char *game_dir) {
    printf("[import] Importing from GOG installers into %s\n", game_dir);
    fflush(stdout);
    if (inno_extract_installer(s->gog_base, game_dir, select_all_app, NULL, "GOG base") != 0)
        return -1;
    if (inno_extract_installer(s->gog_nitro, game_dir, select_zglide, NULL, "GOG Nitro") != 0)
        return -1;
    /* The original Nitro executable looks for CUTSCENE/ on the game drive;
     * GOG's base installer puts the movies in smk/.  Use CUTSCENE. */
    char smk[PATH_MAX], cut[PATH_MAX];
    if (join_path(smk, sizeof smk, game_dir, "smk") && path_is_dir(smk) &&
        join_path(cut, sizeof cut, game_dir, "CUTSCENE") && !path_is_dir(cut)) {
        if (rename(smk, cut) != 0) {
            fprintf(stderr, "[import] warning: could not rename smk to CUTSCENE\n");
        }
    }
    return 0;
}

int i76_import_game_data(const char *game_dir, const char *source_dir, int interactive) {
    char abs_game[PATH_MAX];
    if (mkdir_p(game_dir) != 0) {
        fprintf(stderr, "[import] cannot create %s: %s\n", game_dir, strerror(errno));
        return -1;
    }
    snprintf(abs_game, sizeof abs_game, "%s", game_dir);
#ifndef _WIN32
    {
        char rp[PATH_MAX];
        if (realpath(game_dir, rp)) snprintf(abs_game, sizeof abs_game, "%s", rp);
    }
#endif
    sources_t s;
    detect_sources(source_dir, &s);
    if (!disc_complete(&s) && !gog_complete(&s)) {
        if (prompt_sources(&s, interactive) != 0) {
            fprintf(stderr, "[import] import cancelled: game data sources not found\n");
            return -1;
        }
    }
    int rc;
    if (disc_complete(&s)) rc = import_disc(&s, abs_game);
    else if (gog_complete(&s)) rc = import_gog(&s, abs_game);
    else {
        fprintf(stderr, "[import] no complete source set found\n");
        return -1;
    }
    if (rc != 0) {
        fprintf(stderr, "[import] import failed\n");
        return -1;
    }
    if (!i76_game_data_ok(abs_game)) {
        fprintf(stderr, "[import] import finished but required game files are missing in %s\n", abs_game);
        return -1;
    }
    printf("[import] Game data is ready in %s\n", abs_game);
    fflush(stdout);
    return 0;
}
