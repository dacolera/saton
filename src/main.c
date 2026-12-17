/* Saton: command line front end (headless for now). */
#include "saturn.h"
#include "disc.h"
#include "cdlle.h"
#include "hal.h"
#include "sound.h"
#include "control.h"
#include "gamedb.h"
#include "osd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void usage(void)
{
    fputs(
        "Saton, experimental Sega Saturn emulator\n"
        "\n"
        "  saton --bios FILE [options]        boot from a BIOS image (512K)\n"
        "  saton --bin FILE[@HEXADDR] [...]   run a raw SH-2 binary (default 06004000)\n"
        "  saton --dasm FILE [HEXBASE]        disassemble a raw SH-2 binary\n"
        "  saton --disc-info FILE [--verify]  show a disc image (CHD, CUE/BIN, ISO)\n"
        "  saton --send DIR COMMAND...        send commands to an emulator in control mode\n"
        "                                     and print its answer (exit 2 on an anomaly)\n"
        "\n"
        "options:\n"
        "  --disc FILE  disc image to put in the drive (CHD, CUE/BIN or ISO)\n"
        "  --cd-rom FILE  run the CD block's own firmware (a 64K CD block ROM dump)\n"
        "               instead of emulating it at the command level\n"
        "  --steps N    master CPU instructions to run (default 1000000)\n"
        "  --frames N   run until video frame N instead of counting instructions\n"
        "  --window     open a window and play (Esc quits)\n"
        "               arrows, Enter = Start, Z X C = A B C, A S D = X Y Z, Q W = L R\n"
        "               save states: F2 save, F4 load, F6 and F7 the slot (1 to 9) down\n"
        "               and up; on a controller Select with R, L, right and left\n"
        "  --fullscreen like --window, covering the whole screen\n"
        "  --aspect A   4:3 (default, bars at the sides of a wider screen) or fill\n"
        "               (stretched over the whole screen)\n"
        "  --scale S    sharp (default: whole numbers first, only the rest smoothed)\n"
        "               or nearest (no filter at all)\n"
        "  --stall-exit N  quit when the picture has not changed for N seconds\n"
        "  --autoplay   press buttons without anyone at the keyboard: A and C in turns, Start\n"
        "               now and then during the first 90 seconds and whenever the picture stops\n"
        "  --backup FILE  keep the backup RAM (game saves) in FILE; with --window it is\n"
        "               kept in the user's data directory unless --no-backup is given\n"
        "  --volume N   sound volume with --window, 0 to 100 (default 100, 0 = no sound)\n"
        "  --latency MS time between the console making a sound and the speaker playing it,\n"
        "               20 to 250 (default 60); more is safer on a busy machine\n"
        "  --pad F:HEX  from video frame F on, pad 1 reads HEX (active low, FFFF = idle);\n"
        "               may be given several times, in frame order\n"
        "  --port1 TYPE what port 1 has: pad (default) or 3d, the 3D Control Pad in analog\n"
        "               mode (stick and triggers from the first controller's)\n"
        "  --port2 TYPE what port 2 has: none (default), pad or 3d; with one, the first\n"
        "               controller plays on port 1 and the second on port 2, otherwise every\n"
        "               controller plays on port 1; keyboard on either port is the Saturn\n"
        "               keyboard, played on the computer's (Esc no longer quits), with\n"
        "               every controller on the other port\n"
        "  --ppm FILE   save the last complete frame as a PPM image\n"
        "  --state FILE start from a save state (made in control mode with save)\n"
        "  --wav FILE   record the sound output (44.1 kHz, 16 bit, stereo)\n"
        "  --cart TYPE  what is in the cartridge slot: ram4m (default), ram1m, none,\n"
        "               modem (the Saturn modem, with no telephone line) or rom:PATH,\n"
        "               a game's ROM cartridge dump;\n"
        "               the 4M extended RAM cartridge also serves the games made for the 1M one\n"
        "  --region N   SMPC area code: 1 Japan, 4 North America, 12 Europe...\n"
        "               (default: from the disc, North America when it allows it)\n"
        "  --trace      print every executed instruction\n"
        "  --trace-after N  start tracing only after N instructions\n"
        "  --verbose    log accesses to unmapped addresses\n"
        "  --no-threads draw the picture on the same thread as everything else\n"
        "  --no-jit     interpret the main CPUs instead of translating their code\n"
        "  --cpu-slice N  cycles the main CPU runs before the second one catches up\n"
        "               (default 64; 0 = after every instruction, exact and slower)\n"
        "  --control DIR  control mode: wait for commands at DIR/saton.sock (see --send);\n"
        "               step N, hold BUTTONS, press BUTTONS [N], shot [FILE], peek ADDR LEN,\n"
        "               poke ADDR VALUE [SIZE], save [FILE], load [FILE], speed real|max,\n"
        "               status, quit\n",
        stderr);
}

static u8 *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); return NULL; }
    u8 *buf = malloc((size_t)len + 1);
    if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); buf = NULL; }
    fclose(f);
    *size = (size_t)len;
    return buf;
}

