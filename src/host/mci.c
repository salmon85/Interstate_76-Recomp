/*
 * mci.c - the CD-audio MCI device (mciSendCommandA) on pcrecomp's cdda
 * reading the user's I76_CD2 BIN/CUE, or on the GOG version's music\N.mp3
 * files (decoded with minimp3); and the music out through an SDL audio device
 * of its own (win32hle's DirectSound owns the game's samples).
 *
 * The game opens the CD audio device at start-up (MCI_SYSINFO count,
 * MCI_OPEN "cdaudio"), builds its track table from per-track MCI_STATUS
 * POSITION queries (TMSF), uses MCI_STATUS for the CD-present check, and
 * plays/loops tracks by TMSF.
 *
 * GOG's MP3 files are rips of the original Red Book disc with four files out
 * of place: file 16.mp3 is disc track 3, 17.mp3 is 15, 15.mp3 is 16 and
 * 3.mp3 is 17.  The game always asks for disc track numbers, so the MP3
 * backend maps each disc track to the matching GOG file (the other tracks map
 * to their own number) and uses the file durations for its TOC.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <limits.h>
#include <SDL.h>

#include "win32hle.h"
#include "cdda.h"
#include "i76.h"
#include "minimp3_ex.h"

#define MCI_OPEN        0x0803
#define MCI_CLOSE       0x0804
#define MCI_PLAY        0x0806
#define MCI_SEEK        0x0807
#define MCI_STOP        0x0808
#define MCI_PAUSE       0x0809
#define MCI_INFO        0x080A
#define MCI_GETDEVCAPS  0x080B
#define MCI_SPIN        0x080C
#define MCI_SET         0x080D
#define MCI_SYSINFO     0x0810
#define MCI_STATUS      0x0814
#define MCI_ESCAPE      0x0805
#define MCI_RESUME      0x0855

#define MCI_OPEN_SHAREABLE   0x100
#define MCI_OPEN_ELEMENT     0x200
#define MCI_OPEN_ALIAS       0x400
#define MCI_OPEN_TYPE_ID     0x1000
#define MCI_OPEN_TYPE        0x2000

#define MCI_STATUS_ITEM      0x100
#define MCI_STATUS_START     0x200
#define MCI_TRACK            0x10
#define MCI_STATUS_LENGTH        1
#define MCI_STATUS_POSITION      2
#define MCI_STATUS_NUMBER_OF_TRACKS 3
#define MCI_STATUS_MODE          4
#define MCI_STATUS_MEDIA_PRESENT 5
#define MCI_STATUS_TIME_FORMAT   6
#define MCI_STATUS_READY         7
#define MCI_STATUS_CURRENT_TRACK 8

#define MCI_INFO_PRODUCT     0x100
#define MCI_INFO_NAME        0x1000
#define MCI_GETDEVCAPS_ITEM  0x100
#define MCI_GETDEVCAPS_CAN_RECORD 1
#define MCI_GETDEVCAPS_HAS_AUDIO  2
#define MCI_GETDEVCAPS_HAS_VIDEO  3
#define MCI_GETDEVCAPS_DEVICE_TYPE 4
#define MCI_GETDEVCAPS_USES_FILES 5
#define MCI_GETDEVCAPS_COMPOUND_DEVICE 6
#define MCI_GETDEVCAPS_CAN_EJECT 7
#define MCI_GETDEVCAPS_CAN_PLAY 8
#define MCI_GETDEVCAPS_CAN_SAVE 9
#define MCI_SET_DOOR_OPEN   0x100
#define MCI_SET_DOOR_CLOSED 0x200
#define MCI_SET_TIME_FORMAT 0x400
#define MCI_SET_AUDIO       0x800
#define MCI_SET_VIDEO       0x1000
#define MCI_SET_ON          0x2000
#define MCI_SET_OFF         0x4000
#define MCI_SET_AUDIO_LEFT  1
#define MCI_SET_AUDIO_RIGHT 2
#define MCI_FROM 4
#define MCI_TO 8
#define MCI_NOTIFY 1
#define MCI_WAIT 2
#define MCI_SEEK_TO_START 0x100
#define MCI_SEEK_TO_END 0x200
#define MCI_FORMAT_MILLISECONDS 0
#define MCI_FORMAT_MSF 2
#define MCI_FORMAT_TMSF 10
#define MCI_MODE_NOT_READY 524
#define MCI_MODE_STOP 525
#define MCI_MODE_PLAY 526
#define MCI_MODE_RECORD 527
#define MCI_MODE_SEEK 528
#define MCI_MODE_PAUSE 529
#define MCI_DEVTYPE_CD_AUDIO 516
#define MCI_CDA_STATUS_TYPE_TRACK 0x4001
#define MCI_CDA_TRACK_AUDIO 0x400
#define MCI_CDA_TRACK_OTHER 0x401
#define MCIERR_UNRECOGNIZED_COMMAND 0x102
#define MCIERR_INVALID_DEVICE_ID 0x105
#define MCIERR_UNSUPPORTED_FUNCTION 0x10A
#define MCIERR_INVALID_DEVICE_NAME 0x106
#define MCIERR_MUST_USE_SHAREABLE 0x10F
#define MCIERR_OUT_OF_MEMORY 0x108
#define MCIERR_FLAGS_NOT_COMPATIBLE 0x10C

#define MUSIC_MAX_TRACKS 64
#define GOG_SAMPLE_RATE 44100.0
#define GOG_SECTOR_FRAMES 588.0       /* 44100 / 75 */
#define GOG_DATA_SECTORS 171390u      /* the I76 CD2 data track's length */
#define GOG_QUEUE_FRAMES 4096

