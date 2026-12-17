/* Disc images: CHD, CUE/BIN and plain ISO behind one sector interface. */
#include "disc.h"
#include "hal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    hal_file_t *f;      /* CUE/BIN and ISO */
    s64   file_offset;  /* of the first stored sector */
    int   sector_size;  /* 2352 or 2048 as stored */
    u32   stored_fad;   /* disc position of the first stored sector */
    u32   chd_frame;    /* CHD */
} source_t;

struct disc {
    chd_t *chd;
    hal_file_t *files[DISC_MAX_TRACKS];
    int    nfiles;
    int    ntracks;
    disc_track_t track[DISC_MAX_TRACKS];
    source_t     src[DISC_MAX_TRACKS];
    u32    leadout;
};

s64 disc_preload(disc_t *d)
{
    if (!d)
        return 0;
    s64 n = chd_preload(d->chd);
    for (int i = 0; i < d->nfiles; i++)
        if (hal_file_preload(d->files[i]))
            n += hal_file_size(d->files[i]);
    return n;
}

int disc_track_count(const disc_t *d) { return d->ntracks; }
u32 disc_leadout_fad(const disc_t *d) { return d->leadout; }

const disc_track_t *disc_track(const disc_t *d, int index)
{
    return index >= 0 && index < d->ntracks ? &d->track[index] : NULL;
}

void disc_close(disc_t *d)
{
    if (!d)
        return;
    chd_close(d->chd);
    for (int i = 0; i < d->nfiles; i++)
        hal_file_close(d->files[i]);
    free(d);
}

static bool has_ext(const char *path, const char *ext)
{
    size_t n = strlen(path), m = strlen(ext);
    if (n < m)
        return false;
    for (size_t i = 0; i < m; i++)
        if (tolower((unsigned char)path[n - m + i]) != ext[i])
            return false;
    return true;
}

/* ---- CHD ---------------------------------------------------------------- */

static bool open_chd(disc_t *d, const char *path, char *err, size_t errcap)
{
    u32 fad = 150, chd_frame = 0;
    char meta[256];

    d->chd = chd_open(path, err, errcap);
    if (!d->chd)
        return false;

    for (int i = 0; i < DISC_MAX_TRACKS; i++) {
        int num = 0, frames = 0, pregap = 0, postgap = 0;
        char type[32] = "", sub[32] = "", pgtype[32] = "", pgsub[32] = "";

        if (chd_metadata(d->chd, "CHT2", i, meta, sizeof meta)) {
            if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
                       &num, type, sub, &frames, &pregap, pgtype, pgsub, &postgap) < 4)
                break;
        } else if (chd_metadata(d->chd, "CHTR", i, meta, sizeof meta)) {
            if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &num, type, sub, &frames) < 4)
                break;
        } else {
            break;
        }

        disc_track_t *t = &d->track[d->ntracks];
        source_t *s = &d->src[d->ntracks];
        bool pregap_stored = pgtype[0] == 'V'; /* pregap sectors are part of FRAMES */

        t->number = num;
        t->audio = !strcmp(type, "AUDIO");
        if (!pregap_stored)
            fad += (u32)pregap;                /* a gap that is not in the image */
        t->fad_begin = fad;
        t->fad = fad + (pregap_stored ? (u32)pregap : 0);
        t->frames = (u32)frames;
        s->chd_frame = chd_frame;
        s->sector_size = strcmp(type, "MODE1") ? 2352 : 2048;

        fad += (u32)frames;
        chd_frame += ((u32)frames + 3) & ~3u;  /* tracks are padded to 4 frames */
        d->ntracks++;
    }
    d->leadout = fad;
    if (!d->ntracks)
        snprintf(err, errcap, "no track information in the CHD");
    return d->ntracks > 0;
}

/* ---- CUE/BIN and ISO ---------------------------------------------------- */

static bool open_iso(disc_t *d, const char *path, char *err, size_t errcap)
{
    hal_file_t *f = hal_file_open(path, err, errcap);
    if (!f)
        return false;

    s64 size = hal_file_size(f);
    u8 head[16] = { 0 };
    static const u8 sync[12] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    if (!hal_file_read(f, 0, head, 16)) { /* too small, treated as empty below */ }
    int ss = !memcmp(head, sync, 12) ? 2352 : 2048;

    d->files[d->nfiles++] = f;
    d->ntracks = 1;
    d->track[0] = (disc_track_t){ 1, false, 150, 150, (u32)(size / ss) };
    d->src[0] = (source_t){ f, 0, ss, 150, 0 };
    d->leadout = 150 + d->track[0].frames;
    return true;
}