static void dump_regs(const sh2_t *s, const char *name)
{
    printf("%s  PC=%08X PR=%08X SR=%03X GBR=%08X VBR=%08X MACH=%08X MACL=%08X\n",
           name, (unsigned)s->pc, (unsigned)s->pr, (unsigned)s->sr, (unsigned)s->gbr,
           (unsigned)s->vbr, (unsigned)s->mach, (unsigned)s->macl);
    for (int i = 0; i < 16; i++)
        printf("  R%-2d=%08X%s", i, (unsigned)s->r[i], (i & 3) == 3 ? "\n" : "");
}

static int do_dasm(const char *path, u32 base)
{
    size_t size;
    u8 *buf = read_file(path, &size);
    if (!buf) { fprintf(stderr, "cannot read %s\n", path); return 1; }
    for (size_t i = 0; i + 1 < size; i += 2) {
        char text[64];
        u16 op = (u16)be_read(buf + i, 2);
        printf("%08X: %04X  %s\n", (unsigned)(base + i), op,
               sh2_dasm(base + (u32)i, op, text, sizeof text));
    }
    free(buf);
    return 0;
}

/* WAV header for 16 bit stereo at 44.1 kHz; written again at the end with
 * the real length. */
static void wav_header(FILE *f, u32 frames)
{
    u8 h[44] = "RIFF....WAVEfmt ";
    u32 bytes = frames * 4;

    h[4] = (u8)(bytes + 36); h[5] = (u8)((bytes + 36) >> 8); h[6] = (u8)((bytes + 36) >> 16); h[7] = (u8)((bytes + 36) >> 24);
    h[16] = 16; h[20] = 1; h[22] = 2;
    h[24] = 0x44; h[25] = 0xAC;               /* 44100 */
    h[28] = 0x10; h[29] = 0xB1; h[30] = 0x02; /* 176400 bytes per second */
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4);
    h[40] = (u8)bytes; h[41] = (u8)(bytes >> 8); h[42] = (u8)(bytes >> 16); h[43] = (u8)(bytes >> 24);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

static int do_disc_info(const char *path, bool verify)
{
    char err[256] = "";
    disc_t *d = disc_open(path, err, sizeof err);
    if (!d) { fprintf(stderr, "%s: %s\n", path, err); return 1; }

    printf("%d tracks, lead-out at FAD %u\n", disc_track_count(d), (unsigned)disc_leadout_fad(d));
    for (int i = 0; i < disc_track_count(d); i++) {
        const disc_track_t *t = disc_track(d, i);
        printf("  track %2d  %-5s  FAD %6u  (%u sectors)\n", t->number, t->audio ? "audio" : "data",
               (unsigned)t->fad, (unsigned)t->frames);
    }

    u8 sec[DISC_SECTOR_SIZE];
    if (disc_read_sector(d, 150, sec)) {
        char text[49];
        memcpy(text, sec + 16, 48);
        text[48] = '\0';
        for (int i = 0; i < 48; i++)
            if (text[i] < 32 || text[i] > 126) text[i] = '.';
        printf("sector header: mode %d, address %02X:%02X:%02X\n", sec[15], sec[12], sec[13], sec[14]);
        printf("system ID: \"%.16s\"  maker: \"%.16s\"  product: \"%.16s\"\n", text, text + 16, text + 32);
    } else {
        printf("cannot read the first sector\n");
    }

    int rc = 0;
    if (verify) {
        u32 hunks = 0, unsupported = 0;
        long bad = disc_verify(d, &hunks, &unsupported);
        if (bad < 0) {
            printf("verify: only CHD images carry checksums\n");
        } else {
            printf("verify: %u hunks, %ld bad, %u skipped (codec not known)\n",
                   (unsigned)hunks, bad, (unsigned)unsupported);
            rc = bad ? 1 : 0;
        }
    }
    disc_close(d);
    return rc;
}

/* The SMPC area code a disc asks for, from the area symbols in its
 * header: North America when it allows it, then Japan, then the rest.
 * 0 (the default) when the disc has no Saturn header. */
static u8 disc_region(disc_t *d)
{
    static const struct { char sym; u8 code; } order[] = {
        { 'U', 4 }, { 'J', 1 }, { 'T', 2 }, { 'E', 12 }, { 'B', 5 }, { 'K', 6 }, { 'A', 10 }, { 'L', 13 },
    };
    u8 sec[2352];
    if (!disc_read_sector(d, 150, sec) || memcmp(sec + 16, "SEGA SEGASATURN", 15))
        return 0;
    const u8 *areas = sec + 16 + 0x40;
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if (memchr(areas, order[i].sym, 10))
            return order[i].code;
    return 0;
}