/* disc track -> GOG file number: GOG's 3/15/16/17 are rotated. */
static const int g_disc_to_gog[MUSIC_MAX_TRACKS + 2] = {
    [2] = 2, [3] = 16, [4] = 4, [5] = 5, [6] = 6, [7] = 7, [8] = 8,
    [9] = 9, [10] = 10, [11] = 11, [12] = 12, [13] = 13, [14] = 14,
    [15] = 17, [16] = 15, [17] = 3,
};

enum { SRC_NONE, SRC_CDDA, SRC_GOG };

static int g_open;          /* device 1 is open */
static int g_format = MCI_FORMAT_TMSF;
static int g_mode = MCI_MODE_STOP;
static int g_src = SRC_NONE;
static int g_ntracks;
static uint32_t g_track_start[MUSIC_MAX_TRACKS + 2];
static uint32_t g_track_sectors[MUSIC_MAX_TRACKS + 1];
static int g_track_audio[MUSIC_MAX_TRACKS + 1];
static uint8_t g_vol[2] = { 255, 255 };

/* GOG MP3 state */
static char g_gog_path[MUSIC_MAX_TRACKS + 1][1024];
static mp3dec_ex_t g_dec;
static int g_dec_open;
static int g_dec_track;
static int g_dec_ch = 2;
static int g_dec_hz = 44100;
static uint64_t g_dec_total_src_frames;
static uint64_t g_dec_next_src;
static int16_t g_pcm[GOG_QUEUE_FRAMES * 2];
static uint32_t g_pcm_anchor;
static uint32_t g_pcm_frames;
static int g_gog_bad_track;
static double g_gog_at;     /* absolute 44.1 kHz frames from disc start */
static double g_gog_end;

static SDL_AudioDeviceID g_adev;
static SDL_AudioSpec g_aspec;
static int g_audio_tried;
static FILE *g_dump;

static int music_log_on(void) {
    const char *s = getenv("I76_MUSIC_LOG");
    return s && *s && strcmp(s, "0") != 0;
}

static void audio_lock(void) { if (g_adev) SDL_LockAudioDevice(g_adev); }
static void audio_unlock(void) { if (g_adev) SDL_UnlockAudioDevice(g_adev); }

/* ---- generic track table / time conversions ------------------------------- */

static int track_of_lba(uint32_t lba) {
    int t = 1;
    if (g_ntracks <= 0) return 1;
    while (t < g_ntracks && lba >= g_track_start[t + 1]) t++;
    return t;
}

static uint32_t cur_lba(void) {
    if (g_src == SRC_GOG) {
        double lba = g_gog_at / GOG_SECTOR_FRAMES;
        uint32_t lead = g_ntracks ? g_track_start[g_ntracks + 1] : 0;
        if (lba < 0) return 0;
        if (lba > (double)lead) return lead;
        return (uint32_t)lba;
    }
    if (g_src == SRC_CDDA) return cdda_pos();
    return 0;
}

static uint32_t tmsf_make(int track, uint32_t lba) {
    uint32_t base = (track >= 1 && track <= g_ntracks) ? g_track_start[track] : 0;
    uint32_t off = lba >= base ? lba - base : 0;
    uint32_t mm = off / 4500, ss = (off / 75) % 60, ff = off % 75;
    if (track < 1) track = 1;
    return ((uint32_t)track << 24) | (mm << 16) | (ss << 8) | ff;
}
static uint32_t msf_make(uint32_t lba) { return cdda_msf(lba); }
static uint32_t cur_fmt(uint32_t lba) {
    switch (g_format) {
    case MCI_FORMAT_MSF: return msf_make(lba);
    case MCI_FORMAT_TMSF: return tmsf_make(track_of_lba(lba), lba);
    case MCI_FORMAT_MILLISECONDS: return (lba * 1000u) / 75u;
    default: return lba;
    }
}
static uint32_t fmt_to_lba(uint32_t v) {
    switch (g_format) {
    case MCI_FORMAT_MSF: { uint32_t m = (v >> 16) & 0xff, s = (v >> 8) & 0xff, f = v & 0xff;
        uint32_t lba = (m * 60 + s) * 75 + f; return lba >= 150 ? lba - 150 : 0; }
    case MCI_FORMAT_TMSF: { uint32_t t = (v >> 24) & 0xff, m = (v >> 16) & 0xff, s = (v >> 8) & 0xff, f = v & 0xff;
        if (g_ntracks <= 0) return 0;
        if (t < 1) t = 1;
        if ((int)t > g_ntracks) t = (uint32_t)g_ntracks;
        return g_track_start[t] + (m * 60 + s) * 75 + f; }
    case MCI_FORMAT_MILLISECONDS: return v * 75u / 1000u;
    default: return v;
    }
}

