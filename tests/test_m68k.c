/* Tests for the 68000 core and the SCSP glue. Programs are hand assembled. */
#include "saturn.h"

#include <stdio.h>
#include <string.h>

static int checks, fails;

#define CHECK_EQ(a, b) do { \
    unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    checks++; \
    if (a_ != b_) { \
        fails++; \
        printf("FAIL %s:%d: %s = 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, #a, a_, b_); \
    } \
} while (0)

/* ---- flat 64K test machine ------------------------------------------------- */

static u8 ram[0x10000];
static m68k_t cpu;

static u32 flat_read(void *ctx, u32 addr, unsigned size)
{
    (void)ctx;
    return be_read(&ram[addr & 0xFFFE & ~(size - 1)] + (size == 1 ? (addr & 1) : 0), size);
}

static void flat_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    (void)ctx;
    be_write(&ram[addr & 0xFFFE & ~(size - 1)] + (size == 1 ? (addr & 1) : 0), value, size);
}

#define PROGRAM(...) do { \
    static const u16 words_[] = { __VA_ARGS__ }; \
    load(0x400, words_, (int)(sizeof words_ / sizeof words_[0])); \
} while (0)

static void load(u32 at, const u16 *words, int n)
{
    for (int i = 0; i < n; i++)
        be_write(&ram[at + (u32)i * 2], words[i], 2);
}

static void start(void)
{
    m68k_bus_t bus = { NULL, flat_read, flat_write };

    memset(ram, 0, sizeof ram);
    be_write(&ram[0], 0x8000, 4); /* initial SSP */
    be_write(&ram[4], 0x0400, 4); /* initial PC */
    m68k_init(&cpu, &bus);
    m68k_reset(&cpu);
}

static void step(int n) { while (n--) m68k_step(&cpu); }
#define CCR() (cpu.sr & 0x1F)
#define MEM16(a) be_read(&ram[a], 2)
#define MEM32(a) be_read(&ram[a], 4)

static void test_arith(void)
{
    start();
    CHECK_EQ(cpu.a[7], 0x8000); CHECK_EQ(cpu.pc, 0x400); CHECK_EQ(cpu.sr, 0x2700);
    PROGRAM(
        0x70FF,                 /* moveq  #-1,d0 */
        0x223C, 0x1234, 0x5678, /* move.l #$12345678,d1 */
        0xD041,                 /* add.w  d1,d0 */
        0x7400,                 /* moveq  #0,d2 */
        0xD582,                 /* addx.l d2,d2 */
        0x9081,                 /* sub.l  d1,d0 */
        0x4480,                 /* neg.l  d0 */
        0xB081,                 /* cmp.l  d1,d0 */
        0xC2FC, 0x0003,         /* mulu   #3,d1 */
        0x82FC, 0x0010,         /* divu   #16,d1 */
        0x76F9,                 /* moveq  #-7,d3 */
        0x87FC, 0x0002,         /* divs   #2,d3 */
        0x4843,                 /* swap   d3 */
        0x4883,                 /* ext.w  d3 */
        0xE98B,                 /* lsl.l  #4,d3 */
        0xE243,                 /* asr.w  #1,d3 */
        0xE31B,                 /* rol.b  #1,d3 */
        0x7019,                 /* moveq  #$19,d0 */
        0x7228,                 /* moveq  #$28,d1 */
        0x44FC, 0x0000,         /* move   #0,ccr */
        0xC101,                 /* abcd   d1,d0 */
        0x8101                  /* sbcd   d1,d0 */
    );
    step(1); CHECK_EQ(cpu.d[0], 0xFFFFFFFF); CHECK_EQ(CCR(), 0x08);
    step(1); CHECK_EQ(cpu.d[1], 0x12345678); CHECK_EQ(CCR(), 0x00);
    step(1); CHECK_EQ(cpu.d[0], 0xFFFF5677); CHECK_EQ(CCR(), 0x11);
    step(1); CHECK_EQ(CCR(), 0x14);
    step(1); CHECK_EQ(cpu.d[2], 1);          CHECK_EQ(CCR(), 0x00);
    step(1); CHECK_EQ(cpu.d[0], 0xEDCAFFFF); CHECK_EQ(CCR(), 0x08);
    step(1); CHECK_EQ(cpu.d[0], 0x12350001); CHECK_EQ(CCR(), 0x11);
    step(1); CHECK_EQ(cpu.d[0], 0x12350001); CHECK_EQ(CCR(), 0x10);
    step(1); CHECK_EQ(cpu.d[1], 0x00010368);
    step(1); CHECK_EQ(cpu.d[1], 0x00081036);
    step(2); CHECK_EQ(cpu.d[3], 0xFFFFFFFD); CHECK_EQ(CCR() & 0x0F, 0x08);
    step(1); CHECK_EQ(cpu.d[3], 0xFFFDFFFF);
    step(1); CHECK_EQ(cpu.d[3], 0xFFFDFFFF);
    step(1); CHECK_EQ(cpu.d[3], 0xFFDFFFF0); CHECK_EQ(CCR(), 0x19);
    step(1); CHECK_EQ(cpu.d[3], 0xFFDFFFF8); CHECK_EQ(CCR(), 0x08);
    step(1); CHECK_EQ(cpu.d[3], 0xFFDFFFF1); CHECK_EQ(CCR(), 0x09);
    step(4); CHECK_EQ(cpu.d[0], 0x47);       CHECK_EQ(CCR() & 0x11, 0);
    step(1); CHECK_EQ(cpu.d[0], 0x19);
}