static bool open_cue(disc_t *d, const char *path, char *err, size_t errcap)
{
    /* the cue sheet is a small text file: read it whole, then go line by line */
    hal_file_t *cue = hal_file_open(path, err, errcap);
    if (!cue)
        return false;
    s64 cue_size = hal_file_size(cue);
    char *text = cue_size >= 0 && cue_size < (1 << 20) ? malloc((size_t)cue_size + 1) : NULL;
    if (!text || !hal_file_read(cue, 0, text, (size_t)cue_size)) {
        snprintf(err, errcap, "cannot read the cue sheet");
        free(text);
        hal_file_close(cue);
        return false;
    }
    text[cue_size] = 0;
    hal_file_close(cue);

    char dir[1024] = "";
    const char *slash = strrchr(path, '/');
    if (slash)
        snprintf(dir, sizeof dir, "%.*s", (int)(slash - path + 1), path);

    char line[1024];
    const char *next = text;
    hal_file_t *bin = NULL;
    s64 bin_size = 0;
    u32 file_fad = 150;      /* disc position of the current file's first sector */
    int cur = -1;            /* track being described */
    int first_in_file = -1;
    bool ok = true;

    while (ok && *next) {
        size_t n = strcspn(next, "\n");
        snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line - 1 ? n : sizeof line - 1), next);
        next += n + (next[n] == '\n');
        char *p = line;
        while (isspace((unsigned char)*p)) p++;

        if (!strncmp(p, "FILE", 4)) {
            /* close the previous file: its last track runs to the end of it */
            if (bin && cur >= 0) {
                u32 end = file_fad + (u32)(bin_size / d->src[cur].sector_size);
                d->track[cur].frames = end - d->track[cur].fad_begin;
                file_fad = end;
            }
            char name[512] = "";
            char *q = strchr(p, '"');
            if (q) {
                char *e = strchr(q + 1, '"');
                if (e) snprintf(name, sizeof name, "%.*s", (int)(e - q - 1), q + 1);
            } else {
                sscanf(p + 4, "%511s", name);
            }
            char full[1600];
            snprintf(full, sizeof full, "%s%s", name[0] == '/' ? "" : dir, name);
            char why[160] = "too many files";
            bin = d->nfiles < DISC_MAX_TRACKS ? hal_file_open(full, why, sizeof why) : NULL;
            if (!bin) {
                snprintf(err, errcap, "%s: %s", full, why);
                ok = false;
                break;
            }
            d->files[d->nfiles++] = bin;
            bin_size = hal_file_size(bin);
            first_in_file = -1;
        } else if (!strncmp(p, "TRACK", 5) && bin) {
            int num = 0;
            char mode[32] = "";
            if (sscanf(p + 5, "%d %31s", &num, mode) != 2 || d->ntracks >= DISC_MAX_TRACKS) {
                ok = false;
                break;
            }
            cur = d->ntracks++;
            d->track[cur].number = num;
            d->track[cur].audio = !strcmp(mode, "AUDIO");
            d->src[cur].f = bin;
            d->src[cur].sector_size = strstr(mode, "2048") ? 2048 : 2352;
            d->src[cur].stored_fad = file_fad;
            if (first_in_file < 0)
                first_in_file = cur;
        } else if (!strncmp(p, "INDEX", 5) && cur >= 0) {
            int idx, m, s, f;
            if (sscanf(p + 5, "%d %d:%d:%d", &idx, &m, &s, &f) != 4)
                continue;
            u32 pos = file_fad + (u32)((m * 60 + s) * 75 + f);
            if (idx == 0 || (idx == 1 && !d->track[cur].fad_begin))
                d->track[cur].fad_begin = pos;
            if (idx == 1)
                d->track[cur].fad = pos;
            /* the previous track in the same file ends where this one begins */
            if (cur > first_in_file && d->track[cur - 1].frames == 0 && (idx == 0 || idx == 1))
                d->track[cur - 1].frames = d->track[cur].fad_begin - d->track[cur - 1].fad_begin;
        }
    }
    free(text);

    if (ok && bin && cur >= 0) {
        u32 end = file_fad + (u32)(bin_size / d->src[cur].sector_size);
        d->track[cur].frames = end - d->track[cur].fad_begin;
        d->leadout = end;
    }
    if (ok && !d->ntracks) {
        snprintf(err, errcap, "no tracks in the cue sheet");
        ok = false;
    }
    return ok;
}