/* ---- GOG MP3 decoding ----------------------------------------------------- */

static void gog_close_dec(void) {
    if (g_dec_open) { mp3dec_ex_close(&g_dec); g_dec_open = 0; }
    g_dec_track = 0;
    g_pcm_anchor = 0;
    g_pcm_frames = 0;
}

static int gog_open_track(int t, double abs_frame) {
    gog_close_dec();
    if (t < 1 || t > g_ntracks || !g_track_audio[t] || !g_gog_path[t][0]) return 0;
    if (mp3dec_ex_open(&g_dec, g_gog_path[t], MP3D_SEEK_TO_SAMPLE) != 0) return 0;
    g_dec_open = 1;
    g_dec_track = t;
    g_dec_ch = g_dec.info.channels > 0 ? g_dec.info.channels : 2;
    g_dec_hz = g_dec.info.hz > 0 ? g_dec.info.hz : 44100;
    g_dec_total_src_frames = g_dec.samples / (uint64_t)g_dec_ch;
    double off441 = abs_frame - (double)g_track_start[t] * GOG_SECTOR_FRAMES;
    if (off441 < 0) off441 = 0;
    double off_src = off441 * (double)g_dec_hz / GOG_SAMPLE_RATE;
    uint64_t target = (uint64_t)off_src;
    if (target > g_dec_total_src_frames) target = g_dec_total_src_frames;
    if (target && mp3dec_ex_seek(&g_dec, target * (uint64_t)g_dec_ch) != 0) {
        gog_close_dec();
        return 0;
    }
    g_dec_next_src = target;
    g_pcm_anchor = (uint32_t)target;
    g_pcm_frames = 0;
    return 1;
}

/* Make the decoded queue cover source frames [ws .. we] (we inclusive). */
static int gog_ensure(uint32_t ws, uint32_t we) {
    if (!g_dec_open || ws >= g_dec_total_src_frames) return 0;
    if (we >= g_dec_total_src_frames) we = (uint32_t)g_dec_total_src_frames - 1;
    if (g_pcm_frames && ws >= g_pcm_anchor && ws < g_pcm_anchor + g_pcm_frames) {
        uint32_t skip = ws - g_pcm_anchor;
        if (skip) {
            memmove(g_pcm, g_pcm + (size_t)skip * g_dec_ch,
                    (size_t)(g_pcm_frames - skip) * g_dec_ch * sizeof(int16_t));
            g_pcm_anchor = ws;
            g_pcm_frames -= skip;
        }
    } else if (g_pcm_frames && ws == g_pcm_anchor + g_pcm_frames) {
        g_pcm_anchor = ws;
        g_pcm_frames = 0;
    } else if (g_pcm_frames == 0 && ws == g_dec_next_src) {
        g_pcm_anchor = ws;
    } else {
        if (mp3dec_ex_seek(&g_dec, (uint64_t)ws * g_dec_ch) != 0) return 0;
        g_dec_next_src = ws;
        g_pcm_anchor = ws;
        g_pcm_frames = 0;
    }
    while (g_pcm_anchor + g_pcm_frames <= we && g_pcm_frames < GOG_QUEUE_FRAMES) {
        uint32_t have = g_pcm_frames;
        size_t cap = (size_t)(GOG_QUEUE_FRAMES - have) * g_dec_ch;
        size_t got = mp3dec_ex_read(&g_dec, g_pcm + (size_t)have * g_dec_ch, cap);
        uint32_t nf = (uint32_t)(got / g_dec_ch);
        if (!nf) break;
        g_pcm_frames += nf;
        g_dec_next_src += nf;
    }
    return we < g_pcm_anchor + g_pcm_frames;
}