static void test_memory(void)
{
    start();
    PROGRAM(
        0x41F8, 0x2000,         /* lea    $2000.w,a0 */
        0x30FC, 0xABCD,         /* move.w #$ABCD,(a0)+ */
        0x7055,                 /* moveq  #$55,d0 */
        0x2100,                 /* move.l d0,-(a0) */
        0x1168, 0x0003, 0x0008, /* move.b 3(a0),8(a0) */
        0x7202,                 /* moveq  #2,d1 */
        0x11BC, 0x0077, 0x1004, /* move.b #$77,4(a0,d1.w) */
        0x48E7, 0xC0C0,         /* movem.l d0-d1/a0-a1,-(sp) */
        0x7000,                 /* moveq  #0,d0 */
        0x7200,                 /* moveq  #0,d1 */
        0x4CDF, 0x0303,         /* movem.l (sp)+,d0-d1/a0-a1 */
        0x4E56, 0xFFF8,         /* link   a6,#-8 */
        0x4E5E,                 /* unlk   a6 */
        0x4878, 0x1234,         /* pea    $1234.w */
        0x201F,                 /* move.l (sp)+,d0 */
        0x08C0, 0x001F,         /* bset   #31,d0 */
        0x0800, 0x0004,         /* btst   #4,d0 */
        0x4AC0,                 /* tas    d0 */
        0x50C1,                 /* st     d1 */
        0x0C40, 0x12B4,         /* cmpi.w #$12B4,d0 */
        0x57C2                  /* seq    d2 */
    );
    step(2); CHECK_EQ(cpu.a[0], 0x2002); CHECK_EQ(MEM16(0x2000), 0xABCD); CHECK_EQ(CCR(), 0x08);
    step(2); CHECK_EQ(cpu.a[0], 0x1FFE); CHECK_EQ(MEM32(0x1FFE), 0x55);
    step(1); CHECK_EQ(ram[0x2006], 0x55);
    step(2); CHECK_EQ(ram[0x2004], 0x77);
    step(1); CHECK_EQ(cpu.a[7], 0x7FF0);
    CHECK_EQ(MEM32(0x7FF0), 0x55); CHECK_EQ(MEM32(0x7FF4), 2); CHECK_EQ(MEM32(0x7FF8), 0x1FFE);
    step(3); CHECK_EQ(cpu.d[0], 0x55); CHECK_EQ(cpu.d[1], 2); CHECK_EQ(cpu.a[0], 0x1FFE);
    CHECK_EQ(cpu.a[7], 0x8000);
    step(1); CHECK_EQ(cpu.a[6], 0x7FFC); CHECK_EQ(cpu.a[7], 0x7FF4);
    step(1); CHECK_EQ(cpu.a[6], 0); CHECK_EQ(cpu.a[7], 0x8000);
    step(1); CHECK_EQ(cpu.a[7], 0x7FFC); CHECK_EQ(MEM32(0x7FFC), 0x1234);
    step(1); CHECK_EQ(cpu.d[0], 0x1234); CHECK_EQ(cpu.a[7], 0x8000);
    step(1); CHECK_EQ(cpu.d[0], 0x80001234); CHECK_EQ(CCR() & 0x04, 0x04);
    step(1); CHECK_EQ(CCR() & 0x04, 0);
    step(1); CHECK_EQ(cpu.d[0], 0x800012B4);
    step(1); CHECK_EQ(cpu.d[1], 0xFF);
    step(2); CHECK_EQ(cpu.d[2] & 0xFF, 0xFF);
}

