/* CD block, emulated at the command level.
 *
 * The real thing is a separate SH-1 computer; here its command set is
 * answered directly. Done: status and periodic reports, table of contents,
 * session and hardware info, play, seek, filters, buffer partitions, sector
 * data transfer, the file system commands and authentication.
 * Audio tracks play at single speed into the sound chip's external input.
 * Not yet: subcode, scan, MPEG card, put / copy / move
 * sector, host interrupt, mode 2 file attributes. */
#include "saturn.h"
#include "cdlle.h"
#include "hal.h"

#include <string.h>

enum { HIRQ_CMOK = 0x0001, HIRQ_DRDY = 0x0002, HIRQ_CSCT = 0x0004, HIRQ_BFUL = 0x0008,
       HIRQ_PEND = 0x0010, HIRQ_DCHG = 0x0020, HIRQ_ESEL = 0x0040, HIRQ_EHST = 0x0080,
       HIRQ_ECPY = 0x0100, HIRQ_EFLS = 0x0200, HIRQ_SCDQ = 0x0400 };

enum { ST_BUSY = 0, ST_PAUSE, ST_STANDBY, ST_PLAY, ST_SEEK, ST_SCAN, ST_OPEN, ST_NODISC,
       ST_PERIODIC = 0x20, ST_WAIT = 0x80, ST_REJECT = 0xFF };

enum { XFER_NONE = 0, XFER_INFO, XFER_SECTORS, XFER_PUT };

/* One sector at double speed (150 per second), in master CPU cycles of
 * the 320 dot clock. The drive keeps its own time: with the faster clock
 * of the 352 dot modes there are more CPU cycles to a sector, and
 * cdblock_tick scales them down to this clock first. */
#define SECTOR_CYCLES 179000
/* Steps from the last sector of a play to PEND: the CD block's own firmware
 * pauses first and raises PEND some 14 ms after the sector. */
#define PEND_STEPS 2
/* Master cycles the block goes on answering seek after the first sector of
 * a play is in the buffer (about 2 ms). */
#define SEEK_HOLD_CYCLES 57000
#define CLOCK_320     1708   /* CPU cycles per video line with the 320 dot clock */

/* ---- drive state ---------------------------------------------------------- */

static const disc_track_t *track_at(const cdblock_t *cd, u32 fad)
{
    if (!cd->disc)
        return NULL;
    for (int i = disc_track_count(cd->disc) - 1; i >= 0; i--) {
        const disc_track_t *t = disc_track(cd->disc, i);
        if (fad >= t->fad_begin)
            return t;
    }
    return disc_track(cd->disc, 0);
}

static void update_position(cdblock_t *cd)
{
    const disc_track_t *t = track_at(cd, cd->fad);
    if (!t)
        return;
    cd->track = (u8)t->number;
    cd->ctrladdr = t->audio ? 0x01 : 0x41;
    cd->index = cd->fad < t->fad ? 0 : 1;
}

/* A command that pauses the drive (initialize, or seek to pause) is
 * answered busy, and so are the commands after it for a moment, whatever
 * state the drive went to; the periodic reports show that state. Game no
 * Tatsujin 2 and Pitagraph pause the drive that is already paused, or
 * initialize it, then ask for the status until it is no longer the pause. */
/* Steps (sectors at double speed, 6.7 ms) a command that pauses the drive
 * keeps answering busy: about three periodic reports of the drive at rest. */
enum { BUSY_STEPS = 8 };

/* Play moves the pickup first: the drive reports SEEK for a moment and
 * only then plays. Zero Divide asks for an audio track and waits until it
 * sees the drive seeking before going on. */
enum { SEEK_STEPS = 3 };

/* Steps the pickup takes to travel between two places, on top of that. */
static unsigned travel_steps(u32 from, u32 to)
{
    unsigned n = disc_travel_us(from, to) / 6667u;
    return n > 240 ? 240 : n;
}

static unsigned shown_status(const cdblock_t *cd)
{
    return cd->busy_steps ? ST_BUSY : cd->status;
}

static void report(cdblock_t *cd, unsigned status)
{
    if (cd->busy_steps && status != ST_REJECT && !(status & ST_PERIODIC))
        status &= ~0x0Fu; /* ST_BUSY, flags kept */
    else if ((cd->seek_reading || cd->seek_hold > 0) && (status & 0x0F) == ST_PLAY)
        status = (status & ~0x0Fu) | ST_SEEK; /* still seeking, to the host */
    cd->cr[0] = (u16)((status << 8) | ((cd->options & 0xF) << 4) | (cd->repcnt & 0xF));
    cd->cr[1] = (u16)((cd->ctrladdr << 8) | cd->track);
    cd->cr[2] = (u16)((cd->index << 8) | ((cd->fad >> 16) & 0xFF));
    cd->cr[3] = (u16)cd->fad;
}

/* ---- buffer ----------------------------------------------------------------- */

static void free_sectors(cdblock_t *cd, int part, int first, int count)
{
    int n = cd->part_count[part];

    if (first < 0 || first >= n)
        return;
    if (count > n - first)
        count = n - first;
    for (int i = 0; i < count; i++)
        cd->block_used[cd->part[part][first + i]] = false;
    memmove(&cd->part[part][first], &cd->part[part][first + count], (size_t)(n - first - count));
    cd->part_count[part] -= count;
    cd->free_blocks += count;
    if (cd->buffer_full && count > 0) { /* room again: reading resumes */
        cd->buffer_full = false;
        if (cd->status == ST_PAUSE && cd->fad < cd->play_end)
            cd->status = ST_PLAY;
    }
}

/* Where the bytes of a sector handed over at a given size start. */
static u32 size_base(int size, const u8 *data)
{
    switch (size) {
    case 2048: return data[15] == 2 ? 24 : 16;
    case 2336: return 16;
    case 2340: return 12;
    default:   return 0;
    }
}

/* The end of a put: every sector asked for joins the partition, with
 * whatever was not written left at zero. The CD drive and the filter
 * stop feeding that number. */