static int gog_pcm_pair(uint32_t idx, int16_t *l0, int16_t *r0, int16_t *l1, int16_t *r1) {
    if (!g_dec_open || idx >= g_dec_total_src_frames) return 0;
    uint32_t we = (idx + 1 < g_dec_total_src_frames) ? idx + 1 : idx;
    if (!gog_ensure(idx, we)) return 0;
    uint32_t si = idx - g_pcm_anchor;
    if (si >= g_pcm_frames) return 0;
    const int16_t *p = g_pcm + (size_t)si * g_dec_ch;
    if (g_dec_ch >= 2) { *l0 = p[0]; *r0 = p[1]; }
    else { *l0 = *r0 = p[0]; }
    if (we == idx) { *l1 = *l0; *r1 = *r0; return 1; }
    /* sample idx+1 is usually adjacent in the queue, but a refill may have
       dropped idx; gog_ensure kept ws=idx so it is still queued. */
    uint32_t si1 = idx + 1 - g_pcm_anchor;
    if (si1 >= g_pcm_frames) {
        if (!gog_ensure(idx + 1, idx + 1)) { *l1 = *l0; *r1 = *r0; return 1; }
        si1 = idx + 1 - g_pcm_anchor;
        if (si1 >= g_pcm_frames) { *l1 = *l0; *r1 = *r0; return 1; }
    }
    const int16_t *q = g_pcm + (size_t)si1 * g_dec_ch;
    if (g_dec_ch >= 2) { *l1 = q[0]; *r1 = q[1]; }
    else { *l1 = *r1 = q[0]; }
    return 1;
}

static void gog_mix(int16_t *out, int frames, int rate) {
    if (g_mode != MCI_MODE_PLAY || g_src != SRC_GOG || rate <= 0) return;
    double step = GOG_SAMPLE_RATE / (double)rate;
    uint32_t lead = g_ntracks ? g_track_start[g_ntracks + 1] : 0;
    double lead_f = (double)lead * GOG_SECTOR_FRAMES;
    for (int i = 0; i < frames; i++) {
        if (g_gog_at >= g_gog_end || g_gog_at >= lead_f) {
            g_mode = MCI_MODE_STOP;
            gog_close_dec();
            break;
        }
        uint32_t lba = (uint32_t)(g_gog_at / GOG_SECTOR_FRAMES);
        int t = track_of_lba(lba);
        if (t >= 1 && t <= g_ntracks && g_track_audio[t]) {
            if (g_dec_track != t && g_gog_bad_track != t) {
                if (!gog_open_track(t, g_gog_at)) {
                    g_gog_bad_track = t;
                    g_gog_at += step;
                    continue;
                }
            }
            if (g_dec_track == t) {
                double off441 = g_gog_at - (double)g_track_start[t] * GOG_SECTOR_FRAMES;
                if (off441 < 0) off441 = 0;
                double sf = off441 * (double)g_dec_hz / GOG_SAMPLE_RATE;
                uint32_t i0 = (uint32_t)sf;
                double frac = sf - (double)i0;
                int16_t l0, r0, l1, r1;
                if (gog_pcm_pair(i0, &l0, &r0, &l1, &r1)) {
                    int l = (int)((double)l0 + ((double)l1 - (double)l0) * frac);
                    int r = (int)((double)r0 + ((double)r1 - (double)r0) * frac);
                    l = l * g_vol[0] / 255;
                    r = r * g_vol[1] / 255;
                    int ol = out[i * 2] + l, or = out[i * 2 + 1] + r;
                    out[i * 2] = (int16_t)(ol > 32767 ? 32767 : ol < -32768 ? -32768 : ol);
                    out[i * 2 + 1] = (int16_t)(or > 32767 ? 32767 : or < -32768 ? -32768 : or);
                }
            }
        }
        g_gog_at += step;
    }
}

static void audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    memset(stream, 0, (size_t)len);
    int frames = len / 4;
    if (g_src == SRC_CDDA) {
        cdda_mix((int16_t *)stream, frames, g_aspec.freq);
        if (g_mode == MCI_MODE_PLAY && !cdda_playing()) g_mode = MCI_MODE_STOP;
    } else if (g_src == SRC_GOG) {
        if (g_mode == MCI_MODE_PLAY) gog_mix((int16_t *)stream, frames, g_aspec.freq);
    }
    if (g_dump) fwrite(stream, 1, (size_t)len, g_dump);
}

static void audio_ensure(void) {
    if (g_adev || g_audio_tried) return;
    g_audio_tried = 1;
    if (getenv("I76_NO_CD_AUDIO")) return;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[mci] SDL audio init: %s\n", SDL_GetError());
        return;
    }
    SDL_AudioSpec want;
    memset(&want, 0, sizeof want);
    want.freq = 44100; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 4096;
    want.callback = audio_cb;
    g_adev = SDL_OpenAudioDevice(NULL, 0, &want, &g_aspec, 0);
    if (!g_adev) { fprintf(stderr, "[mci] SDL_OpenAudioDevice: %s\n", SDL_GetError()); return; }
    const char *dump = getenv("I76_MUSIC_DUMP");
    if (dump && *dump) {
        g_dump = fopen(dump, "wb");
        if (g_dump) { setvbuf(g_dump, NULL, _IONBF, 0); if (i76_verbose) fprintf(stderr, "[mci] dumping music PCM to %s\n", dump); }
    }
    SDL_PauseAudioDevice(g_adev, 0);
}