static void test_branches(void)
{
    start();
    PROGRAM(
        0x7003,                 /* 400 moveq #3,d0 */
        0x7200,                 /* 402 moveq #0,d1 */
        0x5241,                 /* 404 addq.w #1,d1 */
        0x51C8, 0xFFFC,         /* 406 dbra  d0,$404 */
        0x6100, 0x0006,         /* 40A bsr   $412 */
        0x7477,                 /* 40E moveq #$77,d2 */
        0x6004,                 /* 410 bra.s $416 */
        0x7633,                 /* 412 moveq #$33,d3 */
        0x4E75,                 /* 414 rts */
        0xB642,                 /* 416 cmp.w d2,d3 */
        0x6D02,                 /* 418 blt.s $41C */
        0x7801,                 /* 41A moveq #1,d4 */
        0x6E02,                 /* 41C bgt.s $420 */
        0x7A05,                 /* 41E moveq #5,d5 */
        0x4EF8, 0x0500          /* 420 jmp   $500.w */
    );
    step(2 + 8); CHECK_EQ(cpu.d[1], 4); CHECK_EQ(cpu.d[0] & 0xFFFF, 0xFFFF); CHECK_EQ(cpu.pc, 0x40A);
    step(1); CHECK_EQ(cpu.pc, 0x412); CHECK_EQ(cpu.a[7], 0x7FFC); CHECK_EQ(MEM32(0x7FFC), 0x40E);
    step(2); CHECK_EQ(cpu.pc, 0x40E); CHECK_EQ(cpu.d[3], 0x33);
    step(2); CHECK_EQ(cpu.pc, 0x416); CHECK_EQ(cpu.d[2], 0x77);
    step(2); CHECK_EQ(cpu.pc, 0x41C);
    step(1); CHECK_EQ(cpu.pc, 0x41E);
    step(2); CHECK_EQ(cpu.pc, 0x500); CHECK_EQ(cpu.d[4], 0); CHECK_EQ(cpu.d[5], 5);
}

