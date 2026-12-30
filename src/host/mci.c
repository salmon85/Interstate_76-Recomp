/*
 * mci.c - the CD-audio MCI device (mciSendCommandA) on pcrecomp's cdda,
 * reading the user's own I76_CD2 BIN/CUE; and the CD's audio out through an
 * SDL audio device of its own (win32hle's DirectSound owns the game's
 * samples).
 *
 * The game opens the CD audio device at start-up (MCI_SYSINFO count,
 * MCI_OPEN "cdaudio"), builds its track table from MCI_STATUS queries, uses
 * MCI_STATUS for the CD-present check, and plays/loops tracks by TMSF.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <SDL.h>

#include "win32hle.h"
#include "cdda.h"
#include "i76.h"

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

static int g_open;          /* device 1 is open */
static int g_format = MCI_FORMAT_TMSF;
static uint32_t g_cur_track = 1;
static uint32_t g_from, g_to;   /* lba range of the current play */
static int g_playing;

static SDL_AudioDeviceID g_adev;
static SDL_AudioSpec g_aspec;
static int g_audio_tried;

static void audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    memset(stream, 0, (size_t)len);
    cdda_mix((int16_t *)stream, len / 4, g_aspec.freq);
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
    SDL_PauseAudioDevice(g_adev, 0);
}

void i76_mci_init(const char *cue) {
    if (cue && cdda_open(cue)) {
        if (i76_verbose)
            fprintf(stderr, "[mci] CD audio: %d tracks from %s\n", cdda_tracks(), cue);
    } else if (i76_verbose) {
        fprintf(stderr, "[mci] no CD audio disc (%s)\n", cue ? cue : "none");
    }
}

/* ---- time conversions ----------------------------------------------------- */
/* In cdda's table: track 1 is the data track (if any); audio tracks follow.
 * MCI's track numbers count from the first audio track? Windows reports all
 * tracks; this game indexes the table it builds from track 1. */
static uint32_t tmsf_make(int track, uint32_t lba) {
    uint32_t base = cdda_track_start(track);
    uint32_t off = lba >= base ? lba - base : 0;
    uint32_t mm = off / 4500, ss = (off / 75) % 60, ff = off % 75;
    return ((uint32_t)track << 24) | (mm << 16) | (ss << 8) | ff;
}
static uint32_t msf_make(uint32_t lba) { return cdda_msf(lba); }
static uint32_t cur_fmt(uint32_t lba) {
    switch (g_format) {
    case MCI_FORMAT_MSF: return msf_make(lba);
    case MCI_FORMAT_TMSF: return tmsf_make(cdda_track_of(lba), lba);
    case MCI_FORMAT_MILLISECONDS: return (lba * 1000u) / 75u;
    default: return lba;
    }
}
static uint32_t fmt_to_lba(uint32_t v) {
    switch (g_format) {
    case MCI_FORMAT_MSF: { uint32_t m = (v >> 16) & 0xff, s = (v >> 8) & 0xff, f = v & 0xff;
        uint32_t lba = (m * 60 + s) * 75 + f; return lba >= 150 ? lba - 150 : 0; }
    case MCI_FORMAT_TMSF: { uint32_t t = (v >> 24) & 0xff, m = (v >> 16) & 0xff, s = (v >> 8) & 0xff, f = v & 0xff;
        if (t < 1) t = 1;
        if ((int)t > cdda_tracks()) t = (uint32_t)cdda_tracks();
        return cdda_track_start((int)t) + (m * 60 + s) * 75 + f; }
    case MCI_FORMAT_MILLISECONDS: return v * 75u / 1000u;
    default: return v;
    }
}