static void put_done(cdblock_t *cd)
{
    int part = cd->xfer_part;
    for (int i = 0; i < cd->xfer_count; i++) {
        cd_sector_t *s = &cd->block[cd->put_block[i]];
        if (s->data[15] == 2) { /* mode 2: the subheader is in the data */
            s->fn = s->data[16]; s->cn = s->data[17];
            s->sm = s->data[18]; s->ci = s->data[19];
        }
        cd->part[part][cd->part_count[part]++] = cd->put_block[i];
    }
    if (cd->cd_conn == part)
        cd->cd_conn = 0xFF;
}

/* A word the host writes during a put. */
static void put_word(cdblock_t *cd, u16 v)
{
    for (int k = 0; k < 2; k++) {
        if (cd->xfer_index >= cd->xfer_count)
            return; /* past the end: dropped */
        u8 *data = cd->block[cd->put_block[cd->xfer_index]].data;
        /* 2048 byte puts go after a mode 2 form 1 header */
        u32 base = cd->put_size == 2048 ? 24 : size_base(cd->put_size, data);
        data[base + cd->xfer_offset] = (u8)(k ? v : v >> 8);
        cd->xfer_bytes++;
        if (++cd->xfer_offset >= (u32)cd->put_size) {
            cd->xfer_offset = 0;
            if (++cd->xfer_index == cd->xfer_count)
                cd->hirq |= HIRQ_EHST;
        }
    }
}

/* Resolves the "position, count" pair used by the sector commands. */
static void sector_range(const cdblock_t *cd, int part, u16 pos, u16 num, int *first, int *count)
{
    int n = cd->part_count[part];

    *count = num == 0xFFFF ? n : num;
    *first = pos == 0xFFFF ? n - *count : pos;
    if (*first < 0) *first = 0;
    if (*first > n) *first = n;
    if (*count > n - *first) *count = n - *first;
}

/* Whether sectors pos to pos + num - 1 of a partition are all there to
 * get or delete. A count of 0, or more sectors than the partition has,
 * is not taken: the CD block answers with its status and the WAIT flag,
 * and nothing moves. Independence Day asks for as many sectors as had
 * arrived, 0 right after a play, and tries again when it gets WAIT. */
static bool sectors_there(const cdblock_t *cd, int part, u16 pos, u16 num)
{
    int n = cd->part_count[part];

    if (num == 0 || n == 0)
        return false;
    if (num == 0xFFFF || pos == 0xFFFF)
        return true;
    return (int)pos + (int)num <= n;
}

static void reset_filter(cd_filter_t *f, int n)
{
    memset(f, 0, sizeof *f);
    f->true_conn = (u8)n;
    f->false_conn = 0xFF;
}

static bool filter_pass(const cd_filter_t *f, const cd_sector_t *s)
{
    if ((f->mode & 0x40) && (s->fad < f->fad || s->fad >= f->fad + f->range))
        return false;
    if (s->data[15] == 2 && (f->mode & 0x0F)) { /* subheader conditions, mode 2 only */
        bool ok = true;
        if ((f->mode & 0x01) && s->fn != f->fid) ok = false;
        if ((f->mode & 0x02) && s->cn != f->chan) ok = false;
        if ((f->mode & 0x04) && (s->sm & f->smmask) != f->smval) ok = false;
        if ((f->mode & 0x08) && (s->ci & f->cimask) != f->cival) ok = false;
        if (f->mode & 0x10) ok = !ok;
        return ok;
    }
    return true;
}

/* The CD block's interrupt line to the SCU, external interrupt 0 of the
 * A-bus: raised while a HIRQ bit the mask lets through is set. */
static void cdblock_update_irq(saturn_t *sat)
{
    cdblock_t *cd = &sat->cd;
    if (cd->hirq & cd->hirq_mask)
        scu_raise(sat, 16);
}

/* Reads the sector under the pickup and routes it through the filters. */
static void play_sector(saturn_t *sat)
{
    cdblock_t *cd = &sat->cd;
    const disc_track_t *t = track_at(cd, cd->fad);

    update_position(cd);
    if (t && t->audio) {
        /* Audio goes by at single speed, half the rate of these steps, and
         * straight to the sound chip: 588 sample pairs per sector, low
         * byte first. When the queue is full the oldest samples are lost. */
        u8 raw[DISC_SECTOR_SIZE];

        cd->audio_skip = !cd->audio_skip;
        if (cd->audio_skip)
            return;
        disc_read_sector(cd->disc, cd->fad, raw);
        for (int i = 0; i < 588 * 2; i++) {
            if (cd->cdda_len == CD_AUDIO_FIFO * 2) { /* a whole pair goes, so left stays left */
                cd->cdda_pos = (cd->cdda_pos + 2) % (CD_AUDIO_FIFO * 2);
                cd->cdda_len -= 2;
            }
            cd->cdda[(cd->cdda_pos + cd->cdda_len++) % (CD_AUDIO_FIFO * 2)] =
                (s16)(raw[i * 2] | (raw[i * 2 + 1] << 8));
        }
    } else if (t) {
        cd_sector_t sec;
        int part = -1;

        if (!disc_read_sector(cd->disc, cd->fad, sec.data) && sat->verbose)
            hal_log("[cd] read error at FAD %u", (unsigned)cd->fad);
        sec.fad = cd->fad;
        sec.fn = sec.data[16]; sec.cn = sec.data[17]; sec.sm = sec.data[18]; sec.ci = sec.data[19];

        unsigned f = cd->cd_conn;
        for (int hops = 0; hops < CD_PARTITIONS && f < CD_PARTITIONS; hops++) {
            if (filter_pass(&cd->filter[f], &sec)) {
                part = cd->filter[f].true_conn;
                break;
            }
            f = cd->filter[f].false_conn;
        }

        if (part >= 0 && part < CD_PARTITIONS) {
            if (cd->free_blocks == 0) { /* wait until the host makes room */
                cd->hirq |= HIRQ_BFUL;
                cd->buffer_full = true;
                cd->status = ST_PAUSE;
                return;
            }
            int b = 0;
            while (cd->block_used[b]) b++;
            cd->block_used[b] = true;
            cd->block[b] = sec;
            cd->part[part][cd->part_count[part]++] = (u8)b;
            cd->free_blocks--;
            cd->last_buffer = (u8)part;
            cd->hirq |= HIRQ_CSCT;
        }
        cd->sectors_read++;
    }

    cd->fad++;
    if (cd->fad >= cd->play_end && !cd->file_play &&
        (cd->max_repeat == 15 || cd->repcnt < cd->max_repeat)) {
        /* play it again, as many times as the play mode asked for */
        if (cd->repcnt < 14)
            cd->repcnt++;
        cd->fad = cd->play_fad;
    } else if (cd->fad >= cd->play_end) {
        /* the block reports the pause a step later and PEND a step after
         * that (some 14 ms past the last sector). Hop Step Idol's file
         * library, reading a one sector file, takes the read as still going
         * while the block answers seek, and reads the file's header then. */
        cd->pend_steps = PEND_STEPS;
        cd->pend_efls = cd->file_play;
    }
    cdblock_update_irq(sat);
}