static void test_exceptions(void)
{
    static const u16 trap[]  = { 0x7C11, 0x4E73 };                 /* moveq #$11,d6 / rte */
    static const u16 ill[]   = { 0x7E44, 0x54AF, 0x0002, 0x4E73 }; /* moveq #$44,d7 / addq.l #2,2(sp) / rte */
    static const u16 divz[]  = { 0x7A55, 0x4E73 };
    static const u16 priv[]  = { 0x7808, 0x54AF, 0x0002, 0x4E73 };
    static const u16 irq3[]  = { 0x7627, 0x4E73 };

    start();
    be_write(&ram[33 * 4], 0x600, 4); load(0x600, trap, 2);
    be_write(&ram[4 * 4],  0x620, 4); load(0x620, ill, 4);
    be_write(&ram[5 * 4],  0x640, 4); load(0x640, divz, 2);
    be_write(&ram[8 * 4],  0x660, 4); load(0x660, priv, 4);
    be_write(&ram[27 * 4], 0x680, 4); load(0x680, irq3, 2);
    PROGRAM(
        0x4E41,                 /* 400 trap   #1 */
        0x4AFC,                 /* 402 illegal */
        0x7000,                 /* 404 moveq  #0,d0 */
        0x82C0,                 /* 406 divu   d0,d1 */
        0x41F8, 0x7000,         /* 408 lea    $7000.w,a0 */
        0x4E60,                 /* 40C move   a0,usp */
        0x46FC, 0x0000,         /* 40E move   #0,sr */
        0x4E72, 0x2000,         /* 412 stop   #$2000 (privileged) */
        0x4E71, 0x4E71, 0x4E71  /* 416 nop */
    );
    step(1); CHECK_EQ(cpu.pc, 0x600); CHECK_EQ(cpu.a[7], 0x7FFA);
    CHECK_EQ(MEM16(0x7FFA), 0x2700); CHECK_EQ(MEM32(0x7FFC), 0x402);
    step(2); CHECK_EQ(cpu.pc, 0x402); CHECK_EQ(cpu.d[6], 0x11); CHECK_EQ(cpu.a[7], 0x8000);
    step(1); CHECK_EQ(cpu.pc, 0x620); CHECK_EQ(MEM32(0x7FFC), 0x402);
    CHECK_EQ(cpu.illegal, 1); CHECK_EQ(cpu.illegal_pc, 0x402); CHECK_EQ(cpu.illegal_op, 0x4AFC);
    step(3); CHECK_EQ(cpu.pc, 0x404); CHECK_EQ(cpu.d[7], 0x44);
    step(2); CHECK_EQ(cpu.pc, 0x640); CHECK_EQ(MEM32(0x7FFC), 0x408);
    step(2); CHECK_EQ(cpu.pc, 0x408); CHECK_EQ(cpu.d[5], 0x55);
    step(3); CHECK_EQ(cpu.sr & 0x2000, 0); CHECK_EQ(cpu.a[7], 0x7000); CHECK_EQ(cpu.ssp, 0x8000);
    step(1); CHECK_EQ(cpu.pc, 0x660); CHECK_EQ(cpu.sr & 0x2000, 0x2000); CHECK_EQ(MEM32(0x7FFC), 0x412);
    step(3); CHECK_EQ(cpu.pc, 0x414); CHECK_EQ(cpu.d[4], 8); CHECK_EQ(cpu.sr & 0x2000, 0);
    step(1); CHECK_EQ(cpu.pc, 0x416);

    /* autovectored interrupt, level 3 */
    m68k_set_irq(&cpu, 3);
    step(1); CHECK_EQ(cpu.pc, 0x680); CHECK_EQ(cpu.sr & 0x2700, 0x2300); CHECK_EQ(MEM32(0x7FFC), 0x416);
    step(1); CHECK_EQ(cpu.pc, 0x682); /* not taken again: masked by its own level */
    m68k_set_irq(&cpu, 0);
    step(1); CHECK_EQ(cpu.pc, 0x416); CHECK_EQ(cpu.d[3], 0x27); CHECK_EQ(cpu.sr & 0x2700, 0);

    /* STOP waits for an interrupt */
    start();
    be_write(&ram[27 * 4], 0x680, 4); load(0x680, irq3, 2);
    PROGRAM(0x4E72, 0x2000, 0x4E71); /* stop #$2000 / nop */
    step(5); CHECK_EQ(cpu.stopped, 1); CHECK_EQ(cpu.pc, 0x404);
    m68k_set_irq(&cpu, 3);
    step(1); CHECK_EQ(cpu.stopped, 0); CHECK_EQ(cpu.pc, 0x680);
}