/* Control mode, the other side: the commands go as one request. */
static int do_send(const char *dir, int n, char **cmds)
{
    char path[1024], req[16384];
    size_t len = 0;
    snprintf(path, sizeof path, "%s/saton.sock", dir);
    for (int i = 0; i < n && len < sizeof req - 2; i++)
        len += (size_t)snprintf(req + len, sizeof req - len, "%s\n", cmds[i]);
    if (len >= sizeof req)
        len = sizeof req - 1;
    char *reply = NULL;
    size_t rlen = 0;
    if (!hal_ctl_request(path, req, len, &reply, &rlen)) {
        fprintf(stderr, "nobody is listening at %s\n", path);
        return 3;
    }
    fwrite(reply, 1, rlen, stdout);
    int code = strstr(reply, "\"anomaly\": null") ? 0 : 2;
    free(reply);
    return code;
}

/* For play: the disc image goes into memory before the console runs on,
 * so that a seek of the drive never holds up a frame. Runs without a
 * window still read on demand, so a sweep of many games at once does not
 * hold every image whole. */
static void preload_disc(disc_t *d)
{
    if (!d)
        return;
    struct timespec a, b;
    timespec_get(&a, TIME_UTC);
    s64 n = disc_preload(d);
    timespec_get(&b, TIME_UTC);
    if (n > 0)
        fprintf(stderr, "disc: %lld MB read into memory in %.1f s\n", (long long)(n >> 20),
                (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9);
}

/* Save states of play: a file a slot for each disc, in the user's data
 * directory next to the backup RAM ("Name (USA).state1"). */
#define STATE_SLOTS 9

static bool play_state_path(const char *disc, int slot, char *out, size_t cap)
{
    const char *base = disc ? strrchr(disc, '/') : NULL;
    base = base ? base + 1 : disc ? disc : "bios";
    const char *dot = strrchr(base, '.');
    int len = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
    char name[512];
    snprintf(name, sizeof name, "%.*s.state%d", len, base, slot);
    return hal_data_path(name, out, cap);
}

/* Does what the player asked for (HAL_ACTION_*) and says so on the screen.
 * Returns true when a state was loaded. Loading keeps the backup RAM as it
 * is now: a game saved after the state was made stays saved. */
static bool play_state_actions(saturn_t *sat, const char *disc, unsigned actions,
                               int *slot, osd_t *osd)
{
    char msg[32], path[1024], err[256] = "";
    bool loaded = false;
    if (actions & HAL_ACTION_NEXT_SLOT)
        *slot = *slot % STATE_SLOTS + 1;
    if (actions & HAL_ACTION_PREV_SLOT)
        *slot = (*slot + STATE_SLOTS - 2) % STATE_SLOTS + 1;
    snprintf(msg, sizeof msg, "SLOT %d", *slot);
    if (!(actions & (HAL_ACTION_SAVE_STATE | HAL_ACTION_LOAD_STATE))) {
        osd_show(osd, msg, 120);
        return false;
    }
    if (!play_state_path(disc, *slot, path, sizeof path)) {
        fprintf(stderr, "state: no data directory to keep it in\n");
        snprintf(msg, sizeof msg, "STATE %d FAILED", *slot);
    } else if (actions & HAL_ACTION_SAVE_STATE) {
        bool ok = saturn_state_save(sat, path, err, sizeof err);
        fprintf(stderr, "state: %s\n", ok ? path : err);
        snprintf(msg, sizeof msg, "STATE %d %s", *slot, ok ? "SAVED" : "FAILED");
    } else {
        hal_file_t *f = hal_file_open(path, err, sizeof err);
        if (!f) {
            snprintf(msg, sizeof msg, "STATE %d EMPTY", *slot);
        } else {
            hal_file_close(f);
            static u8 backup[sizeof sat->backup];
            memcpy(backup, sat->backup, sizeof backup);
            loaded = saturn_state_load(sat, path, err, sizeof err);
            memcpy(sat->backup, backup, sizeof backup);
            fprintf(stderr, "state: %s\n", loaded ? path : err);
            snprintf(msg, sizeof msg, "STATE %d %s", *slot, loaded ? "LOADED" : "FAILED");
        }
    }
    osd_show(osd, msg, 120);
    return loaded;
}

int main(int argc, char **argv)
{
    if (!hal_platform_init()) { /* before anything else: see hal.h */
        fprintf(stderr, "this platform cannot run the emulator\n");
        return 1;
    }
    const char *bios = NULL, *bin = NULL, *ppm = NULL, *disc = NULL, *wav = NULL, *cd_rom = NULL;
    u64 steps = 1000000, frames = 0, trace_after = 0;
    u8 port_dev[2] = { SMPC_DEV_PAD, SMPC_DEV_NONE };
    bool port2_given = false;
    unsigned region = 0;
    int cart = SAT_CART_RAM4M;
    bool cart_given = false;
    const char *cart_rom = NULL;   /* a ROM cartridge dump asked for with --cart rom:PATH */
    const char *needs = NULL;      /* what the game needs and is missing */
    int cpu_slice = -1;
    bool jit = true;
    bool trace = false, verbose = false, threads = true, use_window = false, fullscreen = false;
    bool fill = false, sharp = true;
    int stall_exit = 0;
    bool autoplay = false;
    int volume = 100, latency = SOUND_LATENCY_MS;
    const char *backup_arg = NULL;
    bool no_backup = false;
    struct { u64 frame; u16 pad; } script[64];
    int nscript = 0, script_pos = 0;

    const char *control_dir = NULL, *state_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--send") && i + 1 < argc)
            return do_send(argv[i + 1], argc - i - 2, argv + i + 2);
        else if (!strcmp(argv[i], "--control") && i + 1 < argc) control_dir = argv[++i];
        else if (!strcmp(argv[i], "--dasm") && i + 1 < argc)
            return do_dasm(argv[i + 1], i + 2 < argc ? (u32)strtoul(argv[i + 2], NULL, 16) : 0);
        else if (!strcmp(argv[i], "--disc-info") && i + 1 < argc)
            return do_disc_info(argv[i + 1], i + 2 < argc && !strcmp(argv[i + 2], "--verify"));
        else if (!strcmp(argv[i], "--bios") && i + 1 < argc) bios = argv[++i];
        else if (!strcmp(argv[i], "--bin") && i + 1 < argc)  bin = argv[++i];
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--cd-rom") && i + 1 < argc) cd_rom = argv[++i];
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) state_path = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else if (!strcmp(argv[i], "--pad") && i + 1 < argc && nscript < 64) {
            char *sep = NULL;
            script[nscript].frame = strtoull(argv[++i], &sep, 0);
            script[nscript++].pad = (u16)(*sep == ':' ? strtoul(sep + 1, NULL, 16) : 0xFFFF);
        }
        else if (!strcmp(argv[i], "--region") && i + 1 < argc) region = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--cart") && i + 1 < argc) {
            const char *t = argv[++i];
            cart_given = true;
            if (!strcmp(t, "ram4m"))      cart = SAT_CART_RAM4M;
            else if (!strcmp(t, "ram1m")) cart = SAT_CART_RAM1M;
            else if (!strcmp(t, "none"))  cart = SAT_CART_NONE;
            else if (!strcmp(t, "modem")) cart = SAT_CART_MODEM;
            else if (!strncmp(t, "rom:", 4) && t[4]) { cart = SAT_CART_ROM; cart_rom = t + 4; }
            else { usage(); return 1; }
        }
        else if (!strcmp(argv[i], "--trace"))   trace = true;
        else if (!strcmp(argv[i], "--window"))  use_window = true;
        else if (!strcmp(argv[i], "--fullscreen")) use_window = fullscreen = true;
        else if (!strcmp(argv[i], "--aspect") && i + 1 < argc) {
            const char *a = argv[++i];
            if (!strcmp(a, "fill")) fill = true;
            else if (!strcmp(a, "4:3")) fill = false;
            else { fprintf(stderr, "--aspect takes 4:3 or fill\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
            const char *a = argv[++i];
            if (!strcmp(a, "nearest")) sharp = false;
            else if (!strcmp(a, "sharp")) sharp = true;
            else { fprintf(stderr, "--scale takes sharp or nearest\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--stall-exit") && i + 1 < argc) stall_exit = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--autoplay")) autoplay = true;
        else if ((!strcmp(argv[i], "--port1") || !strcmp(argv[i], "--port2")) && i + 1 < argc) {
            int n = argv[i][6] - '1';
            const char *t = argv[++i];
            if (n)
                port2_given = true;
            if (!strcmp(t, "pad"))                port_dev[n] = SMPC_DEV_PAD;
            else if (!strcmp(t, "3d"))            port_dev[n] = SMPC_DEV_ANALOG;
            else if (!strcmp(t, "keyboard"))      port_dev[n] = SMPC_DEV_KEYBOARD;
            else if (!strcmp(t, "none") && n)     port_dev[n] = SMPC_DEV_NONE;
            else { fprintf(stderr, "--port%d: unknown type %s\n", n + 1, t); return 1; }
        }
        else if (!strcmp(argv[i], "--volume") && i + 1 < argc) volume = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--backup") && i + 1 < argc) backup_arg = argv[++i];
        else if (!strcmp(argv[i], "--no-backup")) no_backup = true;
        else if (!strcmp(argv[i], "--latency") && i + 1 < argc) latency = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--trace-after") && i + 1 < argc) { trace = true; trace_after = strtoull(argv[++i], NULL, 0); }
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "--no-threads")) threads = false;
        else if (!strcmp(argv[i], "--no-jit")) jit = false;
        else if (!strcmp(argv[i], "--cpu-slice") && i + 1 < argc) cpu_slice = atoi(argv[++i]);
        else { usage(); return 1; }
    }
    if (!bios && !bin) { usage(); return 1; }

    saturn_t *sat = saturn_create();
    if (!sat) { fputs("out of memory\n", stderr); return 1; }
    sat->verbose = verbose;
    sat->vdp2.render = ppm != NULL || use_window || autoplay || stall_exit || control_dir;
    sat->smpc.region = (u8)(region & 0xF);
    if (jit && !trace)
        saturn_jit_start(sat); /* where it cannot be had, everything is interpreted */
    if (cpu_slice >= 0)
        sat->cpu_slice = cpu_slice;
    if (sat->vdp2.render && threads)
        vdp2_thread_start(sat);

    game_id_t game = { "", "" };
    const game_profile_t *profile = NULL;
    if (disc) {
        char err[256] = "";
        sat->cd.disc = disc_open(disc, err, sizeof err);
        if (!sat->cd.disc) {
            fprintf(stderr, "%s: %s\n", disc, err);
            return 1;
        }
        if (!region)
            sat->smpc.region = disc_region(sat->cd.disc);
        if (game_id_read(sat->cd.disc, &game)) {
            profile = game_profile_find(&game);
            /* the cartridge a game came with, unless one was asked for */
            if (profile && profile->cart >= 0 && !cart_given)
                cart = profile->cart;
            if (profile)
                needs = profile->needs;
            /* the keyboard a game is made for, unless port 2 was set */
            if (profile && profile->keyboard && !port2_given)
                port_dev[1] = SMPC_DEV_KEYBOARD;
        }
    }
    /* a game's ROM cartridge: the dump asked for, or the one the profile
     * names, looked for next to the BIOS */
    static char rom_path[4096];
    if (cart == SAT_CART_ROM && !cart_rom && profile && profile->cart_rom) {
        const char *slash = bios ? strrchr(bios, '/') : NULL;
        int dir = slash ? (int)(slash - bios) + 1 : 0;
        snprintf(rom_path, sizeof rom_path, "%.*s%s", dir, bios ? bios : "", profile->cart_rom);
        cart_rom = rom_path;
    }
    if (cart == SAT_CART_ROM) {
        char err[256] = "";
        if (cart_rom && saturn_load_cart_rom(sat, cart_rom, err, sizeof err))
            needs = NULL;
        else {
            if (cart_given) {
                fprintf(stderr, "%s\n", cart_rom ? err : "no ROM cartridge dump given");
                return 1;
            }
            cart = SAT_CART_NONE;
        }
    }
    if (needs)
        fprintf(stderr, "%s %s needs %s%s%s, which the emulator does not have\n",
                game.product, game.version, needs,
                profile && profile->cart_rom ? ": put a dump named " : "",
                profile && profile->cart_rom ? profile->cart_rom : "");
    if (cart != SAT_CART_ROM)
        saturn_set_cart(sat, cart);
    if (bios && !saturn_load_bios(sat, bios)) {
        fprintf(stderr, "cannot load BIOS %s (need a 512K image)\n", bios);
        return 1;
    }
    if (cd_rom) {
        static u8 rom[0x10000];
        FILE *f = fopen(cd_rom, "rb");
        if (!f || fread(rom, 1, sizeof rom, f) != sizeof rom) {
            fprintf(stderr, "%s: not a 64K CD block ROM\n", cd_rom);
            return 1;
        }
        fclose(f);
        sat->cdlle = cdlle_create(sat, rom);
        if (!sat->cdlle) { fputs("out of memory\n", stderr); return 1; }
    }
    saturn_reset(sat);
    if (profile && profile->dma_end_off_blank)
        sat->dma_end_off_blank = true;

    /* The backup RAM lives on between runs when playing in a window, or
     * when a file is named. Runs that only make pictures start from an
     * empty one, so that they always give the same frames. */
    char backup_path[1024] = "";
    static u8 backup_saved[sizeof sat->backup], backup_seen[sizeof sat->backup];
    if (!no_backup && backup_arg)
        snprintf(backup_path, sizeof backup_path, "%s", backup_arg);
    else if (!no_backup && use_window && !hal_data_path("backup.bin", backup_path, sizeof backup_path))
        fprintf(stderr, "backup RAM: no data directory, saves are lost on exit\n");
    if (*backup_path) {
        char err[256] = "";
        hal_file_t *f = hal_file_open(backup_path, err, sizeof err);
        if (f && hal_file_size(f) == (int64_t)sizeof sat->backup &&
            hal_file_read(f, 0, sat->backup, sizeof sat->backup))
            fprintf(stderr, "backup RAM: %s\n", backup_path);
        else
            fprintf(stderr, "backup RAM: %s (new)\n", backup_path);
        if (f)
            hal_file_close(f);
        memcpy(backup_saved, sat->backup, sizeof backup_saved);
        memcpy(backup_seen, sat->backup, sizeof backup_seen);
    }
    /* An empty backup RAM is what a console has before its first setup;
     * many games then only ask for the memory manager. It starts out
     * formatted instead, as after that setup: "BackUpRam Format" four
     * times at the start, in the odd bytes, and nothing saved. */
    bool backup_empty = true;
    for (size_t k = 0; k < sizeof sat->backup && backup_empty; k++)
        backup_empty = sat->backup[k] == 0;
    if (backup_empty)
        for (int k = 0; k < 64; k++)
            sat->backup[2 * k + 1] = (u8)"BackUpRam Format"[k % 16];

    if (bin) {
        char path[1024];
        u32 addr = 0x06004000;
        snprintf(path, sizeof path, "%s", bin);
        char *at = strrchr(path, '@');
        if (at) { *at = '\0'; addr = (u32)strtoul(at + 1, NULL, 16); }

        size_t size;
        u8 *buf = read_file(path, &size);
        if (!buf) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        for (size_t i = 0; i < size; i++)
            saturn_write(sat, addr + (u32)i, buf[i], 1);
        free(buf);

        sat->master.pc = addr;
        if (!bios) {
            sat->master.r[15] = 0x06002000;
            sat->master.vbr = 0x06000000;
        }
    }

    if (state_path) {
        char err[256] = "";
        if (!saturn_state_load(sat, state_path, err, sizeof err)) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        fprintf(stderr, "state %s loaded, frame %llu\n", state_path, (unsigned long long)sat->vdp2.frame);
    }

    hal_video_t *win = NULL;
    if (use_window) {
        char err[256] = "";
        win = hal_video_open("Saton", 704, 528, fullscreen, err, sizeof err);
        if (!win) {
            fprintf(stderr, "cannot open a window: %s\n", err);
            return 1;
        }
        hal_video_view(win, fill, sharp);
        preload_disc(sat->cd.disc);
        if (!frames && steps == 1000000)
            steps = UINT64_MAX; /* run until the window is closed */
        if (port_dev[0] == SMPC_DEV_KEYBOARD || port_dev[1] == SMPC_DEV_KEYBOARD)
            hal_input_keyboard(win, true);
    }
    control_t *ctl = NULL;
    if (control_dir) {
        char err[256] = "";
        ctl = control_open(control_dir, win != NULL, err, sizeof err);
        if (!ctl) {
            fprintf(stderr, "control mode: %s\n", err);
            return 1;
        }
        if (!frames)
            steps = UINT64_MAX;
        if (game.product[0]) {
            char id[24];
            snprintf(id, sizeof id, "%s %s", game.product, game.version);
            for (char *p = id; *p; p++)
                if (*p < 32 || *p > 126 || *p == '"' || *p == '\\')
                    *p = '?'; /* it goes into JSON as it is */
            control_set_game(ctl, id, needs);
        }
        fprintf(stderr, "control mode: waiting for commands at %s/saton.sock\n", control_dir);
    }
    u64 shown = 0, stall_since = 0;
    u32 stall_hash = 0;
    u16 script_pad = 0xFFFF;

    hal_audio_t *audio = NULL;
    static sound_out_t sound;
    if (win && volume > 0) {
        char err[256] = "";
        if (latency < SOUND_LATENCY_MIN) latency = SOUND_LATENCY_MIN;
        if (latency > SOUND_LATENCY_MAX) latency = SOUND_LATENCY_MAX;
        audio = hal_audio_open("Saton", volume, latency, err, sizeof err);
        if (!audio)
            fprintf(stderr, "no sound: %s\n", err); /* carry on silent */
    }
    sound_out_init(&sound, audio);
    u64 late_frames = 0;
    s64 latest = 0;
    u64 latest_frame = 0;

    FILE *wav_file = NULL;
    u32 wav_frames = 0;
    s64 wav_peak = 0;
    if (wav) {
        wav_file = fopen(wav, "wb");
        if (!wav_file) {
            fprintf(stderr, "cannot write %s\n", wav);
            return 1;
        }
        wav_header(wav_file, 0);
    }

    static osd_t osd;
    int state_slot = 1;

    clock_t t0 = clock();
    u64 cycles = 0;
    u64 executed = 0;
    if (frames)
        steps = UINT64_MAX;
    for (u64 i = 0; i < steps && (!frames || sat->vdp2.frame < frames); i++, executed++) {
        if (trace && i >= trace_after) {
            char text[64];
            u32 pc = sat->master.pc;
            u16 op = (u16)sh2_mem_read(&sat->master, pc, 2);
            printf("%08X: %04X  %s\n", (unsigned)pc, op, sh2_dasm(pc, op, text, sizeof text));
        }
        /* a whole turn of the CPUs at a time, unless instructions are
         * being counted or printed */
        cycles += (u64)(steps == UINT64_MAX && !trace ? saturn_run(sat) : saturn_step(sat));

        if (sat->vdp2.frame == shown)
            continue;
        shown = sat->vdp2.frame; /* one frame went by */
        if (hal_quit_requested()) {
            fprintf(stderr, "asked to stop, quitting at frame %llu\n", (unsigned long long)shown);
            break;
        }
        if (wav_file) {
            for (int k = 0; k < sat->scsp.audio_len * 2; k++) {
                s16 v = sat->scsp.audio[k];
                fputc(v & 0xFF, wav_file);
                fputc((v >> 8) & 0xFF, wav_file);
                if (v > wav_peak) wav_peak = v;
                if (-v > wav_peak) wav_peak = -v;
            }
            wav_frames += (u32)sat->scsp.audio_len;
        }
        /* a game writes its save in many small steps: the file is written
         * once the backup RAM has stayed the same for a second */
        if (*backup_path && shown % 60 == 0 && memcmp(sat->backup, backup_saved, sizeof backup_saved)) {
            if (!memcmp(sat->backup, backup_seen, sizeof backup_seen)) {
                if (hal_file_save(backup_path, sat->backup, sizeof sat->backup))
                    memcpy(backup_saved, sat->backup, sizeof backup_saved);
                else
                    fprintf(stderr, "backup RAM: cannot write %s\n", backup_path);
            }
            memcpy(backup_seen, sat->backup, sizeof backup_seen);
        }
        if (!ctl || control_realtime(ctl))
            sound_out_push(&sound, sat->scsp.audio, sat->scsp.audio_len);
        sat->scsp.audio_len = 0;
        while (script_pos < nscript && script[script_pos].frame <= shown)
            sat->smpc.pad1 = script_pad = script[script_pos++].pad;
        /* the keyboard works together with a scripted pad (active low) */
        hal_input_t in = { .keys = 0xFFFF, .all = 0xFFFF, .pad = { 0xFFFF, 0xFFFF },
                           .analog = { { 128, 128, 0, 0 }, { 128, 128, 0, 0 } } };
        if (win) {
            hal_video_present(win, osd_frame(&osd, sat->vdp2.out, VDP2_MAX_W, sat->vdp2.out_w,
                                             sat->vdp2.out_h),
                              VDP2_MAX_W, sat->vdp2.out_w, sat->vdp2.out_h);
            if (!hal_input_poll(win, &in))
                break;
            /* in control mode the states are the controller's business */
            if (in.actions && !ctl && play_state_actions(sat, disc, in.actions, &state_slot, &osd)) {
                /* the state brought its own frame count back */
                shown = sat->vdp2.frame;
                if (stall_since > shown)
                    stall_since = shown;
            }
        }
        /* with something on port 2 the controllers split between the ports,
         * otherwise they all play on port 1 with the keyboard; with the
         * Saturn keyboard on a port, the keyboard is that and the
         * controllers all play on the other */
        bool kb = port_dev[0] == SMPC_DEV_KEYBOARD || port_dev[1] == SMPC_DEV_KEYBOARD;
        bool two = port_dev[1] != SMPC_DEV_NONE && !kb;
        u16 keys = kb ? in.all : (u16)(in.keys & (two ? in.pad[0] : in.all));
        memcpy(sat->smpc.dev, port_dev, sizeof port_dev);
        memcpy(sat->smpc.analog, in.analog, sizeof in.analog);
        sat->smpc.pad2 = two ? in.pad[1] : kb ? in.all : 0xFFFF;
        if (port_dev[0] == SMPC_DEV_KEYBOARD)
            keys = 0xFFFF;
        memcpy(sat->smpc.kb, in.kb, sizeof in.kb);
        if (ctl)
            control_keys(ctl, sat->smpc.kb);
        sat->smpc.pad1 = (u16)(keys & script_pad);
        if (autoplay) {
            u64 still = shown - stall_since;
            u16 pad = 0xFFFF;
            if (shown % 120 < 8)        pad &= 0xFBFF; /* A */
            if ((shown + 60) % 120 < 8) pad &= 0xFDFF; /* C */
            if ((shown < 5400 && shown % 300 >= 150 && shown % 300 < 158) ||
                (still >= 480 && still % 480 < 8))
                pad &= 0xF7FF;                         /* Start */
            sat->smpc.pad1 &= pad;
        }
        if (stall_exit || autoplay) {
            u32 h = 2166136261u;
            for (int y = 0; y < sat->vdp2.out_h; y += 4)
                for (int x = 0; x < sat->vdp2.out_w; x += 4)
                    h = (h ^ sat->vdp2.out[y * VDP2_MAX_W + x]) * 16777619u;
            if (h != stall_hash) { stall_hash = h; stall_since = shown; }
            if (stall_exit && shown - stall_since > (u64)stall_exit * 60) {
                printf("picture unchanged for %d seconds, stopping at frame %llu\n",
                       stall_exit, (unsigned long long)shown);
                break;
            }
        }
        if (ctl) {
            /* the request moves on; between requests the console waits,
             * with the window still answering */
            control_frame(ctl, sat);
            while (control_paused(ctl) && !control_quit(ctl) && !hal_quit_requested()) {
                if (win) {
                    hal_video_present(win, sat->vdp2.out, VDP2_MAX_W, sat->vdp2.out_w, sat->vdp2.out_h);
                    if (!hal_input_poll(win, &in))
                        goto window_closed;
                    keys = kb ? in.all : (u16)(in.keys & (two ? in.pad[0] : in.all));
                    sat->smpc.pad2 = two ? in.pad[1] : kb ? in.all : 0xFFFF;
                    if (port_dev[0] == SMPC_DEV_KEYBOARD)
                        keys = 0xFFFF;
                    memcpy(sat->smpc.kb, in.kb, sizeof in.kb);
                    memcpy(sat->smpc.analog, in.analog, sizeof in.analog);
                }
                control_poll(ctl, sat, 15);
            }
            if (control_quit(ctl))
                break;
            /* a state loaded meanwhile brought its own frame count back */
            shown = sat->vdp2.frame;
            if (stall_since > shown)
                stall_since = shown;
            sat->smpc.pad1 = (u16)(keys & script_pad & control_pad(ctl));
        }
        if (win && (!ctl || control_realtime(ctl))) {
            /* 263 lines at 15734.26 Hz: 59.83 frames per second */
            s64 late = hal_video_wait_frame(win, 16715200L);
            if (late > 1000000) /* more than a millisecond */
                late_frames++;
            if (late > latest) {
                latest = late;
                latest_frame = shown;
            }
        }
    }
    if (0) {
window_closed:
        fprintf(stderr, "window closed, quitting at frame %llu\n", (unsigned long long)shown);
    }
    control_close(ctl);
    hal_video_close(win);
    osd_free(&osd);
    if (*backup_path && memcmp(sat->backup, backup_saved, sizeof backup_saved) &&
        !hal_file_save(backup_path, sat->backup, sizeof sat->backup))
        fprintf(stderr, "backup RAM: cannot write %s\n", backup_path);
    if (win)
        printf("pace: %llu of %llu frames late, the latest by %.1f ms (frame %llu)\n",
               (unsigned long long)late_frames, (unsigned long long)shown, (double)latest / 1e6,
               (unsigned long long)latest_frame);
    if (audio)
        printf("sound output: %d Hz, %u underruns; device held %.0f to %.0f ms (target %.0f); "
               "speed %+.2f%% to %+.2f%%, %+.2f%% at the end\n", sound.rate, hal_audio_underruns(audio),
               sound.level_min * 1000.0 / sound.rate, sound.level_max * 1000.0 / sound.rate,
               sound.target * 1000.0 / sound.rate, (sound.speed_min - 1) * 100, (sound.speed_max - 1) * 100,
               (sound.speed - 1) * 100);
    hal_audio_close(audio);
    if (wav_file) {
        wav_header(wav_file, wav_frames);
        fclose(wav_file);
        printf("saved %s (%.1f s, peak %lld)\n", wav, wav_frames / 44100.0, (long long)wav_peak);
    }
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;

    dump_regs(&sat->master, "master");
    if (sat->slave_on)
        dump_regs(&sat->slave, "slave ");
    printf("frame %llu, line %d, slave %s, TVMD=%04X, SCU IMS=%04X IST=%04X\n",
           (unsigned long long)sat->vdp2.frame, sat->vdp2.line, sat->slave_on ? "on" : "off",
           sat->vdp2.reg[0], (unsigned)sat->scu.ims, (unsigned)sat->scu.ist);