/* ---- file system (ISO 9660) --------------------------------------------------- */

static u32 le32(const u8 *p)
{
    return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* Holds the directory's own and parent records, then the records from file
 * id first on, as many as the table takes (254). */
static bool read_directory(cdblock_t *cd, u32 fad, u32 size, u32 first)
{
    u8 sec[DISC_SECTOR_SIZE];
    u32 id = 0;

    cd->nfiles = 0;
    cd->dir_fad = fad;
    cd->dir_size = size;
    cd->first_fid = first;
    for (u32 done = 0; done < size; done += 2048, fad++) {
        if (!disc_read_sector(cd->disc, fad, sec))
            return false;
        const u8 *data = sec + (sec[15] == 2 ? 24 : 16);
        for (unsigned off = 0; off < 2048 && data[off]; off += data[off], id++) {
            const u8 *rec = data + off;
            if (off + rec[0] > 2048 || cd->nfiles >= CD_MAX_FILES)
                break;
            if (id >= 2 && id < first)
                continue;
            cd_file_t *f = &cd->file[cd->nfiles++];
            f->fad = le32(rec + 2) + 150;
            f->size = le32(rec + 10);
            f->attr = rec[25];
            f->unit = rec[26];
            f->gap = rec[27];
            f->fn = 0;
        }
    }
    return cd->nfiles > 0;
}

/* where a file id sits in the table, or -1 when it is not held */
static int file_index(const cdblock_t *cd, u32 fid)
{
    u32 first = cd->first_fid < 2 ? 2 : cd->first_fid;
    if (fid >= 2 && fid < first)
        return -1;
    u32 i = fid < 2 ? fid : fid - first + 2;
    return i < (u32)cd->nfiles ? (int)i : -1;
}

static bool change_directory(cdblock_t *cd, u32 fid)
{
    u8 sec[DISC_SECTOR_SIZE];

    if (!cd->disc)
        return false;
    if (fid == 0xFFFFFF) { /* root, from the primary volume descriptor */
        if (!disc_read_sector(cd->disc, 166, sec))
            return false;
        const u8 *pvd = sec + (sec[15] == 2 ? 24 : 16);
        if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5))
            return false;
        return read_directory(cd, le32(pvd + 156 + 2) + 150, le32(pvd + 156 + 10), 2);
    }
    int i = file_index(cd, fid);
    if (i < 0 || !(cd->file[i].attr & 2))
        return false;
    cd_file_t dir = cd->file[i];
    return read_directory(cd, dir.fad, dir.size, 2);
}

static void put_file_info(cdblock_t *cd, u32 fid)
{
    u8 *p = &cd->info[cd->info_len];
    cd_file_t f;

    memset(&f, 0, sizeof f);
    int i = file_index(cd, fid);
    if (i >= 0)
        f = cd->file[i];
    be_write(p, f.fad, 4);
    be_write(p + 4, f.size, 4);
    p[8] = f.unit; p[9] = f.gap; p[10] = f.fn; p[11] = f.attr;
    cd->info_len += 12;
}

/* ---- commands --------------------------------------------------------------------- */

static void start_info(cdblock_t *cd, u32 len)
{
    cd->xfer = XFER_INFO;
    cd->info_len = len;
    cd->info_pos = 0;
    cd->xfer_bytes = 0;
}

static u32 track_fad(const cdblock_t *cd, unsigned number, bool end)
{
    for (int i = 0; i < disc_track_count(cd->disc); i++) {
        const disc_track_t *t = disc_track(cd->disc, i);
        if ((unsigned)t->number == number)
            return end ? t->fad_begin + t->frames : t->fad;
    }
    return end ? disc_leadout_fad(cd->disc) : 150;
}