static void test_scsp(void)
{
    static const u16 prog[] = {
        0x31FC, 0x1234, 0x0700,         /* move.w #$1234,$700.w */
        0x13FC, 0x0020, 0x0010, 0x042D, /* move.b #$20,$10042D (MCIPD) */
        0x60FE                          /* bra.s  * */
    };
    saturn_t *sat = saturn_create();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    saturn_reset(sat);

    /* timer A, two samples from FF, wired to level 3 */
    saturn_write(sat, 0x25B00418, 0x00FD, 2);
    saturn_write(sat, 0x25B0041E, 0x0040, 2); /* SCIEB */
    saturn_write(sat, 0x25B00424, 0x0040, 2); /* SCILV0 */
    saturn_write(sat, 0x25B00426, 0x0040, 2); /* SCILV1 */
    scsp_tick(sat, 700);
    CHECK_EQ(saturn_read(sat, 0x25B00420, 2) & 0x40, 0);
    CHECK_EQ(sat->sound_cpu.irq, 0);
    scsp_tick(sat, 700);
    CHECK_EQ(saturn_read(sat, 0x25B00420, 2) & 0x40, 0x40);
    CHECK_EQ(saturn_read(sat, 0x25B00420, 2) & 0x400, 0x400); /* one per sample */
    CHECK_EQ(sat->sound_cpu.irq, 3);
    saturn_write(sat, 0x25B00422, 0x0040, 2); /* SCIRE */
    CHECK_EQ(saturn_read(sat, 0x25B00420, 2) & 0x40, 0);
    CHECK_EQ(sat->sound_cpu.irq, 0);
    saturn_write(sat, 0x25B00421, 0x20, 1);   /* the main CPU pokes the sound CPU */
    CHECK_EQ(saturn_read(sat, 0x25B00420, 2) & 0x20, 0x20);
    saturn_write(sat, 0x25B0041E, 0, 2);

    /* KYONEX is a trigger and is not kept: a byte written later into the
     * other half of the same word must not key the slots again */
    saturn_write(sat, 0x25B00020, 0x1800, 2);  /* slot 1: KYONB, KYONEX */
    CHECK_EQ(sat->scsp.slot[1].on, true);
    CHECK_EQ(saturn_read(sat, 0x25B00020, 2) & 0x1000, 0);
    saturn_write(sat, 0x25B00000, 0x08, 1);    /* slot 0: KYONB only */
    saturn_write(sat, 0x25B00021, 0x00, 1);    /* low byte of slot 1's word */
    CHECK_EQ(sat->scsp.slot[0].on, false);
    saturn_write(sat, 0x25B00000, 0x1000, 2);  /* everything off again */

    /* the 68000 runs from sound RAM and can interrupt the main CPU */
    saturn_write(sat, 0x25A00000, 0x00001000, 4);
    saturn_write(sat, 0x25A00004, 0x00000400, 4);
    for (unsigned i = 0; i < sizeof prog / sizeof prog[0]; i++)
        saturn_write(sat, 0x25A00400 + i * 2, prog[i], 2);
    saturn_write(sat, 0x25B0042A, 0x0020, 2); /* MCIEB */
    sat->scu.ist = 0;
    scsp_tick(sat, 2000);
    CHECK_EQ(sat->sound_cpu.instructions, 0); /* held in reset until SNDON */
    sat->smpc.sndres = false;
    scsp_cpu_reset(sat);
    scsp_tick(sat, 2000);
    CHECK_EQ(saturn_read(sat, 0x25A00700, 2), 0x1234);
    CHECK_EQ(sat->sound_cpu.pc, 0x40E);
    CHECK_EQ(saturn_read(sat, 0x25B0042C, 2) & 0x20, 0x20);
    CHECK_EQ((sat->scu.ist >> SCU_INT_SOUND_REQ) & 1, 1);
    saturn_write(sat, 0x25B0042E, 0x0020, 2); /* MCIRE */
    CHECK_EQ(saturn_read(sat, 0x25B0042C, 2) & 0x20, 0);

    /* the chip's own DMA: sound RAM 0x1000 into the DSP coefficients
     * (0x700), then zeros over the first of them; DEXE drops when done */
    saturn_write(sat, 0x25A01000, 0xBEEF, 2);
    saturn_write(sat, 0x25A01002, 0xCAFE, 2);
    saturn_write(sat, 0x25B00412, 0x1000, 2);              /* DMEA */
    saturn_write(sat, 0x25B00414, 0x0700, 2);              /* DRGA */
    saturn_write(sat, 0x25B00416, 0x1004, 2);              /* DEXE, 4 bytes */
    CHECK_EQ(saturn_read(sat, 0x25B00416, 2) & 0x1000, 0);
    CHECK_EQ(saturn_read(sat, 0x25B00700, 2), 0xBEEF);
    CHECK_EQ(saturn_read(sat, 0x25B00702, 2), 0xCAFE);
    CHECK_EQ(saturn_read(sat, 0x25B0042C, 2) & 0x10, 0x10); /* DMA end */
    saturn_write(sat, 0x25B00416, 0x5002, 2);              /* DGATE: zeros */
    CHECK_EQ(saturn_read(sat, 0x25B00700, 2), 0);
    CHECK_EQ(saturn_read(sat, 0x25B00702, 2), 0xCAFE);
    saturn_write(sat, 0x25B00416, 0x3002, 2);              /* DDIR: to RAM */
    CHECK_EQ(saturn_read(sat, 0x25A01000, 2), 0);

    saturn_destroy(sat);
}

static void run_samples(saturn_t *sat, int n)
{
    sat->scsp.audio_len = 0;
    while (sat->scsp.audio_len < n)
        scsp_tick(sat, 100);
}