/* ---- music source setup --------------------------------------------------- */

static int gog_file_path(const char *dir, int file_no, char *out, size_t n) {
    int r = snprintf(out, n, "%s/%d.mp3", dir, file_no);
    return r > 0 && (size_t)r < n;
}

static int gog_dir_has_all(const char *dir) {
    char path[1024];
    for (int t = 2; t <= 17; t++) {
        if (!gog_file_path(dir, g_disc_to_gog[t], path, sizeof path)) return 0;
        FILE *f = fopen(path, "rb");
        if (!f) return 0;
        fclose(f);
    }
    return 1;
}

static int gog_detect_dir(const char *game, char *out, size_t n) {
    const char *env = getenv("I76_MUSIC_DIR");
    if (env && *env) {
        char abs[PATH_MAX];
        if (realpath(env, abs) && gog_dir_has_all(abs)) { snprintf(out, n, "%s", abs); return 1; }
        if (gog_dir_has_all(env)) { snprintf(out, n, "%s", env); return 1; }
        return 0;
    }
    static const char *const subs[] = { "music", "MUSIC", "app/music" };
    char cand[PATH_MAX];
    for (int i = 0; i < (int)(sizeof subs / sizeof subs[0]); i++) {
        snprintf(cand, sizeof cand, "%s/%s", game ? game : ".", subs[i]);
        if (gog_dir_has_all(cand)) {
            char abs[PATH_MAX];
            snprintf(out, n, "%s", realpath(cand, abs) ? abs : cand);
            return 1;
        }
    }
    return 0;
}

static int gog_scan_track(const char *path, uint32_t *sectors) {
    mp3dec_ex_t dec;
    if (mp3dec_ex_open(&dec, path, MP3D_SEEK_TO_SAMPLE) != 0) return 0;
    int ch = dec.info.channels > 0 ? dec.info.channels : 2;
    int hz = dec.info.hz > 0 ? dec.info.hz : 44100;
    uint64_t frames = dec.samples / (uint64_t)ch;
    double f441 = (double)frames * GOG_SAMPLE_RATE / (double)hz;
    uint32_t sec = (uint32_t)(f441 / GOG_SECTOR_FRAMES + 0.5);
    if (!sec) sec = 1;
    *sectors = sec;
    mp3dec_ex_close(&dec);
    return 1;
}

static int music_init_gog(const char *game) {
    char dir[PATH_MAX];
    if (!gog_detect_dir(game, dir, sizeof dir)) return 0;
    uint32_t sectors[MUSIC_MAX_TRACKS + 1];
    char paths[MUSIC_MAX_TRACKS + 1][1024];
    memset(sectors, 0, sizeof sectors);
    memset(paths, 0, sizeof paths);
    sectors[1] = GOG_DATA_SECTORS;
    for (int t = 2; t <= 17; t++) {
        if (!gog_file_path(dir, g_disc_to_gog[t], paths[t], sizeof paths[t])) return 0;
        if (!gog_scan_track(paths[t], &sectors[t])) {
            fprintf(stderr, "[mci] cannot decode GOG music file %s\n", paths[t]);
            return 0;
        }
    }
    g_ntracks = 17;
    uint32_t lba = 0;
    for (int t = 1; t <= g_ntracks; t++) {
        g_track_start[t] = lba;
        g_track_sectors[t] = sectors[t];
        g_track_audio[t] = t != 1;
        memcpy(g_gog_path[t], paths[t], sizeof g_gog_path[t]);
        lba += sectors[t];
    }
    g_track_start[g_ntracks + 1] = lba;
    g_src = SRC_GOG;
    g_mode = MCI_MODE_STOP;
    g_gog_at = g_gog_end = 0;
    g_gog_bad_track = 0;
    if (i76_verbose)
        fprintf(stderr, "[mci] GOG MP3 music: 16 tracks from %s (disc->file: 3->16, 15->17, 16->15, 17->3)\n", dir);
    return 1;
}

static int music_init_cdda(const char *cue) {
    if (!cue || !cdda_open(cue)) return 0;
    int n = cdda_tracks();
    if (n < 1) return 0;
    if (n > MUSIC_MAX_TRACKS) n = MUSIC_MAX_TRACKS;
    g_ntracks = n;
    for (int t = 1; t <= n; t++) {
        g_track_start[t] = cdda_track_start(t);
        g_track_audio[t] = cdda_track_audio(t);
    }
    g_track_start[n + 1] = cdda_track_start(n + 1);
    for (int t = 1; t <= n; t++) g_track_sectors[t] = g_track_start[t + 1] - g_track_start[t];
    g_src = SRC_CDDA;
    g_mode = MCI_MODE_STOP;
    if (i76_verbose)
        fprintf(stderr, "[mci] CD audio: %d tracks from %s\n", n, cue);
    return 1;
}