static void execute(saturn_t *sat)
{
    cdblock_t *cd = &sat->cd;
    const u16 c1 = cd->cr[0], c2 = cd->cr[1], c3 = cd->cr[2], c4 = cd->cr[3];
    const unsigned cmd = c1 >> 8, part = c3 >> 8;
    u16 hirq = HIRQ_CMOK;

    cd->commands++;
    if (cmd != 0x00) /* Get Status is asked all the time */
        cd->last_command = (u8)cmd;
    if (sat->verbose && cd->commands <= 400)
        hal_log("[cd] command %02X: %04X %04X %04X %04X (status %02X, FAD %u)",
                cmd, c1, c2, c3, c4, cd->status, (unsigned)cd->fad);

    switch (cmd) {
    case 0x00: /* get status */
        report(cd, cd->status);
        break;

    case 0x01: /* get hardware info */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        /* hardware flags in the high byte (bit 1: MPEG card, bit 7:
         * error), the block's version in the low one. PictFlash Don Don
         * takes a set bit 1 as a card, fails to authenticate it and stops */
        cd->cr[1] = 0x0002;
        cd->cr[2] = 0x0000; /* no MPEG card, so no MPEG version */
        cd->cr[3] = 0x0600; /* drive version and revision */
        break;

    case 0x02: { /* get table of contents */
        memset(cd->info, 0xFF, 408);
        if (cd->disc) {
            int n = disc_track_count(cd->disc);
            const disc_track_t *first = disc_track(cd->disc, 0), *last = disc_track(cd->disc, n - 1);
            for (int i = 0; i < n; i++) {
                const disc_track_t *t = disc_track(cd->disc, i);
                if (t->number >= 1 && t->number <= 99)
                    be_write(&cd->info[(t->number - 1) * 4], ((t->audio ? 0x01u : 0x41u) << 24) | t->fad, 4);
            }
            be_write(&cd->info[99 * 4], ((first->audio ? 0x01u : 0x41u) << 24) | ((u32)first->number << 16), 4);
            be_write(&cd->info[100 * 4], ((last->audio ? 0x01u : 0x41u) << 24) | ((u32)last->number << 16), 4);
            be_write(&cd->info[101 * 4], ((last->audio ? 0x01u : 0x41u) << 24) | disc_leadout_fad(cd->disc), 4);
        }
        start_info(cd, 408);
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = 0x00CC;
        cd->cr[2] = cd->cr[3] = 0;
        hirq |= HIRQ_DRDY;
        break;
    }

    case 0x03: { /* get session info */
        u32 leadout = cd->disc ? disc_leadout_fad(cd->disc) : 0;
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = 0;
        switch (c1 & 0xFF) {
        case 0:  cd->cr[2] = (u16)(0x0100 | (leadout >> 16)); cd->cr[3] = (u16)leadout; break;
        case 1:  cd->cr[2] = 0x0100; cd->cr[3] = 0; break;
        default: cd->cr[2] = 0xFFFF; cd->cr[3] = 0xFFFF; break;
        }
        break;
    }

    case 0x04: /* initialize CD system */
        cd->pend_steps = 0;
        cd->seek_reading = false;
        cd->seek_hold = 0;
        if (c1 & 0x01) {
            /* software reset: the buffer, the filters and the connections
             * go back to how they were at power on. A program that left a
             * filter set up for its own reads would otherwise keep the next
             * one from getting any sector at all. */
            for (int i = 0; i < CD_PARTITIONS; i++) {
                free_sectors(cd, i, 0, CD_BLOCKS);
                reset_filter(&cd->filter[i], i);
            }
            cd->cd_conn = 0xFF;
            cd->last_buffer = 0xFF;
            cd->get_size = 2048;
            cd->put_size = 2048;
            cd->xfer = XFER_NONE;
            cd->file_play = false;
            cd->repcnt = 0;
            cd->max_repeat = 0;
        }
        /* the drive pauses where the pickup is: a later play that changes
         * nothing (FFFFFF) goes on from there. Galaxy Fight plays its CD
         * track, initializes, and resumes; from FAD 150 the buffer filled
         * with the system area and that overwrote the game's code. */
        if (cd->status != ST_NODISC && cd->status != ST_OPEN) {
            cd->status = ST_PAUSE;
            if (cd->fad < 150)
                cd->fad = 150;
            update_position(cd);
            cd->busy_steps = BUSY_STEPS;
        }
        cd->buffer_full = false;
        report(cd, cd->status);
        /* every pending end is reported as done: Tenchi Muyou clears the
         * flags, initializes, and then waits for the end of host transfer */
        hirq |= HIRQ_ESEL | HIRQ_EHST | HIRQ_ECPY | HIRQ_EFLS;
        break;

    case 0x06: /* end data transfer */
        if (cd->xfer != XFER_NONE && cd->xfer_bytes) {
            cd->cr[0] = (u16)((shown_status(cd) << 8) | (((cd->xfer_bytes / 2) >> 16) & 0xFF));
            cd->cr[1] = (u16)(cd->xfer_bytes / 2);
        } else {
            cd->cr[0] = (u16)((shown_status(cd) << 8) | 0xFF);
            cd->cr[1] = 0xFFFF;
        }
        cd->cr[2] = cd->cr[3] = 0;
        if (cd->xfer == XFER_SECTORS && cd->xfer_delete)
            free_sectors(cd, cd->xfer_part, cd->xfer_first, cd->xfer_count);
        if (cd->xfer == XFER_PUT)
            put_done(cd);
        /* the end of a transfer is the end of host I/O: Assault Suit
         * Leynos 2 clears EHST before ending a get and waits for it
         * before asking for the next sectors */
        if (cd->xfer != XFER_NONE)
            hirq |= HIRQ_EHST;
        cd->xfer = XFER_NONE;
        break;

    case 0x10: { /* play disc */
        cd->pend_steps = 0;
        cd->seek_reading = false;
        cd->seek_hold = 0;
        u32 start = ((u32)(c1 & 0xFF) << 16) | c2, end = ((u32)(c3 & 0xFF) << 16) | c4;
        if (!cd->disc) { report(cd, ST_REJECT); break; }

        u32 from = cd->fad;
        if (start != 0xFFFFFF) {
            if (start & 0x800000) cd->play_fad = start & 0xFFFFF;
            else                  cd->play_fad = track_fad(cd, (start >> 8) ? (start >> 8) : 1, false);
            if (!(c3 & 0x8000)) /* bit 7 of the play mode keeps the pickup where it is */
                cd->fad = cd->play_fad;
        }
        if (end != 0xFFFFFF) {
            if (end & 0x800000)  cd->play_end = cd->play_fad + (end & 0xFFFFF);
            else if (end >> 8)   cd->play_end = track_fad(cd, end >> 8, true);
            else                 cd->play_end = disc_leadout_fad(cd->disc);
        }
        if ((c3 >> 8) != 0xFF) { /* play mode: how many times to repeat */
            cd->max_repeat = (c3 >> 8) & 15;
            cd->repcnt = 0;
        }
        cd->file_play = false;
        cd->buffer_full = false;
        /* A play from where the drive stopped (no start position) seeks
         * back to it first unless the drive is still playing, whatever
         * bit 7 of the play mode says. Ninkuu resumes its music this way
         * when the game is unpaused and waits until the status is no
         * longer PLAY; going straight to PLAY, it waited for ever. */
        bool resume = start == 0xFFFFFF && cd->status != ST_PLAY;
        cd->status = ST_PLAY;
        if ((start != 0xFFFFFF && !(c3 & 0x8000)) || resume) {
            cd->status = ST_SEEK;
            cd->seek_steps = (u8)(SEEK_STEPS + travel_steps(from, cd->fad));
        }
        update_position(cd);
        report(cd, cd->status);
        break;
    }

    case 0x11: { /* seek disc */
        cd->pend_steps = 0;
        cd->seek_reading = false;
        cd->seek_hold = 0;
        u32 pos = ((u32)(c1 & 0xFF) << 16) | c2;
        if (pos == 0xFFFFFF) {
            cd->status = ST_PAUSE;
        } else if (pos == 0) {
            cd->status = ST_STANDBY;
        } else {
            cd->fad = (pos & 0x800000) ? (pos & 0xFFFFF) : track_fad(cd, pos >> 8, false);
            cd->status = ST_PAUSE;
            update_position(cd);
        }
        cd->buffer_full = false;
        if (pos == 0xFFFFFF)
            cd->busy_steps = BUSY_STEPS;
        report(cd, cd->status);
        break;
    }

    case 0x20: /* get subcode: only the Q channel position, RW reads as empty */
        memset(cd->info, 0xFF, 24);
        if ((c1 & 0xFF) == 0) {
            const disc_track_t *t = track_at(cd, cd->fad);
            u32 rel = t ? cd->fad - t->fad : 0;
            cd->info[0] = cd->ctrladdr; cd->info[1] = cd->track; cd->info[2] = cd->index;
            cd->info[3] = (u8)(rel >> 16); cd->info[4] = (u8)(rel >> 8); cd->info[5] = (u8)rel;
            cd->info[6] = 0xFF;
            cd->info[7] = (u8)(cd->fad >> 16); cd->info[8] = (u8)(cd->fad >> 8); cd->info[9] = (u8)cd->fad;
            start_info(cd, 10);
            cd->cr[1] = 5;
        } else {
            start_info(cd, 24);
            cd->cr[1] = 12;
        }
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[2] = cd->cr[3] = 0;
        hirq |= HIRQ_DRDY;
        break;

    case 0x30: /* set CD device connection */
        cd->cd_conn = (u8)part;
        report(cd, cd->status);
        hirq |= HIRQ_ESEL;
        break;

    case 0x31: /* get CD device connection */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = 0; cd->cr[2] = (u16)(cd->cd_conn << 8); cd->cr[3] = 0;
        break;

    case 0x32: /* get last buffer destination */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = 0; cd->cr[2] = (u16)(cd->last_buffer << 8); cd->cr[3] = 0;
        break;

    case 0x40: case 0x42: case 0x44: case 0x46: /* set filter range / subheader / mode / connection */
        if (part < CD_PARTITIONS) {
            cd_filter_t *f = &cd->filter[part];
            if (cmd == 0x40) {
                f->fad = ((u32)(c1 & 0xFF) << 16) | c2;
                f->range = ((u32)(c3 & 0xFF) << 16) | c4;
            } else if (cmd == 0x42) {
                f->chan = (u8)c1; f->smmask = (u8)(c2 >> 8); f->cimask = (u8)c2;
                f->fid = (u8)c3;  f->smval = (u8)(c4 >> 8);  f->cival = (u8)c4;
            } else if (cmd == 0x44) {
                if (c1 & 0x80) reset_filter(f, (int)part);
                else           f->mode = (u8)c1;
            } else {
                if (c1 & 1) f->true_conn = (u8)(c2 >> 8);
                if (c1 & 2) f->false_conn = (u8)c2;
            }
        }
        report(cd, cd->status);
        hirq |= HIRQ_ESEL;
        break;

    case 0x41: case 0x43: case 0x45: case 0x47: { /* get filter range / subheader / mode / connection */
        cd_filter_t zero, *f = part < CD_PARTITIONS ? &cd->filter[part] : &zero;
        memset(&zero, 0, sizeof zero);
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = cd->cr[2] = cd->cr[3] = 0;
        if (cmd == 0x41) {
            cd->cr[0] |= (u16)((f->fad >> 16) & 0xFF); cd->cr[1] = (u16)f->fad;
            cd->cr[2] = (u16)((f->range >> 16) & 0xFF); cd->cr[3] = (u16)f->range;
        } else if (cmd == 0x43) {
            cd->cr[0] |= f->chan; cd->cr[1] = (u16)((f->smmask << 8) | f->cimask);
            cd->cr[2] = f->fid;   cd->cr[3] = (u16)((f->smval << 8) | f->cival);
        } else if (cmd == 0x45) {
            cd->cr[0] |= f->mode;
        } else {
            cd->cr[1] = (u16)((f->true_conn << 8) | f->false_conn);
        }
        hirq |= HIRQ_ESEL;
        break;
    }

    case 0x48: /* reset selector */
        if ((c1 & 0xFF) == 0) {
            if (part < CD_PARTITIONS)
                free_sectors(cd, (int)part, 0, CD_BLOCKS);
        } else {
            for (int i = 0; i < CD_PARTITIONS; i++) {
                if (c1 & 0x04) free_sectors(cd, i, 0, CD_BLOCKS);
                if (c1 & 0x10) { u8 t = cd->filter[i].true_conn, f = cd->filter[i].false_conn;
                                 reset_filter(&cd->filter[i], i);
                                 cd->filter[i].true_conn = t; cd->filter[i].false_conn = f; }
                if (c1 & 0x40) cd->filter[i].true_conn = (u8)i;
                if (c1 & 0x80) cd->filter[i].false_conn = 0xFF;
            }
        }
        report(cd, cd->status);
        hirq |= HIRQ_ESEL;
        break;

    case 0x50: /* get buffer size */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = (u16)cd->free_blocks;
        cd->cr[2] = CD_PARTITIONS << 8;
        cd->cr[3] = CD_BLOCKS;
        break;

    case 0x51: /* get sector number */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = cd->cr[2] = 0;
        cd->cr[3] = part < CD_PARTITIONS ? (u16)cd->part_count[part] : 0;
        break;

    case 0x52: { /* calculate actual size */
        int first = 0, count = 0;
        if (part < CD_PARTITIONS)
            sector_range(cd, (int)part, c2, c4, &first, &count);
        cd->calc_size = (u32)count * (u32)cd->get_size / 2;
        report(cd, cd->status);
        hirq |= HIRQ_ESEL;
        break;
    }

    case 0x53: /* get actual size */
        cd->cr[0] = (u16)((shown_status(cd) << 8) | ((cd->calc_size >> 16) & 0xFF));
        cd->cr[1] = (u16)cd->calc_size;
        cd->cr[2] = cd->cr[3] = 0;
        hirq |= HIRQ_ESEL;
        break;

    case 0x54: /* get sector info */
        if (part < CD_PARTITIONS && (c2 & 0xFF) < cd->part_count[part]) {
            const cd_sector_t *s = &cd->block[cd->part[part][c2 & 0xFF]];
            cd->cr[0] = (u16)((shown_status(cd) << 8) | ((s->fad >> 16) & 0xFF));
            cd->cr[1] = (u16)s->fad;
            cd->cr[2] = (u16)((s->fn << 8) | s->cn);
            cd->cr[3] = (u16)((s->sm << 8) | s->ci);
        } else {
            report(cd, ST_REJECT);
        }
        hirq |= HIRQ_ESEL;
        break;

    case 0x60: { /* set sector length: get in CR1 low, put in CR2 high */
        static const int sizes[4] = { 2048, 2336, 2340, 2352 };
        if ((c1 & 0xFF) < 4)
            cd->get_size = sizes[c1 & 0xFF];
        if ((c2 >> 8) < 4)
            cd->put_size = sizes[c2 >> 8];
        report(cd, cd->status);
        hirq |= HIRQ_ESEL;
        break;
    }

    case 0x61: case 0x63: /* get sector data / get then delete sector data */
        if (part < CD_PARTITIONS && !sectors_there(cd, (int)part, c2, c4)) {
            report(cd, (u8)(cd->status | ST_WAIT)); /* not all there yet */
        } else if (part < CD_PARTITIONS) {
            sector_range(cd, (int)part, c2, c4, &cd->xfer_first, &cd->xfer_count);
            cd->xfer = XFER_SECTORS;
            cd->xfer_part = (int)part;
            cd->xfer_index = 0;
            cd->xfer_offset = 0;
            cd->xfer_bytes = 0;
            cd->xfer_delete = cmd == 0x63;
            report(cd, cd->status);
            /* EHST is the end of the command, which is the end of the
             * transfer (ST-162, host I/O end): it comes with the last word
             * read, or with End data transfer */
            hirq |= HIRQ_DRDY;
            if (cd->xfer_count == 0)
                hirq |= HIRQ_EHST;
        } else {
            report(cd, ST_REJECT);
        }
        break;

    case 0x62: { /* delete sector data */
        int first = 0, count = 0;
        if (part >= CD_PARTITIONS) {
            report(cd, ST_REJECT);
            break;
        }
        if (!sectors_there(cd, (int)part, c2, c4)) {
            report(cd, (u8)(cd->status | ST_WAIT));
            break;
        }
        sector_range(cd, (int)part, c2, c4, &first, &count);
        free_sectors(cd, (int)part, first, count);
        report(cd, cd->status);
        hirq |= HIRQ_EHST;
        break;
    }

    case 0x64: { /* put sector data: the host writes sectors into the buffer */
        unsigned dst = c3 >> 8;
        int count = c4;
        if (dst >= CD_PARTITIONS) {
            report(cd, ST_REJECT);
            break;
        }
        if (count == 0 || count > cd->free_blocks || cd->xfer != XFER_NONE) {
            report(cd, (u8)(cd->status | ST_WAIT));
            break;
        }
        /* the blocks are taken now, start out zeroed, and join the
         * partition only when the transfer ends */
        for (int i = 0; i < count; i++) {
            int b = 0;
            while (cd->block_used[b]) b++;
            cd->block_used[b] = true;
            memset(&cd->block[b], 0, sizeof cd->block[b]);
            cd->put_block[i] = (u8)b;
        }
        cd->free_blocks -= count;
        cd->xfer = XFER_PUT;
        cd->xfer_part = (int)dst;
        cd->xfer_count = count;
        cd->xfer_index = 0;
        cd->xfer_offset = 0;
        cd->xfer_bytes = 0;
        report(cd, cd->status);
        hirq |= HIRQ_DRDY;
        break;
    }

    case 0x65: case 0x66: { /* copy / move sector data to another partition */
        unsigned dst = c1 & 0xFF;
        int first = 0, count = 0;
        if (part >= CD_PARTITIONS || dst >= CD_PARTITIONS) {
            report(cd, ST_REJECT);
            break;
        }
        if (!sectors_there(cd, (int)part, c2, c4)) {
            report(cd, (u8)(cd->status | ST_WAIT));
            break;
        }
        sector_range(cd, (int)part, c2, c4, &first, &count);
        if (cmd == 0x65 && cd->free_blocks < count) {
            report(cd, ST_REJECT);
            break;
        }
        for (int i = 0; i < count; i++) {
            int b = cd->part[part][first + i];
            if (cmd == 0x65) { /* a copy takes a block of its own */
                int src = b;
                b = 0;
                while (cd->block_used[b]) b++;
                cd->block_used[b] = true;
                cd->block[b] = cd->block[src];
                cd->free_blocks--;
            }
            cd->part[dst][cd->part_count[dst]++] = (u8)b;
        }
        if (cmd == 0x66) { /* the blocks themselves change partition */
            int n = cd->part_count[part];
            memmove(&cd->part[part][first], &cd->part[part][first + count], (size_t)(n - first - count));
            cd->part_count[part] -= count;
        }
        report(cd, cd->status);
        hirq |= HIRQ_ECPY;
        break;
    }

    case 0x67: /* get copy error */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = cd->cr[2] = cd->cr[3] = 0;
        break;

    case 0x70: /* change directory */
        if (!change_directory(cd, ((u32)(c3 & 0xFF) << 16) | c4)) report(cd, ST_REJECT);
        else                                                      report(cd, cd->status);
        hirq |= HIRQ_EFLS;
        break;

    case 0x71: { /* read directory: the current one again, held from a file id on */
        u32 first = ((u32)(c3 & 0xFF) << 16) | c4;
        if (!cd->nfiles || !read_directory(cd, cd->dir_fad, cd->dir_size, first < 2 ? 2 : first))
            report(cd, ST_REJECT);
        else
            report(cd, cd->status);
        hirq |= HIRQ_EFLS;
        break;
    }

    case 0x72: /* get file system scope */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = (u16)(cd->nfiles > 2 ? cd->nfiles - 2 : 0);
        cd->cr[2] = (u16)(0x0100 | (cd->first_fid >> 16 & 0xFF));
        cd->cr[3] = (u16)cd->first_fid;
        hirq |= HIRQ_EFLS;
        break;

    case 0x73: { /* get file info */
        u32 fid = ((u32)(c3 & 0xFF) << 16) | c4;
        cd->info_len = 0;
        if (fid == 0xFFFFFF) {
            for (u32 i = 2; i < CD_MAX_FILES; i++)
                put_file_info(cd, cd->first_fid + i - 2);
        } else {
            put_file_info(cd, fid);
        }
        start_info(cd, cd->info_len);
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = (u16)(cd->info_len / 2);
        cd->cr[2] = cd->cr[3] = 0;
        hirq |= HIRQ_DRDY;
        break;
    }

    case 0x74: { /* read file */
        cd->pend_steps = 0;
        cd->seek_reading = false;
        cd->seek_hold = 0;
        u32 fid = ((u32)(c3 & 0xFF) << 16) | c4, offset = ((u32)(c1 & 0xFF) << 16) | c2;
        int fi = file_index(cd, fid);
        if (fi < 0) { report(cd, ST_REJECT); break; }
        const cd_file_t *f = &cd->file[fi];
        unsigned travel = travel_steps(cd->fad, f->fad + offset);
        cd->play_fad = cd->fad = f->fad + offset;
        cd->play_end = f->fad + (f->size + 2047) / 2048;
        cd->cd_conn = (u8)part;
        cd->file_play = true;
        cd->buffer_full = false;
        cd->status = ST_PLAY;
        if (travel) { /* a far file: the pickup goes there first */
            cd->status = ST_SEEK;
            cd->seek_steps = (u8)travel;
        }
        update_position(cd);
        report(cd, cd->status);
        break;
    }

    case 0x75: /* abort file */
        if (cd->file_play && cd->status == ST_PLAY)
            cd->status = ST_PAUSE;
        cd->file_play = false;
        report(cd, cd->status);
        hirq |= HIRQ_EFLS;
        break;

    case 0xE0: /* authenticate device: the disc is always taken as genuine */
        cd->auth = cd->disc ? 4 : 0;
        report(cd, cd->status);
        hirq |= HIRQ_EFLS | HIRQ_CSCT;
        break;

    case 0xE1: /* is device authenticated */
        cd->cr[0] = (u16)(shown_status(cd) << 8);
        cd->cr[1] = c2 == 1 ? 0 : cd->auth; /* 1 asks about the MPEG card */
        cd->cr[2] = cd->cr[3] = 0;
        break;

    default:
        if (sat->verbose)
            hal_log("[cd] command %02X is not implemented", cmd);
        report(cd, cd->status);
        break;
    }

    cd->hirq |= hirq;
    cdblock_update_irq(sat);
}