static void test_scsp_slots(void)
{
    static const int expect[10] = { 0, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 4000, 5000 };
    saturn_t *sat = saturn_create();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    saturn_reset(sat);

    /* a 16 bit ramp at 0x1000, played at its natural rate, looping 4..8 */
    for (unsigned i = 0; i < 16; i++)
        saturn_write(sat, 0x25A01000 + i * 2, i * 1000, 2);
    saturn_write(sat, 0x25B00400, 0x000F, 2); /* master volume */
    saturn_write(sat, 0x25B00002, 0x1000, 2); /* start address */
    saturn_write(sat, 0x25B00004, 4, 2);      /* loop start */
    saturn_write(sat, 0x25B00006, 8, 2);      /* loop end */
    saturn_write(sat, 0x25B00008, 0x001F, 2); /* instant attack, no decay */
    saturn_write(sat, 0x25B0000A, 0x3C1F, 2); /* no rate scaling, fastest release */
    saturn_write(sat, 0x25B0000C, 0x0000, 2); /* total level */
    saturn_write(sat, 0x25B00010, 0x0000, 2); /* pitch: one sample per sample */
    saturn_write(sat, 0x25B00016, 0xE000, 2); /* direct send at full level, centre */
    saturn_write(sat, 0x25B00000, 0x1820, 2); /* key on, normal loop, 16 bit */
    CHECK_EQ(sat->scsp.slot[0].on, 1);
    CHECK_EQ(saturn_read(sat, 0x25B00000, 2), 0x0820); /* KYONEX reads as zero */

    run_samples(sat, 10);
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(sat->scsp.audio[i * 2], expect[i]);
        CHECK_EQ(sat->scsp.audio[i * 2 + 1], expect[i]);
    }

    /* total level 0x10 is 6 dB down: exactly half */
    saturn_write(sat, 0x25B0000C, 0x0010, 2);
    run_samples(sat, 1);
    CHECK_EQ(sat->scsp.audio[0] >= 2000 && sat->scsp.audio[0] <= 3500, 1);
    CHECK_EQ(sat->scsp.audio[0] % 500, 0);
    saturn_write(sat, 0x25B0000C, 0x0000, 2);

    /* DAC18B: the output four times louder, clipped at 16 bits */
    saturn_write(sat, 0x25B00400, 0x010F, 2);
    run_samples(sat, 1);
    CHECK_EQ(sat->scsp.audio[0] % 2000, 0);
    CHECK_EQ(sat->scsp.audio[0] >= 16000, 1);
    run_samples(sat, 8);
    for (int i = 0; i < 8; i++)
        CHECK_EQ(sat->scsp.audio[i * 2] >= 16000 || sat->scsp.audio[i * 2] == 0 || sat->scsp.audio[i * 2] == 32767, 1);
    saturn_write(sat, 0x25B00400, 0x000F, 2);

    /* panned all the way to one side */
    saturn_write(sat, 0x25B00016, 0xFF00, 2);
    run_samples(sat, 1);
    CHECK_EQ(sat->scsp.audio[0] >= 4000, 1);
    CHECK_EQ(sat->scsp.audio[1], 0);
    saturn_write(sat, 0x25B00016, 0xEF00, 2);
    run_samples(sat, 1);
    CHECK_EQ(sat->scsp.audio[0], 0);
    CHECK_EQ(sat->scsp.audio[1] >= 4000, 1);

    /* half speed: every other output sample falls between two inputs */
    saturn_write(sat, 0x25B00016, 0xE000, 2);
    saturn_write(sat, 0x25B00010, 0x7800, 2); /* one octave down */
    run_samples(sat, 4);
    CHECK_EQ((sat->scsp.audio[0] % 1000 == 500) || (sat->scsp.audio[2] % 1000 == 500), 1);

    /* bit 10 of the pitch drops the leading one of FNS: 0x7E00 (octave
     * down, FNS 0x200) moves a quarter sample per output sample */
    saturn_write(sat, 0x25B00010, 0x7E00, 2);
    sat->scsp.slot[0].phase = 0;
    run_samples(sat, 8);
    CHECK_EQ((u32)(sat->scsp.slot[0].phase >> 16), 8);
    saturn_write(sat, 0x25B00010, 0x7A00, 2); /* without it: three quarters */
    sat->scsp.slot[0].phase = 0;
    run_samples(sat, 8);
    CHECK_EQ((u32)(sat->scsp.slot[0].phase >> 16), 24);
    saturn_write(sat, 0x25B00010, 0x7800, 2);

    /* key off: the release runs out and the slot stops */
    saturn_write(sat, 0x25B00000, 0x1020, 2);
    CHECK_EQ(sat->scsp.slot[0].on, 1);
    CHECK_EQ(sat->scsp.slot[0].eg_state, 3);
    run_samples(sat, 400);
    CHECK_EQ(sat->scsp.slot[0].on, 0);
    CHECK_EQ(sat->scsp.audio[399 * 2], 0);

    /* without a loop the reading stops at the loop end address; the
     * slot itself waits for its key off */
    saturn_write(sat, 0x25B00010, 0x0000, 2);
    saturn_write(sat, 0x25B00000, 0x1800, 2);
    run_samples(sat, 20);
    CHECK_EQ(sat->scsp.slot[0].stopped, 1);
    CHECK_EQ(sat->scsp.audio[7 * 2], 7000);
    CHECK_EQ(sat->scsp.audio[8 * 2], 0);

    saturn_destroy(sat);
}