/* ---- common --------------------------------------------------------------- */

disc_t *disc_open(const char *path, char *err, size_t errcap)
{
    disc_t *d = calloc(1, sizeof *d);
    bool ok;

    if (!d) { snprintf(err, errcap, "out of memory"); return NULL; }
    if (has_ext(path, ".chd"))      ok = open_chd(d, path, err, errcap);
    else if (has_ext(path, ".cue")) ok = open_cue(d, path, err, errcap);
    else                            ok = open_iso(d, path, err, errcap);
    if (!ok) {
        disc_close(d);
        return NULL;
    }
    return d;
}

/* Builds the 16 header bytes of a mode 1 sector around 2048 bytes of data. */
static void wrap_mode1(u8 *out, u32 fad)
{
    static const u8 sync[12] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    memmove(out + 16, out, 2048);
    memcpy(out, sync, 12);
    out[12] = (u8)(((fad / 4500 / 10) << 4) | (fad / 4500 % 10));
    out[13] = (u8)(((fad / 75 % 60 / 10) << 4) | (fad / 75 % 60 % 10));
    out[14] = (u8)(((fad % 75 / 10) << 4) | (fad % 75 % 10));
    out[15] = 1;
    memset(out + 2064, 0, DISC_SECTOR_SIZE - 2064);
}

bool disc_read_sector(disc_t *d, u32 fad, u8 *out)
{
    memset(out, 0, DISC_SECTOR_SIZE);
    for (int i = 0; i < d->ntracks; i++) {
        const disc_track_t *t = &d->track[i];
        const source_t *s = &d->src[i];
        bool ok;

        if (fad < t->fad_begin || fad >= t->fad_begin + t->frames)
            continue;
        if (d->chd) {
            ok = chd_read_frame(d->chd, s->chd_frame + (fad - t->fad_begin), out);
            if (t->audio) /* CHD keeps audio samples high byte first; a disc has the low one first */
                for (int k = 0; k < DISC_SECTOR_SIZE; k += 2) {
                    u8 hi = out[k];
                    out[k] = out[k + 1];
                    out[k + 1] = hi;
                }
        } else {
            s64 off = s->file_offset + (s64)(fad - s->stored_fad) * s->sector_size;
            ok = hal_file_read(s->f, (u64)off, out, (size_t)s->sector_size);
        }
        if (ok && s->sector_size == 2048)
            wrap_mode1(out, fad);
        return ok;
    }
    return true; /* gap between tracks or past the end: silence */
}

long disc_verify(disc_t *d, u32 *hunks, u32 *unsupported)
{
    return d->chd ? chd_verify(d->chd, hunks, unsupported) : -1;
}

/* ---- pickup travel ------------------------------------------------------ */

/* A CD is read at constant linear speed (some 1.3 m/s at single speed)
 * along a spiral of 1.6 um pitch that starts 25 mm from the centre, so the
 * radius of a frame grows with the square root of its address: r^2 =
 * 25000^2 + 8828 * fad, in um. The Saturn's drive takes 400 ms to seek a
 * third of the disc at double speed (ST-103, CD-ROM system
 * specifications), some 11.6 mm of radius at the 400 ms, that is about 29
 * us for each um the pickup moves. */
static u32 radius_um(u32 fad)
{
    u64 r2 = 625000000ull + 8828ull * fad, r = 0;
    for (u64 bit = 1ull << 20; bit; bit >>= 1) /* integer square root */
        if ((r + bit) * (r + bit) <= r2)
            r += bit;
    return (u32)r;
}

u32 disc_travel_us(u32 from, u32 to)
{
    u32 a = radius_um(from), b = radius_um(to);
    return (a > b ? a - b : b - a) * 29;
}