/* ---- data transfer ------------------------------------------------------------------- */

static u8 xfer_byte(cdblock_t *cd)
{
    if (cd->xfer == XFER_INFO) {
        cd->xfer_bytes++;
        return cd->info_pos < cd->info_len ? cd->info[cd->info_pos++] : 0xFF;
    }
    if (cd->xfer == XFER_SECTORS && cd->xfer_index < cd->xfer_count) {
        const cd_sector_t *s = &cd->block[cd->part[cd->xfer_part][cd->xfer_first + cd->xfer_index]];
        u32 base;
        switch (cd->get_size) {
        case 2048: base = s->data[15] == 2 ? 24 : 16; break;
        case 2336: base = 16; break;
        case 2340: base = 12; break;
        default:   base = 0; break;
        }
        u8 v = s->data[base + cd->xfer_offset];
        cd->xfer_bytes++;
        if (++cd->xfer_offset >= (u32)cd->get_size) {
            cd->xfer_offset = 0;
            if (++cd->xfer_index == cd->xfer_count)
                cd->hirq |= HIRQ_EHST;
        }
        return v;
    }
    return 0xFF;
}

/* ---- bus ------------------------------------------------------------------------------ */

u32 cdblock_read(saturn_t *sat, u32 addr, unsigned size)
{
    if (sat->cdlle)
        return cdlle_host_read(sat->cdlle, addr, size);
    cdblock_t *cd = &sat->cd;
    u32 a = addr & 0xFFFFF;

    if ((a & 0x7FFFF) == 0x18000) { /* data transfer */
        u32 v = 0;
        for (unsigned i = 0; i < size; i++)
            v = (v << 8) | xfer_byte(cd);
        return v;
    }
    if (a < 0x90000)
        return 0xFFFFFFFFu >> (32 - size * 8);

    u16 v;
    switch (a & 0x3C) {
    case 0x08: v = cd->hirq; break;
    case 0x0C: v = cd->hirq_mask; break;
    case 0x18: v = cd->cr[0]; break;
    case 0x1C: v = cd->cr[1]; break;
    case 0x20: v = cd->cr[2]; break;
    case 0x24: v = cd->cr[3]; break;
    default:   v = 0; break;
    }
    if (size == 1)
        return (a & 1) ? (v & 0xFF) : (v >> 8);
    return v;
}