/* Sets up slot n to play a 16 bit loop of eight samples at addr at its
 * natural rate, instant attack, full level, centre (send 0 keeps it out
 * of the mix). */
static void slot_setup(saturn_t *sat, int n, u32 addr, u32 send)
{
    u32 r = 0x25B00000 + (u32)n * 0x20;
    saturn_write(sat, r + 0x02, addr, 2);
    saturn_write(sat, r + 0x04, 0, 2);
    saturn_write(sat, r + 0x06, 8, 2);
    saturn_write(sat, r + 0x08, 0x001F, 2);
    saturn_write(sat, r + 0x0A, 0x3C1F, 2);
    saturn_write(sat, r + 0x16, send, 2);
}

static void test_scsp_fm_lfo(void)
{
    saturn_t *sat = saturn_create();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    saturn_reset(sat);
    saturn_write(sat, 0x25B00400, 0x000F, 2);
    for (unsigned i = 0; i < 64; i++) {
        saturn_write(sat, 0x25A01000 + i * 2, i * 100, 2); /* ramp */
        saturn_write(sat, 0x25A02000 + i * 2, 0x0800, 2);  /* constant 2048 */
        saturn_write(sat, 0x25A03000 + i * 2, 0x4000, 2);  /* constant 16384 */
    }

    /* the sound stack: each slot's last two outputs, unless STWINH */
    slot_setup(sat, 0, 0x1000, 0xE000);
    saturn_write(sat, 0x25B00006, 40, 2);
    saturn_write(sat, 0x25B0002C, 0x0200, 2); /* slot 1: STWINH */
    saturn_write(sat, 0x25B00602, 0x1234, 2);
    saturn_write(sat, 0x25B00642, 0x1234, 2);
    saturn_write(sat, 0x25B00000, 0x1820, 2);
    run_samples(sat, 6);
    u32 x = saturn_read(sat, 0x25B00600, 2), y = saturn_read(sat, 0x25B00640, 2);
    CHECK_EQ((x == 400 && y == 500) || (x == 500 && y == 400), 1);
    CHECK_EQ(saturn_read(sat, 0x25B00602, 2), 0x1234);
    CHECK_EQ(saturn_read(sat, 0x25B00642, 2), 0x1234);
    saturn_write(sat, 0x25B0002C, 0x0000, 2);
    run_samples(sat, 1);
    CHECK_EQ(saturn_read(sat, 0x25B00602, 2) == 0 || saturn_read(sat, 0x25B00642, 2) == 0, 1);
    saturn_write(sat, 0x25B00000, 0x1000, 2); /* all off */
    run_samples(sat, 400);

    /* FM: slot 0 stacks 2048 without being heard; slot 1 reads the ramp
     * shifted by 2048 * 2^MDL / 32768 = 2 samples (MDL 5) */
    slot_setup(sat, 0, 0x2000, 0x0000);
    slot_setup(sat, 1, 0x1000, 0xE000);
    saturn_write(sat, 0x25B00026, 40, 2);
    saturn_write(sat, 0x25B0002E, 0x5000 | 0x1F << 6 | 0x3F, 2); /* MDL 5, slot 0 latest and past */
    saturn_write(sat, 0x25B00000, 0x0820, 2);
    saturn_write(sat, 0x25B00020, 0x1820, 2);
    run_samples(sat, 12);
    for (int k = 2; k < 12; k++)
        CHECK_EQ(sat->scsp.audio[k * 2], (k + 2) * 100);
    saturn_write(sat, 0x25B0002E, 0x0000, 2);
    saturn_write(sat, 0x25B00020, 0x0020, 2);
    saturn_write(sat, 0x25B00000, 0x1000, 2);
    run_samples(sat, 400);

    /* vibrato: an LFO held at its start sits at the bottom of the swing,
     * 494 cents down with PLFOS 7, so 100 samples go about 75 on */
    slot_setup(sat, 2, 0x1000, 0x0000);
    saturn_write(sat, 0x25B00046, 0x7FFF, 2);
    saturn_write(sat, 0x25B00052, 0x80E0, 2); /* LFORE, sawtooth, PLFOS 7 */
    saturn_write(sat, 0x25B00040, 0x1820, 2);
    run_samples(sat, 100);
    u32 at = (u32)(sat->scsp.slot[2].phase >> 18);
    CHECK_EQ(at >= 74 && at <= 76, 1);
    saturn_write(sat, 0x25B00040, 0x1000, 2);
    run_samples(sat, 400);

    /* tremolo: a square wave at 172.3 Hz with ALFOS 7 is 24 dB down for
     * the second half of each turn (about 128 samples in) */
    slot_setup(sat, 3, 0x3000, 0xE000);
    saturn_write(sat, 0x25B00072, 0x8000, 2); /* hold the LFO at its start */
    saturn_write(sat, 0x25B00072, 0x7C0F, 2); /* LFOF 1F, square, ALFOS 7 */
    saturn_write(sat, 0x25B00060, 0x1820, 2);
    run_samples(sat, 150);
    CHECK_EQ(sat->scsp.audio[10 * 2], 16384);
    CHECK_EQ(sat->scsp.audio[140 * 2] > 900 && sat->scsp.audio[140 * 2] < 1200, 1);

    saturn_destroy(sat);
}