void i76_mci_init(const char *game, const char *cue) {
    const char *force = getenv("I76_MUSIC");
    int want_gog = 0, want_cd = 0, want_off = 0;
    if (force && *force) {
        if (!strcasecmp(force, "gog") || !strcasecmp(force, "mp3")) want_gog = 1;
        else if (!strcasecmp(force, "cd") || !strcasecmp(force, "cdda") || !strcasecmp(force, "cue")) want_cd = 1;
        else if (!strcasecmp(force, "off") || !strcasecmp(force, "none")) want_off = 1;
    }
    if (want_off) {
        if (i76_verbose) fprintf(stderr, "[mci] music disabled (I76_MUSIC=%s)\n", force);
        return;
    }
    if (want_gog) {
        if (!music_init_gog(game)) {
            fprintf(stderr, "[mci] GOG music requested but no complete music/2..17.mp3 set was found\n");
        }
        return;
    }
    if (want_cd) {
        if (!music_init_cdda(cue)) {
            fprintf(stderr, "[mci] CD audio requested but no usable CUE image was found (%s)\n", cue ? cue : "none");
        }
        return;
    }
    /* Default: an explicit I76_CD_CUE wins; otherwise prefer the GOG MP3s
       beside the game, then fall back to the BIN/CUE image. */
    if (getenv("I76_CD_CUE") && music_init_cdda(cue)) return;
    if (music_init_gog(game)) return;
    if (music_init_cdda(cue)) return;
    if (i76_verbose)
        fprintf(stderr, "[mci] no music source (no music/*.mp3 and no usable %s)\n", cue ? cue : "CUE");
}

/* ---- MCI command interface ------------------------------------------------ */