void cdblock_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    if (sat->cdlle) {
        cdlle_host_write(sat->cdlle, addr, value, size);
        return;
    }
    cdblock_t *cd = &sat->cd;
    u32 a = addr & 0xFFFFF;

    if ((a & 0x7FFFF) == 0x18000 && size >= 2) { /* data transfer, host to buffer */
        if (cd->xfer == XFER_PUT) {
            if (size == 4)
                put_word(cd, (u16)(value >> 16));
            put_word(cd, (u16)value);
        }
        return;
    }
    if (a < 0x90000 || size == 1)
        return;
    if (size == 4)
        value >>= 16;

    switch (a & 0x3C) {
    case 0x08: cd->hirq &= (u16)value; break;
    case 0x0C: cd->hirq_mask = (u16)value; cdblock_update_irq(sat); break;
    case 0x18: cd->cr[0] = (u16)value; cd->host_busy = true; break; /* a command is being written */
    case 0x1C: cd->cr[1] = (u16)value; break;
    case 0x20: cd->cr[2] = (u16)value; break;
    case 0x24:
        cd->cr[3] = (u16)value;
        execute(sat);
        cd->host_busy = false;
        cd->hold_report = true; /* give the host time to read the response */
        break;
    }
}

void cdblock_audio_sample(saturn_t *sat, s32 *left, s32 *right)
{
    cdblock_t *cd = &sat->cd;

    *left = *right = 0;
    if (cd->cdda_len < 2)
        return;
    *left = cd->cdda[cd->cdda_pos];
    *right = cd->cdda[(cd->cdda_pos + 1) % (CD_AUDIO_FIFO * 2)];
    cd->cdda_pos = (cd->cdda_pos + 2) % (CD_AUDIO_FIFO * 2);
    cd->cdda_len -= 2;
}