static void test_scsp_dsp(void)
{
    static const int expect[10] = { 0, 500, 1000, 1500, 2000, 2500, 3000, 3500, 2000, 2500 };
    saturn_t *sat = saturn_create();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    saturn_reset(sat);

    /* the same looping ramp as above, sent only to DSP input 0 */
    for (unsigned i = 0; i < 16; i++)
        saturn_write(sat, 0x25A01000 + i * 2, i * 1000, 2);
    saturn_write(sat, 0x25B00400, 0x000F, 2);
    saturn_write(sat, 0x25B00002, 0x1000, 2);
    saturn_write(sat, 0x25B00004, 4, 2);
    saturn_write(sat, 0x25B00006, 8, 2);
    saturn_write(sat, 0x25B00008, 0x001F, 2);
    saturn_write(sat, 0x25B0000A, 0x3C1F, 2);
    saturn_write(sat, 0x25B00014, 0x0007, 2); /* input 0 at full level */
    saturn_write(sat, 0x25B00016, 0x00E0, 2); /* no direct send; effect return 0 at full level */

    /* program: step 0 multiplies input 0 by coefficient 0 (one half),
     * step 1 stores the result in output 0 */
    saturn_write(sat, 0x25B00700, 0x4000, 2);
    saturn_write(sat, 0x25B00802, 0xA800, 2); /* XSEL, YSEL = coefficient, IRA = input 0 */
    saturn_write(sat, 0x25B00804, 0x0002, 2); /* ZERO */
    saturn_write(sat, 0x25B0080C, 0x1000, 2); /* EWT, EWA = 0 */
    CHECK_EQ(sat->scsp.dsp_steps, 2);

    saturn_write(sat, 0x25B00000, 0x1820, 2);
    run_samples(sat, 10);
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(sat->scsp.audio[i * 2], expect[i]);
        CHECK_EQ(sat->scsp.audio[i * 2 + 1], expect[i]);
    }
    /* the CPUs read the DSP output of the last sample, and the CD audio
     * coming in, which sound drivers measure the level of */
    CHECK_EQ(saturn_read(sat, 0x25B00EC0, 2), (u32)expect[9]);
    CHECK_EQ(saturn_read(sat, 0x25B00EC2, 2), 0);
    sat->scsp.exts[0] = 1234;
    sat->scsp.exts[1] = -5;
    CHECK_EQ(saturn_read(sat, 0x25B00EE0, 2), 1234);
    CHECK_EQ(saturn_read(sat, 0x25B00EE2, 2), 0xFFFB);

    /* effect return turned off: silence */
    saturn_write(sat, 0x25B00016, 0x0000, 2);
    run_samples(sat, 2);
    CHECK_EQ(sat->scsp.audio[0], 0);
    CHECK_EQ(sat->scsp.audio[2], 0);

    saturn_destroy(sat);
}

int main(void)
{
    test_arith();
    test_memory();
    test_branches();
    test_exceptions();
    test_scsp();
    test_scsp_slots();
    test_scsp_fm_lfo();
    test_scsp_dsp();

    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