static void m_mciSendCommandA(void) {   /* (dev, msg, flags, params) */
    uint32_t dev = A32(0), msg = A32(1), flags = A32(2), parms = A32(3);
    uint32_t ret = 0;
    (void)dev;
    switch (msg) {
    case MCI_SYSINFO: {
        if (i76_verbose) fprintf(stderr, "[mci] SYSINFO flags=%X parms=%X\n", flags, parms);
        if (parms) {
            /* MCI_SYSINFO_PARMS: dwCallback(0), lpstrReturn(4), dwRetSize(8), dwNumber(12), wDeviceType(16) */
            if (flags & 0x100) {            /* MCI_SYSINFO_QUANTITY: a DWORD count at lpstrReturn */
                if (MEM32(parms + 4)) MEM32(MEM32(parms + 4)) = 2;
                if (i76_verbose) fprintf(stderr, "[mci]   count -> 2\n");
                ret = 0;
            } else if (flags & 0x400) {     /* MCI_SYSINFO_NAME */
                uint32_t buf = MEM32(parms + 4), sz = MEM32(parms + 8), num = MEM32(parms + 12);
                if (buf && sz) snprintf((char *)hle_ptr(buf), sz, "%s", "cdaudio");
                if (i76_verbose) fprintf(stderr, "[mci]   name[%u] -> cdaudio\n", num);
                ret = 0;
            } else ret = 0;
        }
        break;
    }
    case MCI_OPEN: {
        /* MCI_OPEN_PARMS: dwCallback, wDeviceID, lpstrDeviceType, lpstrElementName, lpstrAlias */
        const char *type = parms && MEM32(parms + 8) ? (const char *)hle_ptr(MEM32(parms + 8)) : "";
        if (i76_verbose) fprintf(stderr, "[mci] OPEN flags=%X type=\"%s\"\n", flags, type ? type : "");
        if (!type || !*type || strcasecmp(type, "cdaudio")) {
            /* a CD-ROM drive (e.g. "D:") or unknown */
            if (type && (type[1] == ':' || !strcasecmp(type, "cdrom"))) { g_open = 1; if (parms) MEM32(parms + 4) = 1; ret = 0; }
            else ret = MCIERR_INVALID_DEVICE_NAME;
            break;
        }
        g_open = 1;
        if (parms) MEM32(parms + 4) = 1;
        ret = 0;
        break;
    }
    case MCI_CLOSE:
        audio_lock();
        if (g_src == SRC_CDDA) {
            if (cdda_playing()) cdda_stop();
            cdda_stop();
            cdda_play(0, 0);
        } else if (g_src == SRC_GOG) {
            gog_close_dec();
            g_gog_at = g_gog_end = 0;
            g_gog_bad_track = 0;
        }
        g_mode = MCI_MODE_STOP;
        audio_unlock();
        g_open = 0;
        if (music_log_on()) fprintf(stderr, "[mci] CLOSE\n");
        ret = 0;
        break;
    case MCI_SET: {
        if (i76_verbose) fprintf(stderr, "[mci] SET flags=%X\n", flags);
        if (flags & (MCI_SET_DOOR_OPEN | MCI_SET_DOOR_CLOSED)) { ret = MCIERR_UNSUPPORTED_FUNCTION; break; }
        if ((flags & MCI_SET_TIME_FORMAT) && parms) g_format = (int)MEM32(parms + 4);
        ret = 0;
        break;
    }
    case MCI_STATUS: {
        uint32_t item = parms ? MEM32(parms + 8) : 0;        /* dwItem */
        uint32_t track = parms ? MEM32(parms + 12) : 0;      /* dwTrack */
        int use_track = (flags & MCI_TRACK) != 0;
        uint32_t out = 0;
        if (i76_verbose) fprintf(stderr, "[mci] STATUS flags=%X item=%X track=%u\n", flags, item, track);
        audio_lock();
        if (item == MCI_STATUS_NUMBER_OF_TRACKS) out = (uint32_t)g_ntracks;
        else if (item == MCI_STATUS_CURRENT_TRACK) {
            uint32_t lba = cur_lba();
            out = (g_mode == MCI_MODE_STOP && lba == 0) ? 1 : (uint32_t)track_of_lba(lba);
        } else if (item == MCI_STATUS_MODE) {
            int mode = g_mode;
            if (g_src == SRC_NONE || g_ntracks <= 0) mode = MCI_MODE_STOP;
            else if (mode == MCI_MODE_PLAY) {
                if (g_src == SRC_CDDA) { if (!cdda_playing()) mode = MCI_MODE_STOP; }
                else if (g_src == SRC_GOG && g_gog_at >= g_gog_end) mode = MCI_MODE_STOP;
            }
            out = (uint32_t)mode;
        } else if (item == MCI_STATUS_MEDIA_PRESENT) out = g_ntracks > 0 ? 1 : 0;
        else if (item == MCI_STATUS_READY) out = 1;
        else if (item == MCI_STATUS_TIME_FORMAT) out = (uint32_t)g_format;
        else if (item == MCI_STATUS_POSITION) {
            if (use_track && track) {
                int t = (int)track;
                if (t < 1) t = 1;
                if (t > g_ntracks) t = g_ntracks;
                if (g_ntracks <= 0) out = 0;
                else if (g_format == MCI_FORMAT_TMSF) out = (uint32_t)t << 24;
                else out = cur_fmt(g_track_start[t]);
            } else {
                out = cur_fmt(cur_lba());
            }
        } else if (item == MCI_STATUS_LENGTH) {
            int t = use_track && track ? (int)track : track_of_lba(cur_lba());
            if (t < 1) t = 1;
            if (t > g_ntracks) t = g_ntracks;
            uint32_t len = g_ntracks > 0 ? g_track_sectors[t] : 0;
            if (g_format == MCI_FORMAT_TMSF) {
                out = ((uint32_t)t << 24) | ((len / 4500) << 16) | (((len / 75) % 60) << 8) | (len % 75);
            } else if (g_format == MCI_FORMAT_MSF) {
                uint32_t secs = len / 75;
                out = ((secs / 60) << 16) | ((secs % 60) << 8);
            } else if (g_format == MCI_FORMAT_MILLISECONDS) out = len * 1000u / 75u;
            else out = len;
        } else if (item == MCI_CDA_STATUS_TYPE_TRACK) {
            int t = use_track && track ? (int)track : 1;
            if (t < 1 || t > g_ntracks) out = MCI_CDA_TRACK_OTHER;
            else out = g_track_audio[t] ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
        }
        if (flags & MCI_STATUS_START) out = cur_fmt(0);
        audio_unlock();
        if (parms) MEM32(parms + 4) = out;
        ret = 0;
        break;
    }
    case MCI_PLAY: {
        uint32_t raw_from = parms ? MEM32(parms + 4) : 0;
        uint32_t raw_to = parms ? MEM32(parms + 8) : 0;
        if (i76_verbose) fprintf(stderr, "[mci] PLAY flags=%X from=%X to=%X\n", flags, raw_from, raw_to);
        if (g_ntracks <= 0) { g_mode = MCI_MODE_STOP; ret = 0; break; }
        uint32_t lead = g_track_start[g_ntracks + 1];
        uint32_t from = (flags & MCI_FROM) ? fmt_to_lba(raw_from) : cur_lba();
        uint32_t to = (flags & MCI_TO) ? fmt_to_lba(raw_to) : lead;
        if (from > lead) from = lead;
        if (to > lead || to <= from) to = lead;
        audio_ensure();
        audio_lock();
        if (g_src == SRC_CDDA) {
            cdda_play(from, to - from);
        } else if (g_src == SRC_GOG) {
            gog_close_dec();
            g_gog_bad_track = 0;
            g_gog_at = (double)from * GOG_SECTOR_FRAMES;
            g_gog_end = (double)to * GOG_SECTOR_FRAMES;
        }
        g_mode = (to > from) ? MCI_MODE_PLAY : MCI_MODE_STOP;
        if (g_mode == MCI_MODE_PLAY && g_src == SRC_GOG) {
            int t = track_of_lba(from);
            if (g_track_audio[t]) {
                if (!gog_open_track(t, (double)from * GOG_SECTOR_FRAMES)) g_gog_bad_track = t;
            }
        }
        uint32_t from_t = track_of_lba(from), to_t = track_of_lba(to > 0 ? to - 1 : 0);
        audio_unlock();
        if (music_log_on()) {
            fprintf(stderr, "[mci] PLAY %s: lba %u..%u (track %u..%u, %u sectors)",
                    g_src == SRC_GOG ? "gog" : "cdda", from, to, from_t, to_t, to > from ? to - from : 0);
            if (g_src == SRC_GOG && from_t <= g_ntracks && g_gog_path[from_t][0])
                fprintf(stderr, " file %s", g_gog_path[from_t]);
            fprintf(stderr, "\n");
        }
        ret = 0;
        break;
    }
    case MCI_STOP:
        audio_lock();
        if (g_src == SRC_CDDA) {
            if (cdda_playing()) cdda_stop();
            cdda_stop();
        } else if (g_src == SRC_GOG) {
            gog_close_dec();
        }
        g_mode = MCI_MODE_STOP;
        audio_unlock();
        if (music_log_on()) fprintf(stderr, "[mci] STOP\n");
        ret = 0;
        break;
    case MCI_PAUSE:
        audio_lock();
        if (g_mode == MCI_MODE_PLAY) {
            if (g_src == SRC_CDDA) cdda_stop();
            g_mode = MCI_MODE_PAUSE;
        }
        audio_unlock();
        if (music_log_on()) fprintf(stderr, "[mci] PAUSE\n");
        ret = 0;
        break;
    case MCI_RESUME:
        audio_lock();
        if (g_mode == MCI_MODE_PAUSE) {
            if (g_src == SRC_CDDA) cdda_resume();
            g_mode = MCI_MODE_PLAY;
        }
        audio_unlock();
        if (music_log_on()) fprintf(stderr, "[mci] RESUME\n");
        ret = 0;
        break;
    case MCI_SEEK: {
        if (g_ntracks <= 0) { ret = 0; break; }
        uint32_t to = 0;
        if (flags & MCI_SEEK_TO_START) to = 0;
        else if (flags & MCI_SEEK_TO_END) to = g_track_start[g_ntracks + 1];
        else to = fmt_to_lba(parms ? MEM32(parms + 4) : 0);
        audio_lock();
        if (g_src == SRC_CDDA) {
            cdda_play(to, 0);
        } else if (g_src == SRC_GOG) {
            gog_close_dec();
            g_gog_bad_track = 0;
            g_gog_at = g_gog_end = (double)to * GOG_SECTOR_FRAMES;
        }
        g_mode = MCI_MODE_STOP;
        audio_unlock();
        if (music_log_on()) fprintf(stderr, "[mci] SEEK -> lba %u\n", to);
        ret = 0;
        break;
    }
    case MCI_GETDEVCAPS: {
        uint32_t item = parms ? MEM32(parms + 8) : 0;
        uint32_t out = 0;
        switch (item) {
        case MCI_GETDEVCAPS_CAN_PLAY: out = 1; break;
        case MCI_GETDEVCAPS_HAS_AUDIO: out = 1; break;
        case MCI_GETDEVCAPS_DEVICE_TYPE: out = MCI_DEVTYPE_CD_AUDIO; break;
        case MCI_GETDEVCAPS_CAN_EJECT: out = 0; break;
        case MCI_GETDEVCAPS_USES_FILES: out = 0; break;
        case MCI_GETDEVCAPS_COMPOUND_DEVICE: out = 0; break;
        default: out = 0;
        }
        if (parms) MEM32(parms + 4) = out;
        ret = 0;
        break;
    }
    case MCI_INFO: {
        uint32_t item = parms ? MEM32(parms + 8) : 0;
        char *out = parms && MEM32(parms + 4) ? (char *)hle_ptr(MEM32(parms + 4)) : NULL;
        if (i76_verbose) fprintf(stderr, "[mci] INFO flags=%X item=%X\n", flags, item);
        /* MCI_INFO_PARMS: dwCallback(0), lpstrReturn(4), dwRetSize(8) */
        uint32_t sz = parms ? MEM32(parms + 8) : 0;
        if (out && sz) snprintf(out, sz, "CD Audio");
        ret = 0;
        break;
    }
    default: ret = MCIERR_UNRECOGNIZED_COMMAND; break;
    }
    RET(ret, 4);
}

static void m_mciGetErrorStringA(void) {   /* (code, buf, size) */
    char *out = ASTR(1); uint32_t n = A32(2);
    if (out && n) snprintf(out, n, "MCI error %u", A32(0));
    RET(1, 3);
}

const win32hle_shim i76_mci_shims[] = {
    { "mciSendCommandA", m_mciSendCommandA },
    { "mciGetErrorStringA", m_mciGetErrorStringA },
    { NULL, NULL }
};
