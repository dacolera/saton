/* Saton: command line front end (headless for now). */
#include "saturn.h"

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
        "\n"
        "options:\n"
        "  --steps N    master CPU instructions to run (default 1000000)\n"
        "  --trace      print every executed instruction\n"
        "  --verbose    log accesses to unmapped addresses\n",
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

int main(int argc, char **argv)
{
    const char *bios = NULL, *bin = NULL;
    u64 steps = 1000000;
    bool trace = false, verbose = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dasm") && i + 1 < argc)
            return do_dasm(argv[i + 1], i + 2 < argc ? (u32)strtoul(argv[i + 2], NULL, 16) : 0);
        else if (!strcmp(argv[i], "--bios") && i + 1 < argc) bios = argv[++i];
        else if (!strcmp(argv[i], "--bin") && i + 1 < argc)  bin = argv[++i];
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--trace"))   trace = true;
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else { usage(); return 1; }
    }
    if (!bios && !bin) { usage(); return 1; }

    saturn_t *sat = saturn_create();
    if (!sat) { fputs("out of memory\n", stderr); return 1; }
    sat->verbose = verbose;

    if (bios && !saturn_load_bios(sat, bios)) {
        fprintf(stderr, "cannot load BIOS %s (need a 512K image)\n", bios);
        return 1;
    }
    saturn_reset(sat);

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

    clock_t t0 = clock();
    u64 cycles = 0;
    for (u64 i = 0; i < steps; i++) {
        if (trace) {
            char text[64];
            u32 pc = sat->master.pc;
            u16 op = (u16)sh2_mem_read(&sat->master, pc, 2);
            printf("%08X: %04X  %s\n", (unsigned)pc, op, sh2_dasm(pc, op, text, sizeof text));
        }
        cycles += (u64)saturn_step(sat);
    }
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;

    dump_regs(&sat->master, "master");
    printf("%llu instructions, %llu cycles, %llu unmapped accesses",
           (unsigned long long)steps, (unsigned long long)cycles,
           (unsigned long long)sat->unmapped_count);
    if (secs > 0.01)
        printf(", %.1f MIPS", (double)steps / secs / 1e6);
    putchar('\n');

    saturn_destroy(sat);
    return 0;
}