void cdblock_tick(saturn_t *sat, int cycles)
{
    cdblock_t *cd = &sat->cd;

    int per_line = sat->vdp2.cycles_per_line;

    if (per_line == CLOCK_320 || per_line <= 0) {
        cd->timer -= cycles;
    } else { /* the 352 dot clock: fewer drive cycles than CPU cycles */
        u64 scaled = (u64)cycles * CLOCK_320 + cd->clock_frac;
        cd->timer -= (s64)(scaled / (u64)per_line);
        cd->clock_frac = (u32)(scaled % (u64)per_line);
    }
    if (sat->cdlle) {
        /* only the elapsed time matters here: the next step is a slice away */
        cdlle_tick(sat->cdlle, (int)(SECTOR_CYCLES - cd->timer));
        cd->timer = SECTOR_CYCLES;
        return;
    }
    if (cd->seek_hold > 0)
        cd->seek_hold -= cycles;
    if (cd->timer > 0)
        return;
    cd->timer += SECTOR_CYCLES;
    if (cd->busy_steps)
        cd->busy_steps--;

    if (cd->pend_steps) {
        cd->status = ST_PAUSE;
        cd->seek_reading = false;
        cd->seek_hold = 0;
        if (!--cd->pend_steps)
            cd->hirq |= cd->pend_efls ? HIRQ_PEND | HIRQ_EFLS : HIRQ_PEND;
    } else if (cd->status == ST_SEEK && cd->seek_steps && !--cd->seek_steps) {
        cd->status = ST_PLAY;
        /* the block goes on answering seek through the first sector */
        cd->seek_reading = true;
    } else if (cd->status == ST_PLAY) {
        play_sector(sat);
        if (cd->seek_reading) {
            cd->seek_reading = false;
            cd->seek_hold = SEEK_HOLD_CYCLES;
        }
    }
    if (cd->hold_report)
        cd->hold_report = false;
    else if (!cd->host_busy)
        report(cd, cd->status | ST_PERIODIC);
    cd->hirq |= HIRQ_SCDQ;
    cdblock_update_irq(sat);
}