printf("sound CPU: %s, PC=%06X SR=%04X, %llu instructions, SCIPD=%03X MCIPD=%03X\n",
           sat->smpc.sndres ? "off" : sat->sound_cpu.stopped ? "stopped" : "running",
           (unsigned)sat->sound_cpu.pc, sat->sound_cpu.sr,
           (unsigned long long)sat->sound_cpu.instructions, sat->scsp.scipd, sat->scsp.mcipd);
        printf("CD block: %llu commands, %llu sectors read, status %02X, FAD %u, HIRQ=%04X\n",
           (unsigned long long)sat->cd.commands, (unsigned long long)sat->cd.sectors_read,
           sat->cd.status, (unsigned)sat->cd.fad, sat->cd.hirq);
    if (verbose) {
        printf("VDP2 registers (non zero):");
        for (int i = 0, n = 0; i < 0x90; i++)
            if (sat->vdp2.reg[i])
                printf("%s %03X=%04X", (n++ % 8) ? "" : "\n ", i * 2, sat->vdp2.reg[i]);
        printf("\nVDP1 registers:");
        for (int i = 0; i < 0x18; i += 2)
            printf(" %02X=%04X", i, sat->vdp1.reg[i / 2]);
        printf("\nVDP1 commands drawn: %llu", (unsigned long long)sat->vdp1.commands);
        putchar('\n');
    }
    printf("%llu instructions, %llu cycles, %llu unmapped accesses",
           (unsigned long long)sat->master.executed, (unsigned long long)cycles,
           (unsigned long long)sat->unmapped_count);
    if (secs > 0.01)
        printf(", %.1f MIPS", (double)sat->master.executed / secs / 1e6);
    putchar('\n');

    if (ppm) {
        const vdp2_t *v = &sat->vdp2;
        FILE *f = v->out_w > 0 && v->out_h > 0 ? fopen(ppm, "wb") : NULL;
        if (!f) {
            fprintf(stderr, "cannot save %s (no complete frame yet?)\n", ppm);
        } else {
            fprintf(f, "P6\n%d %d\n255\n", v->out_w, v->out_h);
            for (int y = 0; y < v->out_h; y++)
                for (int x = 0; x < v->out_w; x++) {
                    u32 c = v->out[y * VDP2_MAX_W + x];
                    u8 px[3] = { (u8)(c >> 16), (u8)(c >> 8), (u8)c };
                    fwrite(px, 1, 3, f);
                }
            fclose(f);
            printf("saved %s (%dx%d)\n", ppm, v->out_w, v->out_h);
        }
    }

    saturn_destroy(sat);
    return 0;
}