static void m_mciSendCommandA(void) {   /* (dev, msg, flags, params) */
    uint32_t dev = A32(0), msg = A32(1), flags = A32(2), parms = A32(3);
    uint32_t ret = 0;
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
    case MCI_CLOSE: g_open = 0; cdda_stop(); g_playing = 0; ret = 0; break;
    case MCI_SET: {
        if (i76_verbose) fprintf(stderr, "[mci] SET flags=%X\n", flags);
        if (flags & MCI_SET_TIME_FORMAT) { g_format = (int)MEM32(parms + 4); }
        ret = (flags & (MCI_SET_DOOR_OPEN | MCI_SET_DOOR_CLOSED)) ? MCIERR_UNSUPPORTED_FUNCTION : 0;
        if (flags & MCI_SET_TIME_FORMAT) ret = 0;
        break;
    }
    case MCI_STATUS: {
        uint32_t item = MEM32(parms + 8);        /* dwItem */
        uint32_t track = MEM32(parms + 12);      /* dwTrack */
        uint32_t out = 0;
        if (i76_verbose) fprintf(stderr, "[mci] STATUS flags=%X item=%X track=%u\n", flags, item, track);
        if (item == MCI_STATUS_NUMBER_OF_TRACKS) out = (uint32_t)cdda_tracks();
        else if (item == MCI_STATUS_CURRENT_TRACK) out = cdda_playing() || cdda_pos() ? (uint32_t)cdda_track_of(cdda_pos()) : 1;
        else if (item == MCI_STATUS_MODE) out = cdda_playing() ? MCI_MODE_PLAY : MCI_MODE_STOP;
        else if (item == MCI_STATUS_MEDIA_PRESENT) out = cdda_tracks() > 0 ? 1 : 0;
        else if (item == MCI_STATUS_READY) out = 1;
        else if (item == MCI_STATUS_TIME_FORMAT) out = (uint32_t)g_format;
        else if (item == MCI_STATUS_POSITION) out = cur_fmt(cdda_playing() || cdda_pos() ? cdda_pos() : 0);
        else if (item == MCI_STATUS_LENGTH) {
            int t = track ? (int)track : (int)cdda_track_of(cdda_playing() || cdda_pos() ? cdda_pos() : 0);
            if (t < 1) t = 1;
            uint32_t start = cdda_track_start(t), end = cdda_track_start(t + 1);
            if (g_format == MCI_FORMAT_TMSF) {
                uint32_t len = end - start;
                out = ((uint32_t)t << 24) | ((len / 4500) << 16) | (((len / 75) % 60) << 8) | (len % 75);
            } else if (g_format == MCI_FORMAT_MSF) {
                uint32_t secs = (end - start) / 75;
                out = ((secs / 60) << 16) | ((secs % 60) << 8);
            } else if (g_format == MCI_FORMAT_MILLISECONDS) out = (end - start) * 1000u / 75u;
            else out = end - start;
        }
        else if (item == MCI_CDA_STATUS_TYPE_TRACK) {
            int t = track ? (int)track : 1;
            out = cdda_track_audio(t) ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
        }
        else if (flags & MCI_STATUS_START) out = cur_fmt(0);
        if (parms) MEM32(parms + 4) = out;
        ret = 0;
        break;
    }
    case MCI_PLAY: {
        if (i76_verbose) fprintf(stderr, "[mci] PLAY flags=%X from=%X to=%X\n", flags,
                                 parms ? MEM32(parms + 4) : 0, parms ? MEM32(parms + 8) : 0);
        uint32_t from = 0, to = 0;
        if (flags & MCI_FROM) from = fmt_to_lba(MEM32(parms + 4));
        if (flags & MCI_TO) to = fmt_to_lba(MEM32(parms + 8));
        if (!to) to = cdda_track_start(cdda_tracks() + 1);
        if (to <= from) to = from + 1;
        g_from = from; g_to = to; g_playing = 1;
        audio_ensure();
        cdda_play(from, to - from);
        ret = 0;
        break;
    }
    case MCI_STOP: cdda_stop(); g_playing = 0; ret = 0; break;
    case MCI_PAUSE: cdda_stop(); g_playing = 0; ret = 0; break;
    case MCI_RESUME: cdda_resume(); g_playing = 1; ret = 0; break;
    case MCI_SEEK: {
        uint32_t to = 0;
        if (flags & MCI_SEEK_TO_START) to = 0;
        else if (flags & MCI_SEEK_TO_END) to = cdda_track_start(cdda_tracks() + 1);
        else to = fmt_to_lba(MEM32(parms + 4));
        cdda_play(to, 0);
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
        uint32_t sz = parms ? MEM32(parms + 12) : 0;      /* dwRetSize at offset 12? see note */
        if (i76_verbose) fprintf(stderr, "[mci] INFO flags=%X item=%X\n", flags, item);
        /* MCI_INFO_PARMS: dwCallback(0), lpstrReturn(4), dwRetSize(8) */
        sz = parms ? MEM32(parms + 8) : 0;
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