void cdblock_reset(saturn_t *sat)
{
    cdblock_t *cd = &sat->cd;
    disc_t *disc = cd->disc;

    memset(cd, 0, sizeof *cd);
    cd->disc = disc;
    if (sat->cdlle) {
        cdlle_reset(sat->cdlle);
        cd->timer = SECTOR_CYCLES;
        return;
    }
    cd->hirq = 0x0BE1;
    cd->hirq_mask = 0; /* as the YGR resets: no interrupt until a program
                        * asks for one */
    cd->cr[0] = 0x0043; /* "CDBLOCK" until the first report */
    cd->cr[1] = 0x4442;
    cd->cr[2] = 0x4C4F;
    cd->cr[3] = 0x434B;
    cd->cd_conn = 0xFF;
    cd->last_buffer = 0xFF;
    cd->get_size = 2048;
    cd->put_size = 2048;
    cd->free_blocks = CD_BLOCKS;
    cd->timer = SECTOR_CYCLES;
    for (int i = 0; i < CD_PARTITIONS; i++)
        reset_filter(&cd->filter[i], i);

    if (disc) {
        cd->status = ST_PAUSE;
        cd->fad = 150;
        cd->play_end = disc_leadout_fad(disc);
        update_position(cd);
    } else {
        cd->status = ST_NODISC;
        cd->fad = 0xFFFFFF;
        cd->ctrladdr = 0xFF; cd->track = 0xFF; cd->index = 0xFF;
    }
}
