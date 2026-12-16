/* Tests for the SH-2 core and the Saturn bus. Programs are hand assembled. */
#include "saturn.h"
#include "sh1.h"
#include "cdlle.h"
#include "codecs.h"
#include "hal.h"
#include "gamedb.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static int checks, fails;

#define CHECK_EQ(a, b) do { \
    unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    checks++; \
    if (a_ != b_) { \
        fails++; \
        printf("FAIL %s:%d: %s = 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, #a, a_, b_); \
    } \
} while (0)

#define CHECK_STR(a, b) do { \
    checks++; \
    if (strcmp((a), (b)) != 0) { \
        fails++; \
        printf("FAIL %s:%d: \"%s\", expected \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
    } \
} while (0)

/* ---- flat 1M test machine ------------------------------------------- */

static u8 ram[0x100000];
static sh2_t cpu;
static u32 org;

/* The instruction tests are run three times: interpreted, translated one
 * instruction at a time, and translated in whole blocks. */
static sh2_jit_t *jit;
static bool jit_blocks;

static u32 flat_read(void *ctx, u32 addr, unsigned size)
{
    (void)ctx;
    return be_read(&ram[addr & 0xFFFFF], size);
}

static void flat_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    (void)ctx;
    be_write(&ram[addr & 0xFFFFF], value, size);
}

#define CODE  0x1000u
#define STACK 0x8000u
#define NOP   0x0009
#define HALT  0xAFFE /* bra to itself */

static void begin(void)
{
    sh2_bus_t bus = { .read = flat_read, .write = flat_write };
    memset(ram, 0, sizeof ram);
    be_write(&ram[0], CODE, 4);
    be_write(&ram[4], STACK, 4);
    sh2_init(&cpu, &bus, false);
    sh2_reset(&cpu);
    org = CODE;
    if (jit) { /* translated code is only made for memory the CPU reaches by itself */
        sh2_jit_flush(jit); /* the programs are written straight into the memory */
        cpu.jit = jit;
        cpu.bus.rpage[0] = cpu.bus.wpage[0] = ram;
        cpu.bus.rpage[1] = cpu.bus.wpage[1] = ram + 0x80000;
    }
}

static void one(void)
{
    if (jit) sh2_run(&cpu, 1);
    else     sh2_step(&cpu);
}

static void emit(u16 op)        { be_write(&ram[org], op, 2); org += 2; }
static void emit32(u32 v)       { be_write(&ram[org], v, 4); org += 4; }
static void halt(void)          { emit(HALT); emit(NOP); }
static void vector(unsigned v, u32 addr) { be_write(&ram[v * 4], addr, 4); }
static void step(int n)         { while (n-- > 0) one(); }
static unsigned T(void)         { return cpu.sr & SH2_SR_T; }

static void run(void)
{
    for (int i = 0; i < 100000; i++) {
        if (be_read(&ram[cpu.pc & 0xFFFFF], 2) == HALT)
            return;
        if (jit_blocks) sh2_run(&cpu, 4096);
        else            one();
    }
    fails++;
    printf("FAIL: program did not halt (pc=%08X)\n", (unsigned)cpu.pc);
}

/* ---- tests ----------------------------------------------------------- */

static void test_arith(void)
{
    begin();
    emit(0xE1FF); /* mov #-1,r1 */
    emit(0xE27F); /* mov #127,r2 */
    emit(0x312C); /* add r2,r1 */
    emit(0x7180); /* add #-128,r1 */
    halt();
    step(1); CHECK_EQ(cpu.r[1], 0xFFFFFFFF);
    step(2); CHECK_EQ(cpu.r[1], 0x7E);
    run();   CHECK_EQ(cpu.r[1], 0xFFFFFFFE);

    begin();
    cpu.r[1] = 0xFFFFFFFF; cpu.r[2] = 1;
    emit(0x0008); /* clrt */
    emit(0x312E); /* addc r2,r1 */
    emit(0x332E); /* addc r2,r3 */
    step(2); CHECK_EQ(cpu.r[1], 0); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[3], 2); CHECK_EQ(T(), 0);

    begin();
    cpu.r[5] = 1; cpu.r[6] = 0x7FFFFFFF; cpu.r[7] = 1; cpu.r[8] = 0x80000000;
    emit(0x0008); /* clrt */
    emit(0x345A); /* subc r5,r4 */
    emit(0x367F); /* addv r7,r6 */
    emit(0x387B); /* subv r7,r8 */
    emit(0x621A); /* negc r1,r2 */
    step(2); CHECK_EQ(cpu.r[4], 0xFFFFFFFF); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[6], 0x80000000); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[8], 0x7FFFFFFF); CHECK_EQ(T(), 1);
    cpu.r[1] = 1; cpu.sr &= ~SH2_SR_T;
    step(1); CHECK_EQ(cpu.r[2], 0xFFFFFFFF); CHECK_EQ(T(), 1);
}

/* Wait loops: found, skipped, and left alone when they are not. */
static void begin_direct(void)
{
    begin();
    /* the detection only trusts memory the CPU reaches by itself */
    cpu.bus.rpage[0] = cpu.bus.wpage[0] = ram;
    cpu.bus.rpage[1] = cpu.bus.wpage[1] = ram + 0x80000;
}

static void test_idle_loops(void)
{
    /* a loop that polls a byte in memory */
    begin_direct();
    emit(0xE220); /* 1000 mov #0x20,r2 */
    emit(0x4218); /* 1002 shll8 r2 */
    emit(0x6020); /* 1004 mov.b @r2,r0 */
    emit(0x2008); /* 1006 tst r0,r0 */
    emit(0x89FC); /* 1008 bt 0x1004 */
    halt();
    step(2);
    CHECK_EQ(sh2_idle_cycles(&cpu), 0);
    step(6);                                  /* two turns */
    int turn = sh2_idle_cycles(&cpu);
    CHECK_EQ(turn > 0, true);
    CHECK_EQ(sh2_idle_limit(&cpu), 0xFFFFFFFFu);
    u64 before = cpu.cycles;
    sh2_idle_skip(&cpu, 10);
    CHECK_EQ(cpu.cycles - before, (u64)(10 * turn));
    CHECK_EQ(cpu.pc, 0x1004);
    CHECK_EQ(sh2_idle_cycles(&cpu), turn);    /* still waiting */
    {
        /* a reset leaves the loop: the CPU must run again at once, even
         * though what the loop read has not changed */
        sh2_t copy = cpu;
        sh2_reset(&copy);
        CHECK_EQ(sh2_idle_cycles(&copy), 0);
    }
    ram[0x2000] = 1;                          /* what it waits for */
    CHECK_EQ(sh2_idle_cycles(&cpu), 0);
    run(); CHECK_EQ(cpu.pc, 0x100A);

    /* the same with a turn counter nothing else looks at */
    begin_direct();
    emit(0xE220); /* 1000 mov #0x20,r2 */
    emit(0x4218); /* 1002 shll8 r2 */
    emit(0x6020); /* 1004 mov.b @r2,r0 */
    emit(0x7401); /* 1006 add #1,r4 */
    emit(0x2008); /* 1008 tst r0,r0 */
    emit(0x89FB); /* 100A bt 0x1004 */
    halt();
    step(2 + 8);
    CHECK_EQ(sh2_idle_cycles(&cpu) > 0, true);
    CHECK_EQ(cpu.r[4], 2);
    sh2_idle_skip(&cpu, 5);
    CHECK_EQ(cpu.r[4], 7);

    /* a counter the loop compares is not a wait loop */
    begin_direct();
    emit(0xE164); /* 1000 mov #100,r1 */
    emit(0x7401); /* 1002 add #1,r4 */
    emit(0x3410); /* 1004 cmp/eq r1,r4 */
    emit(0x8BFC); /* 1006 bf 0x1002 */
    halt();
    step(1 + 12);
    CHECK_EQ(sh2_idle_cycles(&cpu), 0);
    run(); CHECK_EQ(cpu.r[4], 100);

    /* a loop that writes is not one either */
    begin_direct();
    emit(0xE220); /* 1000 mov #0x20,r2 */
    emit(0x4218); /* 1002 shll8 r2 */
    emit(0x2200); /* 1004 mov.b r0,@r2 */
    emit(0xAFFD); /* 1006 bra 0x1004 */
    emit(NOP);
    step(2 + 12);
    CHECK_EQ(sh2_idle_cycles(&cpu), 0);

    /* a delay loop: skipped up to its last turn, which runs for real */
    begin_direct();
    emit(0xE040); /* 1000 mov #64,r0 */
    emit(0x4010); /* 1002 dt r0 */
    emit(0x8BFD); /* 1004 bf 0x1002 */
    halt();
    step(1 + 4);
    CHECK_EQ(sh2_idle_cycles(&cpu) > 0, true);
    CHECK_EQ(cpu.r[0], 62);
    CHECK_EQ(sh2_idle_limit(&cpu), 61);
    sh2_idle_skip(&cpu, 61);
    CHECK_EQ(cpu.r[0], 1);
    CHECK_EQ(sh2_idle_limit(&cpu), 0);
    run(); CHECK_EQ(cpu.r[0], 0); CHECK_EQ(T(), 1); CHECK_EQ(cpu.pc, 0x1006);

    /* a CPU halted by SLEEP waits one cycle at a time */
    begin_direct();
    emit(0x001B); /* 1000 sleep */
    step(2);
    CHECK_EQ(sh2_idle_cycles(&cpu), 1);
}

static void test_branches(void)
{
    /* bra executes its delay slot */
    begin();
    emit(0xE101); /* 1000 mov #1,r1 */
    emit(0xA002); /* 1002 bra 0x100A */
    emit(0x7101); /* 1004 add #1,r1 (slot) */
    emit(0x710A); /* 1006 add #10,r1 (skipped) */
    emit(0x710A); /* 1008 add #10,r1 (skipped) */
    emit(0x7101); /* 100A add #1,r1 */
    halt();
    run(); CHECK_EQ(cpu.r[1], 3);

    /* bsr / rts */
    begin();
    emit(0xB003); /* 1000 bsr 0x100A */
    emit(0xE105); /* 1002 mov #5,r1 (slot) */
    emit(0x7101); /* 1004 add #1,r1 */
    halt();       /* 1006 */
    emit(0x7110); /* 100A add #16,r1 */
    emit(0x000B); /* 100C rts */
    emit(0x7120); /* 100E add #32,r1 (slot) */
    run(); CHECK_EQ(cpu.r[1], 54); CHECK_EQ(cpu.pr, 0x1004); CHECK_EQ(cpu.pc, 0x1006);

    /* jmp reads its target before the slot runs */
    begin();
    emit(0xD205); /* 1000 mov.l @(0x1018),r2 */
    emit(0x422B); /* 1002 jmp @r2 */
    emit(0xE200); /* 1004 mov #0,r2 (slot) */
    halt();       /* 1006 */
    org = 0x1010;
    emit(0xE34D); /* 1010 mov #77,r3 */
    halt();       /* 1012 */
    emit(NOP);    /* 1016 */
    emit32(0x1010);
    run(); CHECK_EQ(cpu.r[3], 77); CHECK_EQ(cpu.r[2], 0); CHECK_EQ(cpu.pc, 0x1012);

    /* dt / bf loop: sum 1..10 */
    begin();
    emit(0xE10A); /* 1000 mov #10,r1 */
    emit(0xE200); /* 1002 mov #0,r2 */
    emit(0x321C); /* 1004 add r1,r2 */
    emit(0x4110); /* 1006 dt r1 */
    emit(0x8BFC); /* 1008 bf 0x1004 */
    halt();
    run(); CHECK_EQ(cpu.r[2], 55); CHECK_EQ(T(), 1);

    /* bf/s: the slot also runs on the final, not taken, pass */
    begin();
    emit(0xE103); /* 1000 mov #3,r1 */
    emit(0xE200); /* 1002 mov #0,r2 */
    emit(0x4110); /* 1004 dt r1 */
    emit(0x8FFD); /* 1006 bf/s 0x1004 */
    emit(0x7201); /* 1008 add #1,r2 */
    halt();
    run(); CHECK_EQ(cpu.r[2], 3);

    /* braf / bsrf */
    begin();
    cpu.r[1] = 4;
    emit(0x0103); /* 1000 bsrf r1 -> 0x1008 */
    emit(NOP);
    halt();       /* 1004 */
    emit(0xE209); /* 1008 mov #9,r2 */
    halt();
    run(); CHECK_EQ(cpu.r[2], 9); CHECK_EQ(cpu.pr, 0x1004);

    /* a PC relative load in the slot of a branch taken counts from the
     * branch target + 2, not from its own address */
    begin();
    emit(0xA006); /* 1000 bra 0x1010 */
    emit(0xD301); /* 1002 mov.l @(1,PC),r3 (slot): ((0x1012 & ~3) + 4) */
    emit(NOP);    /* 1004 */
    emit(NOP);    /* 1006 */
    emit32(0xBAD0BAD0); /* 1008: where it would read outside a slot */
    org = 0x1010;
    halt();       /* 1010 */
    emit32(0x12345678); /* 1014 */
    run(); CHECK_EQ(cpu.r[3], 0x12345678);

    begin();
    emit(0xD201); /* 1000 mov.l @(0x1008),r2 */
    emit(0x422B); /* 1002 jmp @r2 */
    emit(0x9400); /* 1004 mov.w @(0,PC),r4 (slot): 0x1022 */
    emit(NOP);    /* 1006 */
    emit32(0x1020);
    org = 0x1020;
    halt();       /* 1020, nop at 1022 */
    run(); CHECK_EQ(cpu.r[4], NOP);

    begin();
    emit(0xB016); /* 1000 bsr 0x1030 */
    emit(0xC701); /* 1002 mova @(1,PC),r0 (slot) */
    halt();       /* 1004 */
    org = 0x1030;
    halt();
    run(); CHECK_EQ(cpu.r[0], 0x1034);

    /* not taken, the slot counts from its own address as usual */
    begin();
    emit(0x0018); /* 1000 sett */
    emit(0x8F06); /* 1002 bf/s (not taken) */
    emit(0x9501); /* 1004 mov.w @(1,PC),r5: 0x100A */
    halt();       /* 1006 */
    emit(0x0042); /* 100A */
    run(); CHECK_EQ(cpu.r[5], 0x42);
}

static void test_div1(void)
{
    u32 seed = 12345;

    begin();
    emit(0x0019);                   /* div0u */
    for (int i = 0; i < 16; i++)
        emit(0x3104);               /* div1 r0,r1 */
    emit(0x4124);                   /* rotcl r1 */
    emit(0x611D);                   /* extu.w r1,r1 */
    halt();

    for (int i = 0; i < 500; i++) {
        seed = seed * 1664525u + 1013904223u;
        u32 divisor = ((seed >> 8) & 0xFFFF) | 1;
        seed = seed * 1664525u + 1013904223u;
        u32 dividend = (seed >> 4) % (divisor << 16); /* quotient fits 16 bits */

        cpu.pc = CODE;
        cpu.r[0] = divisor << 16;
        cpu.r[1] = dividend;
        run();
        CHECK_EQ(cpu.r[1], dividend / divisor);
    }
}

static void test_mul(void)
{
    begin();
    cpu.r[1] = 0xFFFFFFFD; cpu.r[2] = 5;
    emit(0x212F); /* muls.w r2,r1 */
    emit(0x212E); /* mulu.w r2,r1 */
    emit(0x0127); /* mul.l r2,r1 */
    emit(0x312D); /* dmuls.l r2,r1 */
    emit(0x3125); /* dmulu.l r2,r1 */
    step(1); CHECK_EQ(cpu.macl, 0xFFFFFFF1);
    step(1); CHECK_EQ(cpu.macl, 0x0004FFF1);
    step(1); CHECK_EQ(cpu.macl, 0xFFFFFFF1);
    step(1); CHECK_EQ(cpu.mach, 0xFFFFFFFF); CHECK_EQ(cpu.macl, 0xFFFFFFF1);
    step(1); CHECK_EQ(cpu.mach, 4);          CHECK_EQ(cpu.macl, 0xFFFFFFF1);

    begin();
    be_write(&ram[0x2000], 3, 4);
    be_write(&ram[0x2004], 0xFFFFFFFE, 4);
    be_write(&ram[0x2010], 0x0100, 2);
    be_write(&ram[0x2012], 0x0100, 2);
    cpu.r[1] = 0x2000; cpu.r[2] = 0x2004;
    emit(0x0028); /* clrmac */
    emit(0x012F); /* mac.l @r2+,@r1+ */
    emit(0x0028); /* clrmac */
    emit(0x412F); /* mac.w @r2+,@r1+ */
    step(2);
    CHECK_EQ(cpu.mach, 0xFFFFFFFF); CHECK_EQ(cpu.macl, 0xFFFFFFFA);
    CHECK_EQ(cpu.r[1], 0x2004);     CHECK_EQ(cpu.r[2], 0x2008);
    cpu.r[1] = 0x2010; cpu.r[2] = 0x2012;
    step(2);
    CHECK_EQ(cpu.mach, 0); CHECK_EQ(cpu.macl, 0x10000);

    /* mac.w with S set saturates at 32 bits */
    begin();
    be_write(&ram[0x2000], 0x7FFF, 2);
    be_write(&ram[0x2002], 0x7FFF, 2);
    cpu.r[1] = 0x2000; cpu.r[2] = 0x2002;
    cpu.sr |= SH2_SR_S; cpu.macl = 0x7FFFFFF0;
    emit(0x412F);
    step(1); CHECK_EQ(cpu.macl, 0x7FFFFFFF); CHECK_EQ(cpu.mach & 1, 1);
}

static void test_memory(void)
{
    begin();
    cpu.r[1] = 0xDEADBEEF;
    emit(0x2F16); /* mov.l r1,@-r15 */
    emit(0x62F6); /* mov.l @r15+,r2 */
    step(1); CHECK_EQ(cpu.r[15], STACK - 4); CHECK_EQ(be_read(&ram[STACK - 4], 4), 0xDEADBEEF);
    step(1); CHECK_EQ(cpu.r[2], 0xDEADBEEF); CHECK_EQ(cpu.r[15], STACK);

    begin();
    ram[0x2000] = 0x80;
    cpu.r[3] = 0x2000;
    emit(0x6430); /* mov.b @r3,r4 */
    emit(0x6534); /* mov.b @r3+,r5 */
    emit(0x6334); /* mov.b @r3+,r3: the loaded value wins */
    step(1); CHECK_EQ(cpu.r[4], 0xFFFFFF80);
    step(1); CHECK_EQ(cpu.r[5], 0xFFFFFF80); CHECK_EQ(cpu.r[3], 0x2001);
    cpu.r[3] = 0x2000;
    step(1); CHECK_EQ(cpu.r[3], 0xFFFFFF80);

    /* PC relative */
    begin();
    emit(0x9101); /* 1000 mov.w @(0x1006),r1 */
    emit(0xC701); /* 1002 mova @(0x1008),r0 */
    emit(NOP);    /* 1004 */
    emit(0x8001); /* 1006 data */
    step(2); CHECK_EQ(cpu.r[1], 0xFFFF8001); CHECK_EQ(cpu.r[0], 0x1008);

    /* GBR relative, register displacement, indexed */
    begin();
    cpu.gbr = 0x3000; cpu.r[0] = 0x12345678;
    emit(0xC202); /* mov.l r0,@(8,gbr) */
    emit(0xE000); /* mov #0,r0 */
    emit(0xC602); /* mov.l @(8,gbr),r0 */
    emit(0x1203); /* mov.l r0,@(12,r2) */
    emit(0x5323); /* mov.l @(12,r2),r3 */
    emit(0xE004); /* mov #4,r0 */
    emit(0x0234); /* mov.b r3,@(r0,r2) */
    emit(0x042C); /* mov.b @(r0,r2),r4 */
    emit(0xCF0F); /* or.b #15,@(r0,gbr) */
    cpu.r[2] = 0x4000;
    step(3); CHECK_EQ(cpu.r[0], 0x12345678); CHECK_EQ(be_read(&ram[0x3008], 4), 0x12345678);
    step(2); CHECK_EQ(cpu.r[3], 0x12345678); CHECK_EQ(be_read(&ram[0x400C], 4), 0x12345678);
    step(3); CHECK_EQ(cpu.r[4], 0x78); CHECK_EQ(ram[0x4004], 0x78);
    step(1); CHECK_EQ(ram[0x3004], 0x0F);
}

static void test_shifts(void)
{
    begin();
    cpu.r[1] = 0x80000001;
    emit(0x4104); /* rotl */
    emit(0x4105); /* rotr */
    emit(0x4121); /* shar */
    emit(0x4101); /* shlr */
    emit(0x4124); /* rotcl */
    emit(0x4125); /* rotcr */
    emit(0x4129); /* shlr16 */
    emit(0x4108); /* shll2 */
    emit(0x4100); /* shll */
    step(1); CHECK_EQ(cpu.r[1], 0x00000003); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[1], 0x80000001); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[1], 0xC0000000); CHECK_EQ(T(), 1);
    step(1); CHECK_EQ(cpu.r[1], 0x60000000); CHECK_EQ(T(), 0);
    step(1); CHECK_EQ(cpu.r[1], 0xC0000000); CHECK_EQ(T(), 0);
    step(1); CHECK_EQ(cpu.r[1], 0x60000000); CHECK_EQ(T(), 0);
    step(1); CHECK_EQ(cpu.r[1], 0x00006000);
    step(1); CHECK_EQ(cpu.r[1], 0x00018000);
    step(1); CHECK_EQ(cpu.r[1], 0x00030000); CHECK_EQ(T(), 0);
}

static void test_misc(void)
{
    begin();
    cpu.r[1] = 0x12345678; cpu.r[3] = 0xAABBCCDD; cpu.r[8] = 0x00340000; cpu.r[9] = 0x2000;
    emit(0x6218); /* swap.b r1,r2 */
    step(1); CHECK_EQ(cpu.r[2], 0x12347856);
    emit(0x6219); /* swap.w r1,r2 */
    step(1); CHECK_EQ(cpu.r[2], 0x56781234);
    emit(0x231D); /* xtrct r1,r3 */
    step(1); CHECK_EQ(cpu.r[3], 0x5678AABB);
    emit(0x641E); /* exts.b r1,r4 */
    emit(0x651D); /* extu.w r1,r5 */
    emit(0x661B); /* neg r1,r6 */
    emit(0x6717); /* not r1,r7 */
    step(4);
    CHECK_EQ(cpu.r[4], 0x78); CHECK_EQ(cpu.r[5], 0x5678);
    CHECK_EQ(cpu.r[6], 0xEDCBA988); CHECK_EQ(cpu.r[7], 0xEDCBA987);
    emit(0x281C); /* cmp/str r1,r8 */
    step(1); CHECK_EQ(T(), 1);
    emit(0x491B); /* tas.b @r9 */
    emit(0x491B);
    step(1); CHECK_EQ(T(), 1); CHECK_EQ(ram[0x2000], 0x80);
    step(1); CHECK_EQ(T(), 0);
    emit(0x88FF); /* cmp/eq #-1,r0 */
    cpu.r[0] = 0xFFFFFFFF;
    step(1); CHECK_EQ(T(), 1);
    emit(0x3A13); /* cmp/ge r1,r10 */
    emit(0x3A12); /* cmp/hs r1,r10 */
    cpu.r[10] = 0x80000000;
    step(1); CHECK_EQ(T(), 0); /* signed: negative < positive */
    step(1); CHECK_EQ(T(), 1); /* unsigned: bigger */
}

static void test_exceptions(void)
{
    /* trapa / rte */
    begin();
    vector(0x20, 0x1100);
    emit(0xE101); /* 1000 mov #1,r1 */
    emit(0xC320); /* 1002 trapa #32 */
    emit(0x7101); /* 1004 add #1,r1 */
    halt();
    org = 0x1100;
    emit(0x7110); /* add #16,r1 */
    emit(0x002B); /* rte */
    emit(NOP);
    step(2); CHECK_EQ(cpu.pc, 0x1100); CHECK_EQ(cpu.r[15], STACK - 8);
    CHECK_EQ(be_read(&ram[STACK - 8], 4), 0x1004);
    run(); CHECK_EQ(cpu.r[1], 18); CHECK_EQ(cpu.r[15], STACK);

    /* external interrupt: masked first, then accepted */
    begin();
    vector(0x41, 0x1200);
    emit(NOP);    /* 1000 */
    emit(0xE000); /* 1002 mov #0,r0 */
    emit(0x400E); /* 1004 ldc r0,sr */
    emit(NOP);    /* 1006 */
    emit(NOP);    /* 1008 */
    halt();
    org = 0x1200;
    emit(0x7501); /* add #1,r5 */
    emit(0x002B); /* rte */
    emit(NOP);
    sh2_set_irl(&cpu, 6, 0x41);
    step(3); CHECK_EQ(cpu.pc, 0x1006); /* I=15 kept it out so far */
    step(1); CHECK_EQ(cpu.pc, 0x1008); /* the instruction after LDC runs first */
    step(1); CHECK_EQ(cpu.pc, 0x1200); CHECK_EQ((cpu.sr >> 4) & 0xF, 6);
    CHECK_EQ(be_read(&ram[STACK - 8], 4), 0x1008);
    CHECK_EQ(be_read(&ram[STACK - 4], 4), 0);
    sh2_set_irl(&cpu, 0, 0);
    run(); CHECK_EQ(cpu.r[5], 1); CHECK_EQ(cpu.sr & 0xF0, 0); CHECK_EQ(cpu.pc, 0x100A);

    /* a request still there after RTE: the mask put back is compared
     * with it 5 states later, and the code it broke into goes on till
     * then (the slave's blanking interrupts are held all the blank long) */
    begin();
    vector(0x41, 0x1200);
    emit(0xE000); /* 1000 mov #0,r0 */
    emit(0x400E); /* 1002 ldc r0,sr */
    emit(NOP);    /* 1004 */
    emit(0x7601); /* 1006 add #1,r6 */
    emit(0x7601); /* 1008 add #1,r6 */
    emit(0x7601); /* 100A add #1,r6 */
    emit(0x7601); /* 100C add #1,r6 */
    emit(0x7601); /* 100E add #1,r6 */
    emit(0x7601); /* 1010 add #1,r6 */
    halt();
    org = 0x1200;
    emit(0x7501); /* add #1,r5 */
    emit(0x002B); /* rte */
    emit(NOP);
    step(3);
    sh2_set_irl(&cpu, 6, 0x41);
    step(1); CHECK_EQ(cpu.pc, 0x1200);
    step(2); CHECK_EQ(cpu.pc, 0x1006);  /* back, the request still on */
    for (int i = 0; i < 12 && cpu.pc != 0x1200; i++)
        step(1);
    CHECK_EQ(cpu.pc, 0x1200);
    CHECK_EQ(cpu.r[5], 1);
    CHECK_EQ(cpu.r[6] >= 1 && cpu.r[6] <= 5, 1);
    sh2_set_irl(&cpu, 0, 0);

    /* sleep wakes up on an interrupt */
    begin();
    vector(0x41, 0x1200);
    emit(0xE000); /* 1000 mov #0,r0 */
    emit(0x400E); /* 1002 ldc r0,sr */
    emit(0x001B); /* 1004 sleep */
    halt();       /* 1006 */
    org = 0x1200;
    emit(0x002B); emit(NOP);
    step(10); CHECK_EQ(cpu.sleeping, 1); CHECK_EQ(cpu.pc, 0x1006);
    sh2_set_irl(&cpu, 1, 0x41);
    step(1); CHECK_EQ(cpu.sleeping, 0); CHECK_EQ(cpu.pc, 0x1200);

    /* standby: the NMI that ends it finds the FRT and DMAC initialized */
    for (int sby = 0; sby < 2; sby++) {
        begin();
        vector(11, 0x1200);
        emit(0x001B); /* 1000 sleep */
        halt();
        org = 0x1200;
        emit(0x002B); emit(NOP);
        sh2_mem_write(&cpu, 0xFFFFFE91, sby ? 0x80 : 0x00, 1); /* SBYCR */
        sh2_mem_write(&cpu, 0xFFFFFE10, 0x81, 1);              /* TIER: ICIE */
        sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5401, 4);            /* CHCR0 */
        sh2_frt_input_capture(&cpu);
        step(3); CHECK_EQ(cpu.sleeping, 1);
        sh2_nmi(&cpu);
        step(1); CHECK_EQ(cpu.pc, 0x1200);
        CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x80, sby ? 0 : 0x80); /* ICF */
        CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE10, 1), sby ? 0x01 : 0x81);
        CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF8C, 4), sby ? 0 : 0x5401);
        CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE91, 1), sby ? 0x80 : 0); /* SBYCR is kept */
    }

    /* general illegal instruction */
    begin();
    vector(4, 0x1300);
    emit(0xFFFF);
    step(1); CHECK_EQ(cpu.pc, 0x1300); CHECK_EQ(be_read(&ram[STACK - 8], 4), 0x1000);

    /* slot illegal instruction: a branch in a delay slot */
    begin();
    vector(6, 0x1400);
    emit(0xA006); /* 1000 bra 0x1010 */
    emit(0xA000); /* 1002 bra (illegal here) */
    step(1); CHECK_EQ(cpu.pc, 0x1400); CHECK_EQ(be_read(&ram[STACK - 8], 4), 0x1010);
}

static void test_onchip(void)
{
    begin();
    /* DIVU 32 / 32 */
    sh2_mem_write(&cpu, 0xFFFFFF00, 7, 4);
    sh2_mem_write(&cpu, 0xFFFFFF04, 100, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF04, 4), 14);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF10, 4), 2);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF14, 4), 14);
    sh2_mem_write(&cpu, 0xFFFFFF00, (u32)-7, 4);
    sh2_mem_write(&cpu, 0xFFFFFF04, 100, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF04, 4), (u32)-14);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF10, 4), 2);
    /* DIVU 64 / 32 */
    sh2_mem_write(&cpu, 0xFFFFFF00, 0x10000, 4);
    sh2_mem_write(&cpu, 0xFFFFFF10, 1, 4);
    sh2_mem_write(&cpu, 0xFFFFFF14, 0, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF14, 4), 0x10000);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF08, 4), 0);
    /* FFFFFF1C reads the quotient; writing it back starts nothing */
    sh2_mem_write(&cpu, 0xFFFFFF00, 10, 4);
    sh2_mem_write(&cpu, 0xFFFFFF04, 130, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF1C, 4), 13);
    sh2_mem_write(&cpu, 0xFFFFFF1C, 13, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF1C, 4), 13);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF14, 4), 13);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF10, 4), 0);
    /* division by zero raises OVF */
    sh2_mem_write(&cpu, 0xFFFFFF00, 0, 4);
    sh2_mem_write(&cpu, 0xFFFFFF04, 5, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF08, 4) & 1, 1);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF04, 4), 0x7FFFFFFF);
    /* with the overflow interrupt on the quotient does not saturate */
    sh2_mem_write(&cpu, 0xFFFFFF08, 2, 4);      /* OVFIE, OVF cleared */
    sh2_mem_write(&cpu, 0xFFFFFF04, 5, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF08, 4), 3);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF04, 4) == 0x7FFFFFFF, 0);
    sh2_mem_write(&cpu, 0xFFFFFF08, 0, 4);
    /* an access while the unit divides waits for the end, 39 cycles from
     * the write that started it */
    sh2_mem_write(&cpu, 0xFFFFFF00, 7, 4);
    cpu.fill_stall = 0;
    sh2_mem_write(&cpu, 0xFFFFFF04, 100, 4);
    cpu.cycles += 10;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF04, 4), 14);
    CHECK_EQ(cpu.fill_stall, 29);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF14, 4), 14); /* paid once */
    CHECK_EQ(cpu.fill_stall, 29);
    cpu.fill_stall = 0;

    /* address array write: tag and valid bit from the address, LRU from
     * the data; read back from the same entry and way */
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x00, 1);                /* CCR: way 0 */
    sh2_mem_write(&cpu, 0x60000000 | 0x00123400 | (5 << 4) | 4, 0x0FFFFFFF & ~0x3F0u, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0x60000000 | (5 << 4), 4), 0x00123400 | 4);
    /* DMAOR: NMIF and AE can only be cleared, the upper bytes read 0 */
    sh2_mem_write(&cpu, 0xFFFFFFB0, 0xFFFFFFFF, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFFB0, 4), 0x09);
    sh2_mem_write(&cpu, 0xFFFFFFB0, 0, 4);

    /* DMAC TE: cleared only by writing 0 after reading 1, and while it is
     * 1 setting DE starts nothing. A channel set up again without reading
     * TE (an interrupt handler used it in between) stays put. */
    memset(ram + 0x3000, 0, 16);
    be_write(ram + 0x2000, 0x11223344, 4);
    be_write(ram + 0x2004, 0x55667788, 4);
    sh2_mem_write(&cpu, 0xFFFFFFB0, 1, 4);                   /* DMAOR: DME */
    sh2_mem_write(&cpu, 0xFFFFFF80, 0x2000, 4);              /* SAR0 */
    sh2_mem_write(&cpu, 0xFFFFFF84, 0x3000, 4);              /* DAR0 */
    sh2_mem_write(&cpu, 0xFFFFFF88, 1, 4);                   /* TCR0 */
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5601, 4);              /* words, auto */
    CHECK_EQ(be_read(ram + 0x3000, 2), 0x1122);
    cpu.cycles += 100;                                        /* let it end */
    sh2_mem_write(&cpu, 0xFFFFFF80, 0x2002, 4);
    sh2_mem_write(&cpu, 0xFFFFFF84, 0x3002, 4);
    sh2_mem_write(&cpu, 0xFFFFFF88, 3, 4);
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5601, 4);              /* TE not read */
    CHECK_EQ(be_read(ram + 0x3002, 2), 0);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF8C, 4), 0x5603);     /* reads TE */
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5601, 4);              /* now it goes */
    CHECK_EQ(be_read(ram + 0x3002, 4), 0x33445566);
    CHECK_EQ(be_read(ram + 0x3006, 2), 0x7788);
    cpu.cycles += 100;
    sh2_mem_read(&cpu, 0xFFFFFF8C, 4);
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF8C, 4), 0);
    sh2_mem_write(&cpu, 0xFFFFFFB0, 0, 4);

    /* SCI: clearing TDRE with the transmitter on sends the byte. TDRE
     * comes back at once (EGWord sends from the slave and waits for it),
     * TEND when the frame is out: start bit and 8 data bits of 128 * 256
     * cycles each at BRR = FF and clock select 0 */
    begin();
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1), 0x84);       /* SSR after reset */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE01, 1), 0xFF);       /* BRR */
    sh2_mem_write(&cpu, 0xFFFFFE02, 0x20, 1);                /* SCR: TE */
    sh2_mem_write(&cpu, 0xFFFFFE03, 0x41, 1);                /* TDR */
    sh2_mem_write(&cpu, 0xFFFFFE04, 0x7F, 1);                /* clear TDRE */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1) & 0x84, 0x80);
    cpu.cycles += 9 * 128 * 256 - 1;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1) & 0x84, 0x80);
    cpu.cycles += 1;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1) & 0x84, 0x84);
    sh2_mem_write(&cpu, 0xFFFFFE04, 0xFF, 1);                /* no flag can be set */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1), 0x85);       /* only MPBT */
    /* an outside clock nothing drives: the byte never goes out */
    sh2_mem_write(&cpu, 0xFFFFFE02, 0x22, 1);                /* SCR: TE, CKE1 */
    sh2_mem_write(&cpu, 0xFFFFFE04, 0x7F, 1);
    cpu.cycles += 1u << 30;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1) & 0x84, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE02, 0x00, 1);                /* TE off: both set */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE04, 1) & 0x84, 0x84);

    /* DIVU overflow interrupt */
    begin();
    vector(0x50, 0x1500);
    emit(NOP);
    cpu.sr = 0;
    sh2_mem_write(&cpu, 0xFFFFFEE2, 0x5000, 2); /* IPRA: DIVU level 5 */
    sh2_mem_write(&cpu, 0xFFFFFF0C, 0x50, 4);   /* VCRDIV */
    sh2_mem_write(&cpu, 0xFFFFFF08, 2, 4);      /* OVFIE */
    sh2_mem_write(&cpu, 0xFFFFFF04, 5, 4);      /* 5 / 0 */
    step(1); CHECK_EQ(cpu.pc, 0x1500); CHECK_EQ((cpu.sr >> 4) & 0xF, 5);

    /* an NMI sets NMIF in DMAOR, which stays until written 0 */
    begin();
    vector(11, 0x1600);
    emit(NOP);
    sh2_nmi(&cpu);
    step(1); CHECK_EQ(cpu.pc, 0x1600);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFFB0, 4), 0x02);
    sh2_mem_write(&cpu, 0xFFFFFFB0, 0, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFFB0, 4), 0);

    /* FRT counts cycles / 8 by default and can raise OVI */
    begin();
    for (int i = 0; i < 64; i++)
        emit(NOP);
    step(16);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE12, 2), 2);
    sh2_mem_write(&cpu, 0xFFFFFE12, 0xFFFF, 2);
    step(8);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x02, 0x02);
    sh2_mem_write(&cpu, 0xFFFFFE11, 0, 1);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x02, 0);

    /* bytes of FRC go through TEMP: the upper byte written alone waits,
     * the lower one read comes from the upper byte's read */
    sh2_mem_write(&cpu, 0xFFFFFE12, 0x1234, 2);
    sh2_mem_write(&cpu, 0xFFFFFE12, 0x56, 1);
    CHECK_EQ(cpu.frc, 0x1234);
    sh2_mem_write(&cpu, 0xFFFFFE13, 0x78, 1);
    CHECK_EQ(cpu.frc, 0x5678);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE12, 1), 0x56);
    cpu.frc = 0x5799;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE13, 1), 0x78);

    /* input capture latches FRC */
    sh2_mem_write(&cpu, 0xFFFFFE12, 0x1234, 2);
    sh2_frt_input_capture(&cpu);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE18, 2), 0x1234);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x80, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE11, 0, 1);       /* read as 1 above: cleared */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x80, 0);

    /* a flag set between the read and the write of 0 is not cleared */
    sh2_frt_input_capture(&cpu);
    sh2_mem_write(&cpu, 0xFFFFFE11, 0, 1);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x80, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE11, 0, 1);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE11, 1) & 0x80, 0);

    /* the CPU counts how deep it is inside the input capture interrupt,
     * an interrupt taken inside it included, until the RTE that leaves it */
    begin();
    vector(0x64, 0x1500);
    vector(0x50, 0x1600);
    for (int i = 0; i < 8; i++)
        emit(NOP);
    org = 0x1500; emit(NOP); emit(NOP); emit(0x002B); emit(NOP); /* RTE */
    org = 0x1600; emit(0x002B); emit(NOP);
    cpu.sr = 0;
    sh2_mem_write(&cpu, 0xFFFFFE60, 0x0300, 2);  /* IPRB: FRT level 3 */
    sh2_mem_write(&cpu, 0xFFFFFE66, 0x6400, 2);  /* VCRC: input capture vector 0x64 */
    sh2_mem_write(&cpu, 0xFFFFFE10, 0x81, 1);    /* TIER: ICIE */
    step(1);
    CHECK_EQ(cpu.in_capture, 0);
    sh2_frt_input_capture(&cpu);
    step(1);
    CHECK_EQ(cpu.pc, 0x1500);
    CHECK_EQ(cpu.in_capture, 1);
    sh2_mem_read(&cpu, 0xFFFFFE11, 1);
    sh2_mem_write(&cpu, 0xFFFFFE11, 0, 1);       /* the flag is cleared */
    sh2_mem_write(&cpu, 0xFFFFFEE2, 0x5000, 2);  /* IPRA: DIVU level 5 */
    sh2_mem_write(&cpu, 0xFFFFFF0C, 0x50, 4);    /* VCRDIV */
    sh2_mem_write(&cpu, 0xFFFFFF08, 2, 4);       /* OVFIE */
    sh2_mem_write(&cpu, 0xFFFFFF04, 5, 4);       /* 5 / 0 */
    step(1);
    CHECK_EQ(cpu.pc, 0x1600);
    CHECK_EQ(cpu.in_capture, 2);
    sh2_mem_write(&cpu, 0xFFFFFF08, 0, 4);       /* overflow cleared */
    step(1);                                     /* RTE and its slot */
    CHECK_EQ(cpu.pc & 0xFF00, 0x1500);
    CHECK_EQ(cpu.in_capture, 1);
    for (int i = 0; i < 8 && cpu.pc >= 0x1500 && cpu.pc < 0x1508; i++)
        step(1);
    CHECK_EQ(cpu.in_capture, 0);
    CHECK_EQ(cpu.pc & 0xFF00, CODE);
    /* another interrupt is not counted; the mask the RTE put back is
     * compared with it 5 states later, the code goes on till then */
    sh2_mem_write(&cpu, 0xFFFFFF08, 2, 4);
    sh2_mem_write(&cpu, 0xFFFFFF04, 5, 4);
    for (int i = 0; i < 8 && cpu.pc != 0x1600; i++)
        step(1);
    CHECK_EQ(cpu.pc, 0x1600);
    CHECK_EQ(cpu.in_capture, 0);

    /* watchdog: word writes with a key only; interval mode raises its
     * interrupt when WTCNT wraps around */
    begin();
    vector(0x70, 0x1500);
    for (int i = 0; i < 64; i++)
        emit(NOP);
    org = 0x1500; emit(NOP); emit(NOP);
    cpu.sr = 0xF0;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1), 0x18);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE83, 1), 0x1F);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0x20, 1);    /* a byte write does nothing */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1), 0x18);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA520, 2);  /* TME, interval mode, clock / 2 */
    sh2_mem_write(&cpu, 0xFFFFFE80, 0x5AF0, 2);  /* WTCNT */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 2), 0x38F0);
    step(8);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE81, 1), 0xF4);
    step(24);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0x80); /* OVF */
    sh2_mem_write(&cpu, 0xFFFFFEE2, 0x0040, 2);  /* IPRA: watchdog level 4 */
    sh2_mem_write(&cpu, 0xFFFFFEE4, 0x7000, 2);  /* VCRWDT: vector 0x70 */
    cpu.sr = 0;
    step(1);
    CHECK_EQ(cpu.pc, 0x1500);
    cpu.wdt_ovf_read = false;
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA520, 2);  /* not read as 1 since: kept */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA520, 2);  /* OVF cleared by writing 0 */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA500, 2);  /* TME off: the count goes back to 0 */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE81, 1), 0);
    /* writing OVF as 1 keeps it, but stopping the timer clears it */
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA520, 2);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0x5AFF, 2);
    step(2);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA5A0, 2);  /* OVF written as 1, TME on */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0x80);
    sh2_mem_write(&cpu, 0xFFFFFE80, 0xA582, 2);  /* OVF written as 1, TME off */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE80, 1) & 0x80, 0);

    /* cache data array works as RAM */
    sh2_mem_write(&cpu, 0xC0000010, 0xCAFEBABE, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xC0000010, 4), 0xCAFEBABE);
    /* and is seen again at 0x80000000, only the low 12 bits counting */
    CHECK_EQ(sh2_mem_read(&cpu, 0x902DF010, 4), 0xCAFEBABE);
    sh2_mem_write(&cpu, 0x80000F83, 0x5A, 1);
    CHECK_EQ(sh2_mem_read(&cpu, 0xC0000F83, 1), 0x5A);
}

static void test_dasm(void)
{
    char b[64];
    CHECK_STR(sh2_dasm(0, 0x0009, b, sizeof b), "nop");
    CHECK_STR(sh2_dasm(0, 0xE1FB, b, sizeof b), "mov     #-5,r1");
    CHECK_STR(sh2_dasm(0, 0x6123, b, sizeof b), "mov     r2,r1");
    CHECK_STR(sh2_dasm(0, 0x2F16, b, sizeof b), "mov.l   r1,@-r15");
    CHECK_STR(sh2_dasm(0, 0x5323, b, sizeof b), "mov.l   @(12,r2),r3");
    CHECK_STR(sh2_dasm(0x1000, 0xA002, b, sizeof b), "bra     0x00001008");
    CHECK_STR(sh2_dasm(0x1008, 0x8BFC, b, sizeof b), "bf      0x00001004");
    CHECK_STR(sh2_dasm(0x1002, 0xD205, b, sizeof b), "mov.l   @(0x00001018),r2");
    CHECK_STR(sh2_dasm(0, 0x8112, b, sizeof b), "mov.w   r0,@(4,r1)");
    CHECK_STR(sh2_dasm(0, 0x412F, b, sizeof b), "mac.w   @r2+,@r1+");
    CHECK_STR(sh2_dasm(0, 0xC320, b, sizeof b), "trapa   #32");
    CHECK_STR(sh2_dasm(0, 0xFFFF, b, sizeof b), ".word   0xFFFF");
}

static void test_save_state(void)
{
    const char *path = "build/test_state.tmp";
    saturn_t *sat = saturn_create(), *other = saturn_create();
    char err[160] = "";
    if (!sat || !other) { fails++; puts("FAIL: saturn_create"); return; }

    /* 200: add #1,r0 / mov.l r0,@r1 / bra 200 / nop, r1 = 06001000 */
    be_write(&sat->bios[0], 0x00000200, 4);
    be_write(&sat->bios[4], 0x06002000, 4);
    u8 *p = &sat->bios[0x200];
    be_write(p + 0, 0xD102, 2);      /* 200 mov.l @(0x20C),r1 */
    be_write(p + 2, 0x7001, 2);      /* 202 add #1,r0 */
    be_write(p + 4, 0x2102, 2);      /* 204 mov.l r0,@r1 */
    be_write(p + 6, 0xAFFC, 2);      /* 206 bra 202 */
    be_write(p + 8, NOP, 2);
    be_write(p + 12, 0x06001000, 4); /* 20C */
    memcpy(other->bios, sat->bios, sizeof sat->bios);
    saturn_reset(sat);
    for (int i = 0; i < 5000; i++)
        saturn_step(sat);
    CHECK_EQ(saturn_state_save(sat, path, err, sizeof err), true);
    for (int i = 0; i < 3000; i++)
        saturn_step(sat);
    u32 r0 = sat->master.r[0], pc = sat->master.pc;
    u64 cycles = sat->master.cycles;
    u32 stored = be_read(&sat->wram_hi[0x1000], 4);
    CHECK_EQ(stored + 1 >= r0, true);

    /* back to the state, in the same machine and in another one */
    CHECK_EQ(saturn_state_load(sat, path, err, sizeof err), true);
    for (int i = 0; i < 3000; i++)
        saturn_step(sat);
    CHECK_EQ(sat->master.r[0], r0);
    CHECK_EQ(sat->master.pc, pc);
    CHECK_EQ(sat->master.cycles, cycles);
    CHECK_EQ(saturn_state_load(other, path, err, sizeof err), true);
    CHECK_EQ(other->master.bus.ctx == other, true);
    CHECK_EQ(other->master.bus.wpage[0xC0] == other->wram_hi, true);
    CHECK_EQ(other->sound_cpu.bus.read != NULL && other->sound_cpu.bus.ctx == other, true);
    for (int i = 0; i < 3000; i++)
        saturn_step(other);
    CHECK_EQ(other->master.r[0], r0);
    CHECK_EQ(be_read(&other->wram_hi[0x1000], 4), stored);
    CHECK_EQ(be_read(&sat->wram_hi[0x1000], 4), stored);

    /* not a state */
    CHECK_EQ(hal_file_save(path, "nothing", 7), true);
    CHECK_EQ(saturn_state_load(sat, path, err, sizeof err), false);
    CHECK_EQ(sat->master.r[0], r0);
    remove(path);
    saturn_destroy(sat);
    saturn_destroy(other);
}

static void test_saturn_bus(void)
{
    saturn_t *sat = saturn_create();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    /* tiny fake BIOS: reset vectors plus a program that fills VDP2 VRAM */
    be_write(&sat->bios[0], 0x00000200, 4);
    be_write(&sat->bios[4], 0x06002000, 4);
    u8 *p = &sat->bios[0x200];
    be_write(p + 0,  0xD103, 2);     /* 200 mov.l @(0x210),r1  (VDP2 VRAM) */
    be_write(p + 2,  0xE210, 2);     /* 202 mov #16,r2 */
    be_write(p + 4,  0x2122, 2);     /* 204 mov.l r2,@r1 */
    be_write(p + 6,  0x7104, 2);     /* 206 add #4,r1 */
    be_write(p + 8,  0x4210, 2);     /* 208 dt r2 */
    be_write(p + 10, 0x8BFB, 2);     /* 20A bf 0x204 */
    be_write(p + 12, HALT, 2);       /* 20C */
    be_write(p + 14, NOP, 2);
    be_write(p + 16, 0x25E00000, 4); /* 210, through the cache-through mirror */
    saturn_reset(sat);

    CHECK_EQ(sat->master.pc, 0x200);
    CHECK_EQ(sat->master.r[15], 0x06002000);
    for (int i = 0; i < 200; i++)
        saturn_step(sat);
    CHECK_EQ(sat->master.pc, 0x20C);
    CHECK_EQ(be_read(&sat->vdp2_vram[0], 4), 16);
    CHECK_EQ(be_read(&sat->vdp2_vram[60], 4), 1);
    CHECK_EQ(sat->unmapped_count, 0);

    /* ROM is read only */
    saturn_write(sat, 0x00000000, 0x12345678, 4);
    CHECK_EQ(saturn_read(sat, 0x00000000, 4), 0x00000200);

    /* work RAM and its mirrors */
    saturn_write(sat, 0x06000100, 0xA5A5F00D, 4);
    CHECK_EQ(saturn_read(sat, 0x06100100, 4), 0xA5A5F00D);
    CHECK_EQ(sh2_mem_read(&sat->master, 0x26000102, 2), 0xF00D);
    saturn_write(sat, 0x00200000, 0x77, 1);
    CHECK_EQ(sat->wram_lo[0], 0x77);
    CHECK_EQ(saturn_read(sat, 0x06000100, 1), 0xA5);

    /* unmapped reads are counted */
    saturn_read(sat, 0x02000000, 4);
    CHECK_EQ(sat->unmapped_count, 1);

    /* BCR1 tells master and slave apart */
    CHECK_EQ(sh2_mem_read(&sat->master, 0xFFFFFFE0, 4), 0x03F0);
    CHECK_EQ(sh2_mem_read(&sat->slave, 0xFFFFFFE0, 4), 0x83F0);

    /* MINIT hits the slave's input capture */
    saturn_write(sat, 0x01000000, 0, 2);
    CHECK_EQ(sat->slave.io[0x11] & 0x80, 0x80);
    CHECK_EQ(sat->master.io[0x11] & 0x80, 0);

    saturn_destroy(sat);
}

/* Machine with a fake BIOS that just spins at 0x200. */
/* The VDP1 draws in step with time: lets it finish the list it is on. */
static void draw_done(saturn_t *sat)
{
    for (int i = 0; i < 100000 && sat->vdp1.busy; i++)
        vdp1_tick(sat, 1000);
}

static saturn_t *idle_machine(void)
{
    saturn_t *sat = saturn_create();
    if (!sat)
        return NULL;
    be_write(&sat->bios[0], 0x00000200, 4);
    be_write(&sat->bios[4], 0x06002000, 4);
    be_write(&sat->bios[0x200], HALT, 2);
    be_write(&sat->bios[0x202], NOP, 2);
    saturn_reset(sat);
    return sat;
}

static void spin(saturn_t *sat, int cycles)
{
    while (cycles > 0)
        cycles -= saturn_step(sat);
}

static void test_game_profiles(void)
{
    game_id_t id = { "T-13308G", "V1.001" };
    const game_profile_t *p = game_profile_find(&id);
    CHECK_EQ(p != NULL, true);
    CHECK_EQ(p && p->needs != NULL, true);         /* any version */
    strcpy(id.version, "V9.999");
    CHECK_EQ(game_profile_find(&id) == p, true);
    strcpy(id.product, "T-13308");                 /* the whole number only */
    CHECK_EQ(game_profile_find(&id) == NULL, true);
    strcpy(id.product, "");
    CHECK_EQ(game_profile_find(&id) == NULL, true);

    /* Die Hard Trilogy runs with the slot empty */
    game_id_t dh = { "T-16103H", "V1.000" };
    p = game_profile_find(&dh);
    CHECK_EQ(p && p->cart == SAT_CART_NONE && !p->needs, true);
}

static void test_cart(void)
{
    saturn_t *sat = idle_machine();

    /* empty slot: all ones */
    CHECK_EQ(saturn_read(sat, 0x24FFFFFF, 1), 0xFF);
    CHECK_EQ(saturn_read(sat, 0x22400000, 4), 0xFFFFFFFF);

    /* 4M extended RAM cartridge */
    saturn_set_cart(sat, SAT_CART_RAM4M);
    CHECK_EQ(saturn_read(sat, 0x24FFFFFF, 1), 0x5C);
    CHECK_EQ(saturn_read(sat, 0x24FFFFFE, 2), 0xFF5C);
    CHECK_EQ(saturn_read(sat, 0x24FFFFFD, 1), 0xFF);
    saturn_write(sat, 0x22400000, 0x11223344, 4);
    saturn_write(sat, 0x227FFFFC, 0x55667788, 4);
    CHECK_EQ(saturn_read(sat, 0x02400000, 4), 0x11223344);
    CHECK_EQ(be_read(&sat->cart_ram[0x3FFFFC], 4), 0x55667788);
    CHECK_EQ(sat->master.bus.rpage[0x4F] == sat->cart_ram + 0x380000, 1);
    CHECK_EQ(sat->slave.bus.wpage[0x48] == sat->cart_ram, 1);

    /* 1M: two 512K halves at 2400000 and 2600000, nothing in between */
    saturn_set_cart(sat, SAT_CART_RAM1M);
    CHECK_EQ(saturn_read(sat, 0x24FFFFFF, 1), 0x5A);
    saturn_write(sat, 0x22600000, 0xCAFEF00D, 4);
    CHECK_EQ(be_read(&sat->cart_ram[0x80000], 4), 0xCAFEF00D);
    CHECK_EQ(saturn_read(sat, 0x22480000, 4), 0xFFFFFFFF);
    CHECK_EQ(sat->master.bus.rpage[0x49] == NULL, 1);
    CHECK_EQ(sat->master.bus.rpage[0x4C] == sat->cart_ram + 0x80000, 1);

    /* a game's ROM cartridge: read only at 2000000, repeated when smaller
     * than 4M, no ID byte, nothing in the RAM area */
    char path[] = "/tmp/saton-cart-XXXXXX", err[256];
    int fd = mkstemp(path);
    static u8 rom[0x100000];
    for (size_t i = 0; i < sizeof rom; i++)
        rom[i] = (u8)(i * 7 + (i >> 12));
    CHECK_EQ(fd >= 0 && write(fd, rom, sizeof rom) == (ssize_t)sizeof rom, 1);
    if (fd >= 0)
        close(fd);
    CHECK_EQ(saturn_load_cart_rom(sat, path, err, sizeof err), 1);
    unlink(path);
    CHECK_EQ(sat->cart, SAT_CART_ROM);
    CHECK_EQ(saturn_read(sat, 0x22000000, 4), be_read(rom, 4));
    CHECK_EQ(saturn_read(sat, 0x22312344, 2), be_read(rom + 0x12344, 2));
    saturn_write(sat, 0x22000000, 0, 4);
    CHECK_EQ(saturn_read(sat, 0x02000000, 4), be_read(rom, 4));
    CHECK_EQ(saturn_read(sat, 0x24FFFFFF, 1), 0xFF);
    CHECK_EQ(saturn_read(sat, 0x22400000, 4), 0xFFFFFFFF);
    CHECK_EQ(sat->master.bus.rpage[0x47] == sat->cart_ram + 0x380000, 1);
    CHECK_EQ(sat->slave.bus.wpage[0x40] == NULL, 1);
    CHECK_EQ(sat->master.bus.rpage[0x48] == NULL, 1);
    CHECK_EQ(saturn_load_cart_rom(sat, "/nonexistent/rom.bin", err, sizeof err), 0);

    saturn_set_cart(sat, SAT_CART_NONE);
    CHECK_EQ(sat->master.bus.rpage[0x40] == NULL, 1);
    CHECK_EQ(saturn_read(sat, 0x22000000, 4), 0xFFFFFFFF);

    saturn_destroy(sat);
}

static void test_smpc(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    /* direct mode: TH and TR select the buttons on port 1 */
    sat->smpc.pad1 = (u16)~(0x8000 | 0x0800 | 0x0080 | 0x0008);
    saturn_write(sat, 0x0010007D, 1, 1);    /* IOSEL: port 1 direct */
    saturn_write(sat, 0x00100079, 0x60, 1); /* DDR1: TH and TR out */
    saturn_write(sat, 0x00100075, 0x20, 1); /* TH 0 TR 1: Right Left Down Up */
    CHECK_EQ(saturn_read(sat, 0x00100075, 1), 0x37);
    saturn_write(sat, 0x00100075, 0x40, 1); /* TH 1 TR 0: Start A C B */
    CHECK_EQ(saturn_read(sat, 0x00100075, 1), 0x57);
    saturn_write(sat, 0x00100075, 0x00, 1); /* TH 0 TR 0: R X Y Z */
    CHECK_EQ(saturn_read(sat, 0x00100075, 1), 0x17);
    saturn_write(sat, 0x00100075, 0x60, 1); /* TH 1 TR 1: L, 1 0 0 */
    CHECK_EQ(saturn_read(sat, 0x00100075, 1), 0x74);
    CHECK_EQ(saturn_read(sat, 0x00100077, 1), 0x00); /* port 2 not direct */
    saturn_write(sat, 0x0010007D, 0, 1);
    CHECK_EQ(saturn_read(sat, 0x00100075, 1), 0x60); /* back to SMPC control */
    sat->smpc.pad1 = 0xFFFF;

    /* INTBACK asking for the system status */
    saturn_write(sat, 0x00100063, 1, 1);    /* SF */
    saturn_write(sat, 0x00100001, 1, 1);    /* IREG0 */
    saturn_write(sat, 0x00100003, 0, 1);    /* IREG1 */
    saturn_write(sat, 0x00100005, 0xF0, 1); /* IREG2 */
    saturn_write(sat, 0x0010001F, 0x10, 1); /* COMREG */
    CHECK_EQ(saturn_read(sat, 0x00100063, 1), 1);
    spin(sat, 100);
    CHECK_EQ(saturn_read(sat, 0x00100063, 1), 1); /* still busy */
    spin(sat, 5000);
    CHECK_EQ(saturn_read(sat, 0x00100063, 1), 0);
    CHECK_EQ(saturn_read(sat, 0x00100061, 1), 0x4F);          /* SR */
    CHECK_EQ(saturn_read(sat, 0x0010005F, 1), 0x10);          /* OREG31 */
    CHECK_EQ(saturn_read(sat, 0x00100021, 1) & 0x80, 0x80);   /* OREG0 */
    CHECK_EQ(saturn_read(sat, 0x00100033, 1), 4);             /* OREG9: region */
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_SMPC), 1u << SCU_INT_SMPC);

    /* INTBACK asking for status and then peripheral data */
    saturn_write(sat, 0x00100001, 1, 1);
    saturn_write(sat, 0x00100003, 0x08, 1);
    saturn_write(sat, 0x0010001F, 0x10, 1);
    spin(sat, 5000);
    CHECK_EQ(saturn_read(sat, 0x00100061, 1), 0x6F);
    saturn_write(sat, 0x00100001, 0x80, 1); /* continue */
    CHECK_EQ(saturn_read(sat, 0x00100063, 1), 1);
    spin(sat, 5000);
    CHECK_EQ(saturn_read(sat, 0x00100063, 1), 0);
    CHECK_EQ(saturn_read(sat, 0x00100061, 1), 0xC0);
    CHECK_EQ(saturn_read(sat, 0x00100021, 1), 0xF1);
    CHECK_EQ(saturn_read(sat, 0x00100023, 1), 0x02);
    CHECK_EQ(saturn_read(sat, 0x00100025, 1), 0xFF);
    CHECK_EQ(saturn_read(sat, 0x00100029, 1), 0xF0);

    /* a multi-controller in analog mode on port 1 (ID 16: buttons, stick
     * X and Y, R and L triggers) and a standard pad on port 2 */
    sat->smpc.dev[0] = SMPC_DEV_ANALOG;
    sat->smpc.dev[1] = SMPC_DEV_PAD;
    sat->smpc.pad1 = (u16)~0x0400;                     /* A */
    sat->smpc.pad2 = (u16)~0x8000;                     /* Right */
    memcpy(sat->smpc.analog[0], (u8[]){ 0x80, 0x20, 0xFF, 0x00 }, 4);
    saturn_write(sat, 0x00100063, 1, 1);
    saturn_write(sat, 0x00100001, 0, 1);
    saturn_write(sat, 0x00100003, 0x0A, 1);
    saturn_write(sat, 0x0010001F, 0x10, 1);
    spin(sat, 5000);
    while (saturn_read(sat, 0x00100063, 1))
        spin(sat, 1000);
    static const u8 want[] = { 0xF1, 0x16, 0xFB, 0xFF, 0x80, 0x20, 0xFF, 0x00,
                               0xF1, 0x02, 0x7F, 0xFF };
    for (unsigned i = 0; i < sizeof want; i++)
        CHECK_EQ(saturn_read(sat, 0x00100021 + 2 * i, 1), want[i]);
    /* direct mode on port 2 now reads that pad */
    saturn_write(sat, 0x0010007D, 2, 1);
    saturn_write(sat, 0x0010007B, 0x60, 1);
    saturn_write(sat, 0x00100077, 0x20, 1);            /* Right Left Down Up */
    CHECK_EQ(saturn_read(sat, 0x00100077, 1), 0x37);
    saturn_write(sat, 0x0010007D, 0, 1);
    /* a reset leaves the controllers plugged in */
    smpc_reset(sat);
    CHECK_EQ(sat->smpc.dev[0], SMPC_DEV_ANALOG);
    CHECK_EQ(sat->smpc.analog[0][1], 0x20);
    sat->smpc.dev[0] = SMPC_DEV_PAD;
    sat->smpc.dev[1] = SMPC_DEV_NONE;
    sat->smpc.pad1 = sat->smpc.pad2 = 0xFFFF;

    /* the Saturn keyboard on port 2 (ST-TECH-45): ID 34, the pad buttons on
     * their keys, then Make or Break and the key code, one change a read */
    sat->smpc.dev[1] = SMPC_DEV_KEYBOARD;
    sat->smpc.kb[0x1C >> 3] |= 1u << (0x1C & 7);       /* A, which is X too */
    sat->smpc.kb[0x58 >> 3] |= 1u << (0x58 & 7);       /* Caps Lock */
    static const u8 kb_want[3][6] = {
        { 0xF1, 0x34, 0xFF, 0xB8, 0x0E, 0x1C },        /* A down */
        { 0xF1, 0x34, 0xFF, 0xB8, 0x4E, 0x58 },        /* Caps down, locked */
        { 0xF1, 0x34, 0xFF, 0xF8, 0x47, 0x1C },        /* A up */
    };
    for (int r = 0; r < 3; r++) {
        if (r == 2)
            memset(sat->smpc.kb, 0, sizeof sat->smpc.kb);
        saturn_write(sat, 0x00100063, 1, 1);
        saturn_write(sat, 0x00100001, 0, 1);
        saturn_write(sat, 0x00100003, 0x0A, 1);
        saturn_write(sat, 0x0010001F, 0x10, 1);
        spin(sat, 5000);
        while (saturn_read(sat, 0x00100063, 1))
            spin(sat, 1000);
        for (unsigned i = 0; i < 6; i++)
            CHECK_EQ(saturn_read(sat, 0x00100021 + 2 * (4 + i), 1), kb_want[r][i]);
    }
    sat->smpc.dev[1] = SMPC_DEV_NONE;
    memset(sat->smpc.kb, 0, sizeof sat->smpc.kb);

    /* peripheral data alone asked for at once as the blanking starts: with
     * the acquisition time optimized (OPE 0) the reply waits for
     * VBlank-OUT, without it (OPE 1) it comes in the same blanking */
    for (int ope = 0; ope < 2; ope++) {
        while (sat->vdp2.vblank)
            spin(sat, 16);
        while (!sat->vdp2.vblank)
            spin(sat, 16);
        saturn_write(sat, 0x00100063, 1, 1);
        saturn_write(sat, 0x00100001, 0, 1);
        saturn_write(sat, 0x00100003, 0x08 | (ope << 1), 1);
        saturn_write(sat, 0x0010001F, 0x10, 1);
        spin(sat, 5000);
        CHECK_EQ(sat->vdp2.vblank, true);
        CHECK_EQ(saturn_read(sat, 0x00100063, 1), ope ? 0 : 1);
        while (sat->vdp2.vblank)
            spin(sat, 16);
        spin(sat, 5000);
        CHECK_EQ(saturn_read(sat, 0x00100063, 1), 0);
    }

    /* slave on / off */
    CHECK_EQ(sat->slave_on, 0);
    saturn_write(sat, 0x0010001F, 0x02, 1);
    spin(sat, 2000);
    CHECK_EQ(sat->slave_on, 1);
    CHECK_EQ(sat->slave.pc, 0x200);
    /* the first SINIT to the slave just started holds the master once */
    CHECK_EQ(sat->slave_fresh, 1);
    saturn_write(sat, 0x21000000, 0, 2);
    CHECK_EQ(sat->slave_fresh, 0);
    CHECK_EQ(sat->master_hold, SLAVE_START_HOLD);
    sat->master_hold = 0;
    saturn_write(sat, 0x21000000, 0, 2);
    CHECK_EQ(sat->master_hold, 0);
    /* SSHON to a slave already running leaves it running */
    sat->slave.pc = 0x06004000;
    saturn_write(sat, 0x0010001F, 0x02, 1);
    spin(sat, 2000);
    CHECK_EQ(sat->slave_on, 1);
    CHECK_EQ(sat->slave.pc == 0x200, 0);
    saturn_write(sat, 0x0010001F, 0x03, 1);
    spin(sat, 2000);
    CHECK_EQ(sat->slave_on, 0);

    /* SETSMEM is kept and reported back by INTBACK */
    saturn_write(sat, 0x00100001, 0xAB, 1);
    saturn_write(sat, 0x0010001F, 0x17, 1);
    spin(sat, 2000);
    saturn_write(sat, 0x00100001, 1, 1);
    saturn_write(sat, 0x00100003, 0, 1);
    saturn_write(sat, 0x0010001F, 0x10, 1);
    spin(sat, 5000);
    CHECK_EQ(saturn_read(sat, 0x00100039, 1), 0xAB); /* OREG12 */

    /* clock change sends an NMI to the master */
    be_write(&sat->bios[11 * 4], 0x00000300, 4);
    be_write(&sat->bios[0x300], HALT, 2);
    be_write(&sat->bios[0x302], NOP, 2);
    saturn_write(sat, 0x25B00402, 0x0118, 2); /* a DSP delay ring, as a boot sound leaves it */
    saturn_write(sat, 0x25B00800, 0x1234, 2);
    saturn_write(sat, 0x0010001F, 0x0E, 1);
    spin(sat, 2000);
    CHECK_EQ(sat->master.pc, 0x300);
    CHECK_EQ(sat->vdp2.cycles_per_line, 1820);
    /* and puts the sound chip back to its power on state */
    CHECK_EQ(saturn_read(sat, 0x25B00402, 2), 0);
    CHECK_EQ(saturn_read(sat, 0x25B00800, 2), 0);
    CHECK_EQ(sat->scsp.dsp_steps, 0);

    saturn_destroy(sat);
}

/* An interrupt the SCU has handed to the master stays pending until the
 * master takes it, masked or with its status bit written 0 meanwhile;
 * one never handed over is dropped by either */
static void test_scu_held_interrupt(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    saturn_write(sat, 0x25FE00A0, 0xBFFD, 4);  /* only VBlank-OUT open */
    scu_raise(sat, SCU_INT_VBLANK_OUT);
    CHECK_EQ(sat->master.irl_level, 14);
    saturn_write(sat, 0x25FE00A0, 0xBFFF, 4);  /* masked */
    saturn_write(sat, 0x25FE00A4, 0, 4);       /* status cleared */
    CHECK_EQ(sat->scu.ist & 2, 0);
    CHECK_EQ(sat->master.irl_level, 14);       /* still pending */
    scu_irq_ack(sat, &sat->master);
    CHECK_EQ(sat->master.irl_level, 0);

    /* masked from the start: never handed over, cleared for good */
    scu_raise(sat, SCU_INT_VBLANK_OUT);
    CHECK_EQ(sat->master.irl_level, 0);
    saturn_write(sat, 0x25FE00A4, 0, 4);
    saturn_write(sat, 0x25FE00A0, 0xBFFD, 4);
    CHECK_EQ(sat->master.irl_level, 0);

    /* a higher request takes the lines: the one it took them from goes
     * back under the mask, and once masked it is gone */
    saturn_write(sat, 0x25FE00A0, 0xBFF6, 4);  /* VBlank-IN and timer 0 open */
    scu_raise(sat, SCU_INT_TIMER0);
    CHECK_EQ(sat->master.irl_level, 12);
    scu_raise(sat, SCU_INT_VBLANK_IN);
    CHECK_EQ(sat->master.irl_level, 15);
    saturn_write(sat, 0x25FE00A0, 0xBFFE, 4);  /* timer 0 masked */
    scu_irq_ack(sat, &sat->master);
    CHECK_EQ(sat->master.irl_level, 0);
    saturn_write(sat, 0x25FE00A4, 0, 4);

    saturn_destroy(sat);
}

/* The modem: identification, AT commands answered OK through the serial
 * port, a call that ends in NO CARRIER, and external interrupt 12. */
static void modem_send(saturn_t *sat, const char *s)
{
    for (; *s; s++) {
        while (!(saturn_read(sat, 0x25895015, 1) & 0x20)) /* THRE */
            modem_tick(sat, 1000);
        saturn_write(sat, 0x25895001, (u8)*s, 1);
    }
}

static void modem_hear(saturn_t *sat, char *out, size_t cap, int ticks)
{
    size_t n = strlen(out);
    for (int t = 0; t < ticks; t++) {
        modem_tick(sat, 1000);
        while ((saturn_read(sat, 0x25895015, 1) & 1) && n + 1 < cap)
            out[n++] = (char)saturn_read(sat, 0x25895001, 1);
    }
    out[n] = 0;
}

static void test_modem(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    char out[256] = "";

    CHECK_EQ(modem_owns(sat, 0x05885029), false);   /* not in the slot */
    saturn_set_cart(sat, SAT_CART_MODEM);
    modem_reset(sat);
    CHECK_EQ(saturn_read(sat, 0x25885029, 1), 0x11);
    CHECK_EQ(saturn_read(sat, 0x25895019, 1) & 0x80, 0); /* no carrier */

    saturn_write(sat, 0x25FE00A0, 0x3FFF, 4);       /* A-bus open */
    saturn_write(sat, 0x25FE00A8, 1, 4);            /* AIACK */
    saturn_write(sat, 0x25895009, 0x87, 1);         /* FIFOs on */
    saturn_write(sat, 0x25895005, 0x01, 1);         /* receive interrupt */
    modem_send(sat, "AT\r\n");
    modem_tick(sat, 200000);
    CHECK_EQ(saturn_read(sat, 0x25895009, 1) & 0x0F, 0x04);
    CHECK_EQ((sat->scu.ist >> 28) & 1, 1);
    CHECK_EQ(sat->master.irl_level, 1);
    modem_hear(sat, out, sizeof out, 400);
    CHECK_STR(out, "AT\r\r\nOK\r\n\n");

    out[0] = 0;
    modem_send(sat, "ATE0DT123\r\n");
    modem_hear(sat, out, sizeof out, 60000);        /* two seconds */
    CHECK_STR(out, "ATE0DT123\r");                  /* E0 from the CR on */
    modem_hear(sat, out, sizeof out, 40000);
    CHECK_STR(out, "ATE0DT123\r\r\nNO CARRIER\r\n");

    saturn_destroy(sat);
}

/* SCU timer 1: T1S dots (four CPU cycles each) after HBlank-IN; with MD
 * set only on the line timer 0 matched (Emit counts its waits with it) */
static void test_scu_timer1(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    vdp2_t *v = &sat->vdp2;
    int hb = v->cycles_per_line * 3 / 4;

    saturn_write(sat, 0x25FE0094, 10, 4);     /* T1S */
    saturn_write(sat, 0x25FE0090, 5, 4);      /* T0C: line 5 */
    saturn_write(sat, 0x25FE0098, 0x001, 4);  /* enabled, every line */
    v->line = 2; v->line_cycles = 0; v->hblank = false;
    sat->scu.ist = 0;
    vdp2_tick(sat, hb);                        /* HBlank-IN */
    CHECK_EQ(sat->scu.ist & 0x10, 0);
    vdp2_tick(sat, 39);
    CHECK_EQ(sat->scu.ist & 0x10, 0);
    vdp2_tick(sat, 1);                         /* 10 dots */
    CHECK_EQ(sat->scu.ist & 0x10, 0x10);

    /* MD: line 2 is not timer 0's line, line 5 is */
    saturn_write(sat, 0x25FE0098, 0x101, 4);
    sat->scu.ist = 0;
    vdp2_tick(sat, v->cycles_per_line);        /* through line 3's HBlank-IN and on */
    CHECK_EQ(sat->scu.ist & 0x10, 0);
    sat->scu.t0_count = 4;                     /* the next HBlank-IN is the 5th */
    v->line_cycles = 0; v->hblank = false; sat->scu.t1_left = 0;
    vdp2_tick(sat, hb);
    vdp2_tick(sat, 40);
    CHECK_EQ(sat->scu.ist & 0x18, 0x18);       /* timer 0 and timer 1 */

    /* VBlank-OUT comes as the last line starts; timer 0 counts the
     * HBlank-INs of the displayed lines: T0C 0 fires as line 0 starts,
     * T0C 1 at its HBlank-IN */
    saturn_write(sat, 0x25FE0098, 0x001, 4);
    saturn_write(sat, 0x25FE0090, 0, 4);
    v->line = 261; v->line_cycles = 0; v->hblank = true; v->vblank = true;
    sat->scu.ist = 0;
    vdp2_tick(sat, v->cycles_per_line);        /* onto line 262 */
    CHECK_EQ(v->line, 262);
    CHECK_EQ(v->vblank, false);
    CHECK_EQ(sat->scu.ist & 0x0A, 0x02);       /* VBlank-OUT */
    sat->scu.ist = 0;
    vdp2_tick(sat, v->cycles_per_line);        /* onto line 0 */
    CHECK_EQ(v->line, 0);
    CHECK_EQ(sat->scu.ist & 0x0A, 0x08);       /* timer 0 */
    saturn_write(sat, 0x25FE0090, 1, 4);
    sat->scu.ist = 0;
    vdp2_tick(sat, hb);
    CHECK_EQ(sat->scu.ist & 0x08, 0x08);       /* the first HBlank-IN after it */

    /* the slave's blank interrupts are levels: IRL 2 through HBlank, gone
     * when the line ends, and accepting it does not drop it */
    v->line = 10; v->line_cycles = 0; v->hblank = false; v->vblank = false;
    vdp2_tick(sat, hb);
    CHECK_EQ(sat->slave.irl_level, 2);
    scu_irq_ack(sat, &sat->slave);
    CHECK_EQ(sat->slave.irl_level, 2);
    vdp2_tick(sat, v->cycles_per_line - hb);
    CHECK_EQ(sat->slave.irl_level, 0);

    /* disabled: nothing */
    saturn_write(sat, 0x25FE0098, 0, 4);
    v->line = 5; v->line_cycles = 0; v->hblank = false;
    sat->scu.ist = 0;
    vdp2_tick(sat, hb + 40);
    CHECK_EQ(sat->scu.ist & 0x18, 0);

    saturn_destroy(sat);
}

static void test_scu_and_timing(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    /* a signal from the slave to the master lets the slave run on a little,
     * one from the master does not */
    sat->slave_running = true;
    saturn_write(sat, 0x01800000, 0, 2);
    CHECK_EQ(sat->slave_lead, SAT_SIGNAL_LEAD);
    sat->slave_lead = 0;
    sat->slave_running = false;
    saturn_write(sat, 0x01800000, 0, 2);
    CHECK_EQ(sat->slave_lead, 0);

    CHECK_EQ(saturn_read(sat, 0x05FE00A0, 4), 0xBFFF);
    CHECK_EQ(saturn_read(sat, 0x05FE00C8, 4), 4);

    /* line and frame counters */
    spin(sat, 1708 * 10 + 20);
    CHECK_EQ(sat->vdp2.line, 10);
    CHECK_EQ(saturn_read(sat, 0x05F8000A, 2), 20);       /* the line in bits 9 to 1 */
    saturn_write(sat, 0x05F80000, 0x0004, 2);              /* exclusive monitor: all ten bits */
    CHECK_EQ(saturn_read(sat, 0x05F8000A, 2), 10);
    saturn_write(sat, 0x05F80000, 0x0000, 2);
    /* double density interlace: the line moved up, bit 0 set in the even field */
    saturn_write(sat, 0x05F80000, 0x00C0, 2);
    sat->vdp2.odd = false;
    CHECK_EQ(saturn_read(sat, 0x05F8000A, 2), 21);
    sat->vdp2.odd = true;
    CHECK_EQ(saturn_read(sat, 0x05F8000A, 2), 20);
    saturn_write(sat, 0x05F80000, 0x0000, 2);
    CHECK_EQ(saturn_read(sat, 0x05F80004, 2) & 8, 8); /* display off reads as VBLANK */
    saturn_write(sat, 0x05F80000, 0x8000, 2);
    CHECK_EQ(saturn_read(sat, 0x05F80004, 2) & 8, 0);

    /* VBLANK IN reaches the master once unmasked */
    be_write(&sat->bios[0x40 * 4], 0x00000400, 4);
    be_write(&sat->bios[0x400], HALT, 2);
    be_write(&sat->bios[0x402], NOP, 2);
    sat->master.sr = 0;
    spin(sat, 1708 * 220);
    CHECK_EQ(sat->scu.ist & 1, 1);        /* latched while masked */
    CHECK_EQ(sat->master.pc, 0x200);
    CHECK_EQ(saturn_read(sat, 0x05F80004, 2) & 8, 8);
    saturn_write(sat, 0x05FE00A0, 0xBFFE, 4);
    spin(sat, 40);
    CHECK_EQ(sat->master.pc, 0x400);
    CHECK_EQ((sat->master.sr >> 4) & 0xF, 15);
    CHECK_EQ(sat->scu.ist & 1, 0);        /* acknowledged */

    spin(sat, 1708 * 40);
    CHECK_EQ(sat->vdp2.frame, 1);
    CHECK_EQ(sat->vdp2.line, 7);

    /* direct DMA, work RAM to work RAM */
    for (u32 i = 0; i < 16; i++)
        saturn_write(sat, 0x06001000 + i, 0xA0 + i, 1);
    saturn_write(sat, 0x05FE0000, 0x06001000, 4); /* D0R */
    saturn_write(sat, 0x05FE0004, 0x06003000, 4); /* D0W */
    saturn_write(sat, 0x05FE0008, 16, 4);         /* D0C */
    saturn_write(sat, 0x05FE000C, 0x101, 4);      /* D0AD */
    saturn_write(sat, 0x05FE0014, 7, 4);          /* D0MD: direct */
    saturn_write(sat, 0x05FE0010, 0x101, 4);      /* D0EN: enable + go */
    CHECK_EQ(saturn_read(sat, 0x06003000, 4), 0xA0A1A2A3);
    CHECK_EQ(saturn_read(sat, 0x0600300C, 4), 0xACADAEAF);
    CHECK_EQ(saturn_read(sat, 0x06003010, 4), 0);
    /* the data is there at once, the end interrupt comes a little later */
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA0_END), 0);
    CHECK_EQ(sat->scu.dma_end[0] > 0, 1);
    spin(sat, 64);
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA0_END), 1u << SCU_INT_DMA0_END);

    /* the boot ROM and low work RAM are on the CPU bus, out of the SCU's
     * reach: nothing is copied from or to them, and the transfer still ends */
    saturn_write(sat, 0x00200000, 0x12345678, 4);   /* low work RAM */
    saturn_write(sat, 0x05E00200, 0x0000, 2);
    saturn_write(sat, 0x05FE0000, 0x00000000, 4);   /* D0R: boot ROM */
    saturn_write(sat, 0x05FE0004, 0x05E00200, 4);
    saturn_write(sat, 0x05FE0008, 16, 4);
    saturn_write(sat, 0x05FE0010, 0x101, 4);
    CHECK_EQ(saturn_read(sat, 0x05E00200, 2), 0);
    saturn_write(sat, 0x05FE0000, 0x06001000, 4);
    saturn_write(sat, 0x05FE0004, 0x00200000, 4);   /* D0W: low work RAM */
    saturn_write(sat, 0x05FE0010, 0x101, 4);
    CHECK_EQ(saturn_read(sat, 0x00200000, 4), 0x12345678);
    spin(sat, 64);
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA0_END), 1u << SCU_INT_DMA0_END);

    /* a long one ends when its length is over: 16 KB from the A bus at
     * 10 cycles a long word */
    sat->scu.ist &= ~(1u << SCU_INT_DMA0_END);
    saturn_write(sat, 0x05FE0000, 0x02000000, 4); /* D0R: cartridge */
    saturn_write(sat, 0x05FE0004, 0x06010000, 4); /* D0W */
    saturn_write(sat, 0x05FE0008, 0x4000, 4);     /* D0C */
    saturn_write(sat, 0x05FE0010, 0x101, 4);
    CHECK_EQ(sat->scu.dma_end[0] >= 40000, 1);
    spin(sat, 20000);
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA0_END), 0);
    spin(sat, 30000);
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA0_END), 1u << SCU_INT_DMA0_END);

    /* direct DMA into VDP2 VRAM (B-bus, 16-bit steps) */
    saturn_write(sat, 0x05FE0020, 0x06001000, 4); /* D1R */
    saturn_write(sat, 0x05FE0024, 0x05E00100, 4); /* D1W */
    saturn_write(sat, 0x05FE0028, 8, 4);
    saturn_write(sat, 0x05FE002C, 0x101, 4);
    saturn_write(sat, 0x05FE0034, 7, 4);
    saturn_write(sat, 0x05FE0030, 0x101, 4);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x100], 4), 0xA0A1A2A3);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x104], 4), 0xA4A5A6A7);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x108], 4), 0);

    /* an odd source is copied from that byte on, not from the word below */
    saturn_write(sat, 0x05FE0020, 0x06001001, 4);
    saturn_write(sat, 0x05FE0024, 0x05E00180, 4);
    saturn_write(sat, 0x05FE0028, 4, 4);
    saturn_write(sat, 0x05FE0030, 0x101, 4);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x180], 4), 0xA1A2A3A4);

    /* a transfer that runs into the VDP1 registers leaves them alone */
    saturn_write(sat, 0x05D00004, 2, 2);                   /* PTMR */
    saturn_write(sat, 0x05FE0020, 0x06001000, 4);
    saturn_write(sat, 0x05FE0024, 0x05D00000, 4);
    saturn_write(sat, 0x05FE0028, 8, 4);
    saturn_write(sat, 0x05FE0030, 0x101, 4);
    CHECK_EQ(sat->vdp1.reg[2], 2);

    /* indirect DMA: a table of two blocks, the second one marked as last */
    saturn_write(sat, 0x06002000, 4, 4);                   /* size */
    saturn_write(sat, 0x06002004, 0x05E00200, 4);          /* destination */
    saturn_write(sat, 0x06002008, 0x06001000, 4);          /* source */
    saturn_write(sat, 0x0600200C, 2, 4);
    saturn_write(sat, 0x06002010, 0x05E00300, 4);
    saturn_write(sat, 0x06002014, 0x86001008, 4);
    saturn_write(sat, 0x06002018, 4, 4);                   /* past the end: not run */
    saturn_write(sat, 0x0600201C, 0x05E00400, 4);
    saturn_write(sat, 0x06002020, 0x86001000, 4);
    sat->scu.ist &= ~(1u << SCU_INT_DMA1_END);
    saturn_write(sat, 0x05FE0024, 0x06002000, 4);          /* D1W: the table */
    saturn_write(sat, 0x05FE002C, 0x101, 4);
    saturn_write(sat, 0x05FE0034, 0x01000107, 4);          /* indirect, write update */
    saturn_write(sat, 0x05FE0030, 0x101, 4);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x200], 4), 0xA0A1A2A3);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x204], 4), 0);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x300], 4), 0xA8A90000);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x400], 4), 0);
    spin(sat, 64);
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_DMA1_END), 1u << SCU_INT_DMA1_END);
    CHECK_EQ(saturn_read(sat, 0x05FE0024, 4), 0x06002018);

    /* a block larger than the level's own 4 KB count: the table size has 20 bits */
    saturn_write(sat, 0x06002030, 0x1004, 4);
    saturn_write(sat, 0x06002034, 0x05E01000, 4);
    saturn_write(sat, 0x06002038, 0x86001000, 4);
    saturn_write(sat, 0x05FE0024, 0x06002030, 4);
    saturn_write(sat, 0x05FE0034, 0x01000007, 4);
    saturn_write(sat, 0x05FE0030, 0x101, 4);
    CHECK_EQ(be_read(&sat->vdp2_vram[0x2000], 4), be_read(&sat->wram_hi[0x2000], 4));

    saturn_destroy(sat);
}

static void test_vdp2_render(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    u32 *fb = sat->vdp2.fb;

    /* display off renders black */
    fb[0] = 0x123456;
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0);

    /* back screen colour, table at VRAM 0x2000 */
    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* TVMD: display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* BKTAL */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x0000F8);
    CHECK_EQ(sat->vdp2.fb_w, 320);

    /* NBG0 as a 256 colour bitmap */
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* CHCTLA: bitmap, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots from VRAM A0 */
    saturn_write(sat, 0x05F80020, 0x0001, 2);     /* BGON */
    saturn_write(sat, 0x05F800F8, 0x0001, 2);     /* PRINA */
    saturn_write(sat, 0x05F80078, 0x0001, 2);     /* zoom x = 1.0 */
    saturn_write(sat, 0x05F8007C, 0x0001, 2);     /* zoom y = 1.0 */
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* CRAM 1: red */
    saturn_write(sat, 0x05E00000, 0x01, 1);       /* pixel (0,0) */
    saturn_write(sat, 0x05E00200 + 5, 0x01, 1);   /* pixel (5,1) */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);
    CHECK_EQ(fb[1], 0x0000F8);                    /* dot 0 is transparent */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], 0xF80000);
    saturn_write(sat, 0x05F80070, 0x0005, 2);     /* scroll x = 5 */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 0], 0xF80000);
    saturn_write(sat, 0x05F80070, 0, 2);

    /* vertical cell scroll: each column reads one table entry per slot
     * the cycle pattern of the table's bank gives the screen, and the
     * screen keeps the last; two NBG0 slots step over two entries a
     * column and take the second (Rockman X3's movie) */
    saturn_write(sat, 0x05F8009A, 0x0001, 2);     /* SCRCTL: NBG0 cell scroll */
    saturn_write(sat, 0x05F8009E, 0x2000, 2);     /* table at VRAM 0x4000 */
    saturn_write(sat, 0x05E04004, 0x0001, 2);     /* second entry: 1.0 */
    saturn_write(sat, 0x05F80012, 0xCFFF, 2);     /* CYCA0U: one NBG0 table slot */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);                    /* first entry, 0: row 0 */
    saturn_write(sat, 0x05F80012, 0xCCFF, 2);     /* two slots */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x0000F8);                    /* second entry, 1: row 1 */
    CHECK_EQ(fb[5], 0xF80000);
    saturn_write(sat, 0x05F80012, 0, 2);
    saturn_write(sat, 0x05E04004, 0, 2);
    saturn_write(sat, 0x05F8009A, 0, 2);

    /* the bitmap moved to VRAM B0, where NBG0 has no slot: it reads zero
     * (Aquazone shows a bitmap over all of VRAM with slots only in A0) */
    saturn_write(sat, 0x05F8003C, 0x0002, 2);     /* MPOFN: bitmap at 0x40000 */
    saturn_write(sat, 0x05E40000, 0x01, 1);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x0000F8);
    saturn_write(sat, 0x05F80018, 0x4444, 2);     /* CYCB0L: NBG0 dots */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);
    saturn_write(sat, 0x05F80018, 0, 2);
    saturn_write(sat, 0x05F8003C, 0, 2);

    /* colour offset A on NBG0: subtract from red */
    saturn_write(sat, 0x05F80110, 0x0001, 2);     /* CLOFEN */
    saturn_write(sat, 0x05F80114, 0x0180, 2);     /* COAR = -128 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x780000);
    saturn_write(sat, 0x05F80110, 0, 2);

    /* NBG2 cells: 16 colours, two word pattern names, on top of NBG0 */
    saturn_write(sat, 0x05F80020, 0x0005, 2);     /* BGON: NBG0 + NBG2 */
    saturn_write(sat, 0x05F800FA, 0x0002, 2);     /* PRINB: NBG2 priority 2 */
    saturn_write(sat, 0x05F80048, 0x0202, 2);     /* MPABN2: map 2 = 0x8000 */
    saturn_write(sat, 0x05F8004A, 0x0202, 2);
    saturn_write(sat, 0x05E08000, 0x00010010, 4); /* cell 0: palette 1, char 0x10 */
    saturn_write(sat, 0x05E08004, 0x40010010, 4); /* cell 1: same, x flipped */
    saturn_write(sat, 0x05E00200, 0x20, 1);       /* char 0x10: dot (0,0) = 2 */
    saturn_write(sat, 0x05F00024, 0x03E0, 2);     /* CRAM 0x12: green */
    vdp2_render_line(sat, 0);                     /* no cycle slot for NBG2 yet */
    CHECK_EQ(fb[0], 0xF80000);                    /* its reads give 0: transparent */
    saturn_write(sat, 0x05F80010, 0x24EE, 2);     /* CYCA0L: NBG2 pattern names, NBG0 dots */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);                    /* still no character read */
    saturn_write(sat, 0x05F80010, 0x264E, 2);     /* and its characters, A1 follows A0 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x00F800);                    /* NBG2 wins over NBG0 */
    CHECK_EQ(fb[1], 0x0000F8);
    CHECK_EQ(fb[15], 0x00F800);                   /* flipped copy */
    saturn_write(sat, 0x05F8000E, 0x0100, 2);     /* RAMCTL: VRAM A divided */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x00F800);                    /* both reads are in A0 */
    saturn_write(sat, 0x05F80010, 0xE4EE, 2);     /* NBG2 slots move to A1 */
    saturn_write(sat, 0x05F80014, 0x26EE, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);                    /* A0 can no longer be read */
    saturn_write(sat, 0x05F8000E, 0x0000, 2);
    saturn_write(sat, 0x05F80010, 0x264E, 2);
    saturn_write(sat, 0x05F80014, 0x0000, 2);
    saturn_write(sat, 0x05F800FA, 0x0000, 2);     /* priority 0 hides the layer */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF80000);

    saturn_destroy(sat);
}

static void vdp1_cmd(saturn_t *sat, int n, u16 ctrl, u16 pmod, u16 colr, u16 srca, u16 size,
                     const s16 xy[8])
{
    u32 a = 0x05C00000 + (u32)n * 0x20;
    saturn_write(sat, a + 0x00, ctrl, 2);
    saturn_write(sat, a + 0x04, pmod, 2);
    saturn_write(sat, a + 0x06, colr, 2);
    saturn_write(sat, a + 0x08, srca, 2);
    saturn_write(sat, a + 0x0A, size, 2);
    for (int i = 0; i < 8; i++)
        saturn_write(sat, a + 0x0C + (u32)i * 2, (u16)xy[i], 2);
}

static u32 vdp1_px(saturn_t *sat, int x, int y)
{
    return saturn_read(sat, 0x05C80000 + (u32)(y * 512 + x) * 2, 2);
}

static void test_vdp1(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8]  = { 0, 0, 0, 0, 319, 223, 0, 0 };
    static const s16 local[8] = { 10, 20, 0, 0, 0, 0, 0, 0 };
    static const s16 quad[8]  = { 0, 0, 3, 0, 3, 3, 0, 3 };
    static const s16 spr[8]   = { 8, 0, 0, 0, 0, 0, 0, 0 };
    static const s16 spr2[8]  = { 8, 2, 0, 0, 0, 0, 0, 0 };
    static const s16 scl[8]   = { 40, 0, 0, 0, 55, 1, 0, 0 };
    static const s16 pal[8]   = { 0, 8, 0, 0, 0, 0, 0, 0 };
    static const s16 out[8]   = { 400, 0, 403, 0, 403, 3, 400, 3 };

    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);                  /* system clip */
    vdp1_cmd(sat, 1, 0x000A, 0, 0, 0, 0, local);                 /* local coordinates */
    vdp1_cmd(sat, 2, 0x0004, 0x00C0, 0x801F, 0, 0, quad);        /* red polygon */
    vdp1_cmd(sat, 3, 0x0000, 0x00A8, 0, 0x200, 0x0101, spr);     /* RGB sprite 8x1 */
    vdp1_cmd(sat, 4, 0x0010, 0x00A8, 0, 0x200, 0x0101, spr2);    /* same, x flipped */
    vdp1_cmd(sat, 5, 0x0001, 0x00A8, 0, 0x200, 0x0101, scl);     /* scaled 2x */
    vdp1_cmd(sat, 6, 0x0000, 0x0080, 0x0010, 0x210, 0x0101, pal);/* 16 colour bank sprite */
    vdp1_cmd(sat, 7, 0x0004, 0x00C0, 0x801F, 0, 0, out);         /* outside the clip */
    saturn_write(sat, 0x05C00000 + 8 * 0x20, 0x8000, 2);         /* end */

    saturn_write(sat, 0x05C01000, 0x83E0, 2);  /* texel 0: green */
    saturn_write(sat, 0x05C01002, 0x0000, 2);  /* texel 1: transparent */
    saturn_write(sat, 0x05C01004, 0xFC00, 2);  /* texel 2: blue */
    saturn_write(sat, 0x05C01080, 0x20, 1);    /* 4-bit texels: 2, 0 */

    saturn_write(sat, 0x05D00004, 1, 2);       /* PTMR: draw now */

    draw_done(sat);

    CHECK_EQ(vdp1_px(sat, 10, 20), 0x801F);
    CHECK_EQ(vdp1_px(sat, 13, 23), 0x801F);
    CHECK_EQ(vdp1_px(sat, 11, 22), 0x801F);
    CHECK_EQ(vdp1_px(sat, 14, 20), 0);
    CHECK_EQ(vdp1_px(sat, 10, 24), 0);
    CHECK_EQ(vdp1_px(sat, 18, 20), 0x83E0);
    CHECK_EQ(vdp1_px(sat, 19, 20), 0);
    CHECK_EQ(vdp1_px(sat, 20, 20), 0xFC00);
    CHECK_EQ(vdp1_px(sat, 25, 22), 0x83E0);    /* flipped */
    CHECK_EQ(vdp1_px(sat, 23, 22), 0xFC00);
    CHECK_EQ(vdp1_px(sat, 50, 20), 0x83E0);    /* scaled: each texel twice */
    CHECK_EQ(vdp1_px(sat, 51, 21), 0x83E0);
    CHECK_EQ(vdp1_px(sat, 52, 20), 0);
    CHECK_EQ(vdp1_px(sat, 54, 20), 0xFC00);
    CHECK_EQ(vdp1_px(sat, 10, 28), 0x0012);    /* colour bank 0x0010 + dot 2 */
    CHECK_EQ(vdp1_px(sat, 11, 28), 0);
    CHECK_EQ(vdp1_px(sat, 410, 20), 0);        /* clipped away */
    CHECK_EQ(saturn_read(sat, 0x05D00010, 2) & 2, 2);  /* EDSR: drawing ended */
    CHECK_EQ(saturn_read(sat, 0x05D00014, 2), 0x100 / 8); /* COPR: at the end command */
    CHECK_EQ(sat->scu.ist & (1u << SCU_INT_SPRITE_END), 1u << SCU_INT_SPRITE_END);
    CHECK_EQ(sat->vdp1.commands, 6);
    sat->vdp1.copr = 0x21;                             /* an end 8 bytes into a slot */
    CHECK_EQ(saturn_read(sat, 0x05D00014, 2), 0x20);   /* COPR: low two bits read 0 */
    sat->vdp1.copr = 0x100 / 8;

    /* frame change: what was drawn goes on screen, the other buffer is erased */
    saturn_write(sat, 0x05D00006, 0x0000, 2);  /* EWDR */
    saturn_write(sat, 0x05D00008, 0x0000, 2);  /* EWLR */
    saturn_write(sat, 0x05D0000A, 0x50DF, 2);  /* EWRR: 320 x 224 */
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(vdp1_px(sat, 10, 20), 0);         /* CPU now sees the new back buffer */
    CHECK_EQ(saturn_read(sat, 0x05D00010, 2), 3); /* BEF set, CEF kept until a list starts */

    /* VDP2 shows the front buffer as the sprite layer */
    saturn_write(sat, 0x05F80000, 0x8000, 2);  /* display on */
    saturn_write(sat, 0x05F800E0, 0x0020, 2);  /* SPCTL: type 0, RGB allowed */
    saturn_write(sat, 0x05F800F0, 0x0003, 2);  /* PRISA: priority 3 */
    saturn_write(sat, 0x05F00024, 0x03E0, 2);  /* CRAM 0x12: green */
    vdp2_render_line(sat, 20);
    CHECK_EQ(sat->vdp2.fb[20 * VDP2_MAX_W + 10], 0xF80000);
    CHECK_EQ(sat->vdp2.fb[20 * VDP2_MAX_W + 14], 0);
    CHECK_EQ(sat->vdp2.fb[20 * VDP2_MAX_W + 20], 0x0000F8);
    vdp2_render_line(sat, 28);
    CHECK_EQ(sat->vdp2.fb[28 * VDP2_MAX_W + 10], 0x00F800); /* palette pixel */
    saturn_write(sat, 0x05F800F0, 0x0000, 2);  /* priority 0 hides sprites */
    vdp2_render_line(sat, 20);
    CHECK_EQ(sat->vdp2.fb[20 * VDP2_MAX_W + 10], 0);

    /* drawing at frame change (PTMR = 2) */
    saturn_write(sat, 0x05D00004, 2, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(vdp1_px(sat, 10, 20), 0x801F);

    saturn_destroy(sat);
}

/* Line scroll, vertical cell scroll and rectangular windows on NBG0. */
static void vram32(saturn_t *sat, u32 addr, u32 v)
{
    saturn_write(sat, 0x05E00000 + addr, v >> 16, 2);
    saturn_write(sat, 0x05E00000 + addr + 2, v & 0xFFFF, 2);
}

/* RBG0: a bitmap seen through rotation parameters, a coefficient table,
 * and the switch to parameter B by the coefficient's top bit. */
/* Double density interlace: a table with a word per line holds the
 * lines of both fields together (ST-058, 7.2), so the back screen of
 * field line n is entry 2n + field. */
static void test_vdp2_dense_back(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    u32 *fb = sat->vdp2.fb;

    saturn_write(sat, 0x05F80000, 0x80C0, 2);     /* TVMD: on, double density */
    saturn_write(sat, 0x05F800AC, 0x8000, 2);     /* BKTAU: a colour per line */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* BKTAL: VRAM 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* entry 0: blue */
    saturn_write(sat, 0x05E02002, 0x001F, 2);     /* entry 1: red */
    saturn_write(sat, 0x05E02004, 0x03E0, 2);     /* entry 2: green */
    sat->vdp2.odd = false;
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x0000F8);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[2 * VDP2_MAX_W], 0x00F800);
    sat->vdp2.odd = true;
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[VDP2_MAX_W], 0xF80000);
    saturn_destroy(sat);
}

static void test_vdp2_rotation(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, green = 0x00F800, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on, 320 dots */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen at 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    saturn_write(sat, 0x05F80020, 0x0010, 2);     /* BGON: RBG0 */
    saturn_write(sat, 0x05F800FC, 0x0001, 2);     /* PRIR */
    saturn_write(sat, 0x05F8002A, 0x1200, 2);     /* CHCTLB: bitmap 512x256, 256 colours */
    saturn_write(sat, 0x05F8003E, 0x0011, 2);     /* MPOFR: bitmap at 0x20000 for A and B */
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05F00004, 0x03E0, 2);     /* colour 2: green */
    saturn_write(sat, 0x05E20000 + 3 * 512 + 12, 0x01, 1);  /* dot (12,3) red */
    saturn_write(sat, 0x05E20000 + 1 * 512 + 12, 0x02, 1);  /* dot (12,1) green */
    saturn_write(sat, 0x05E20000 + 2 * 512 + 12, 0x01, 1);  /* dot (12,2) red */

    /* parameter A at 0x40000: plain mapping moved 10 dots, X = H + 10, Y = V */
    saturn_write(sat, 0x05F800BC, 0x0002, 2);     /* RPTAU */
    saturn_write(sat, 0x05F800BE, 0x0000, 2);     /* RPTAL */
    vram32(sat, 0x40010, 0x00010000);             /* dYst = 1 */
    vram32(sat, 0x40014, 0x00010000);             /* dX = 1 */
    vram32(sat, 0x4001C, 0x00010000);             /* A = 1 */
    vram32(sat, 0x4002C, 0x00010000);             /* E = 1 */
    vram32(sat, 0x40044, 0x000A0000);             /* Mx = 10 */
    vram32(sat, 0x4004C, 0x00010000);             /* kx = 1 */
    vram32(sat, 0x40050, 0x00010000);             /* ky = 1 */
    /* parameter B, 0x80 further on: X = H, Y = V */
    vram32(sat, 0x40090, 0x00010000);
    vram32(sat, 0x40094, 0x00010000);
    vram32(sat, 0x4009C, 0x00010000);
    vram32(sat, 0x400AC, 0x00010000);
    vram32(sat, 0x400CC, 0x00010000);
    vram32(sat, 0x400D0, 0x00010000);

    vdp2_render_line(sat, 0);
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 2], red);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 3], blue);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[1 * VDP2_MAX_W + 2], green);

    /* Xst is read on the first line only, unless RPRCTL asks again */
    vram32(sat, 0x40000, 0x00020000);             /* Xst = 2 */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 2], red);
    saturn_write(sat, 0x05F800B2, 0x0001, 2);     /* RPRCTL: read Xst of A */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 0], red);
    vdp2_render_line(sat, 3);                     /* the bit cleared, the value stays */
    CHECK_EQ(fb[3 * VDP2_MAX_W + 0], red);
    vram32(sat, 0x40000, 0);
    vdp2_render_line(sat, 0);

    /* coefficients for A, two words, kx and ky, at 0x40000 + KA * 4, one
     * entry per line from 0x100 on: line 2 transparent, line 3 at 0.5 */
    saturn_write(sat, 0x05F800B4, 0x0001, 2);     /* KTCTL */
    saturn_write(sat, 0x05F800B6, 0x0001, 2);     /* KTAOF: 0x40000 */
    vram32(sat, 0x40054, 0x01000000);             /* KAst = 0x100 */
    vram32(sat, 0x40058, 0x00010000);             /* dKAst = 1 */
    vram32(sat, 0x40408, 0x80000000);
    vram32(sat, 0x4040C, 0x00008000);
    vdp2_render_line(sat, 0);                     /* a new frame reads KAst */
    vdp2_render_line(sat, 2);
    CHECK_EQ(fb[2 * VDP2_MAX_W + 2], blue);
    CHECK_EQ(fb[2 * VDP2_MAX_W + 12], blue);
    vdp2_render_line(sat, 3);                     /* X = H / 2 + 10, Y = 1 */
    CHECK_EQ(fb[3 * VDP2_MAX_W + 4], green);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 2], blue);

    /* line colour from the coefficient: its bits 30-24 replace the lower
     * 7 bits of the line colour screen's colour (0x080 here, blue) */
    saturn_write(sat, 0x05F800A8, 0x0000, 2);     /* LCTA: one colour, at 0x3000 */
    saturn_write(sat, 0x05F800AA, 0x1800, 2);
    saturn_write(sat, 0x05E03000, 0x0080, 2);
    saturn_write(sat, 0x05F00100, 0x7C00, 2);     /* colour 0x080: blue */
    saturn_write(sat, 0x05F00106, 0x001F, 2);     /* colour 0x083: red */
    saturn_write(sat, 0x05F800E8, 0x0010, 2);     /* LNCLEN: under RBG0 */
    saturn_write(sat, 0x05F800EC, 0x0110, 2);     /* CCCTL: RBG0, by addition */
    vram32(sat, 0x4040C, 0x03008000);             /* line colour 3 */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 4], green | blue);
    saturn_write(sat, 0x05F800B4, 0x0011, 2);     /* KTCTL: RAKLCE */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 4], green | red);
    saturn_write(sat, 0x05F800B4, 0x0001, 2);
    saturn_write(sat, 0x05F800E8, 0x0000, 2);
    saturn_write(sat, 0x05F800EC, 0x0000, 2);
    vram32(sat, 0x4040C, 0x00008000);

    /* mode 2: where A's coefficient has its top bit set, B shows */
    saturn_write(sat, 0x05F800B0, 0x0002, 2);     /* RPMD */
    vdp2_render_line(sat, 2);
    CHECK_EQ(fb[2 * VDP2_MAX_W + 12], red);
    CHECK_EQ(fb[2 * VDP2_MAX_W + 2], blue);
    vdp2_render_line(sat, 3);                     /* still A on line 3 */
    CHECK_EQ(fb[3 * VDP2_MAX_W + 4], green);

    /* screen over 2: transparent outside the bitmap */
    saturn_write(sat, 0x05F800B0, 0x0000, 2);
    saturn_write(sat, 0x05F800B4, 0x0000, 2);
    vram32(sat, 0x40044, (u32)(-12 << 16));       /* Mx = -12: X = H - 12 */
    saturn_write(sat, 0x05F80020, 0x1010, 2);     /* and dot 0 drawn */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 24], red);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 5], 0);          /* X = -7 wraps: colour 0 */
    saturn_write(sat, 0x05F8003A, 0x0800, 2);     /* PLSZ: RAOVR = 2 */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 5], blue);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 24], red);

    /* RBG1: parameter B (X = H, Y = V) with the settings of NBG0, cells of
     * 256 colours, one word pattern names; it hides the NBGs */
    saturn_write(sat, 0x05F80020, 0x0031, 2);     /* BGON: RBG0, RBG1 (and NBG0) */
    saturn_write(sat, 0x05F800F8, 0x0002, 2);     /* PRINA: RBG1 over RBG0 */
    saturn_write(sat, 0x05F80028, 0x0010, 2);     /* CHCTLA: cells, 256 colours */
    saturn_write(sat, 0x05F80030, 0x8000, 2);     /* PNCN0: one word */
    for (int i = 0; i < 8; i++)                   /* all 16 planes of B at 8 * 0x2000 */
        saturn_write(sat, 0x05F80060 + i * 2, 0x0808, 2);
    saturn_write(sat, 0x05E10000, 0x0200, 2);     /* first cell: character 0x200 */
    saturn_write(sat, 0x05E04000 + 3, 0x01, 1);   /* its dot (3,0): red */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[3], red);
    CHECK_EQ(fb[4], blue);                        /* RBG1 clear, RBG0 outside its bitmap */
    saturn_write(sat, 0x05F800F8, 0x0000, 2);     /* RBG1 priority 0: not shown */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[3], blue);

    saturn_destroy(sat);
}

/* The line colour screen inserted under NBG0: colour calculation mixes
 * NBG0 with the line's colour instead of the back screen. */
static void test_vdp2_line_colour(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen at 0x2000: blue */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* NBG0: bitmap, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800F8, 0x0001, 2);
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05F00004, 0x03E0, 2);     /* colour 2: green */
    saturn_write(sat, 0x05F00006, 0x0010, 2);     /* colour 3: half red */
    saturn_write(sat, 0x05E00000, 0x01, 1);       /* dot (0,0) red */
    saturn_write(sat, 0x05E00200, 0x01, 1);       /* dot (0,1) red */

    /* line colour table at 0x3000: line 0 green, line 1 half red */
    saturn_write(sat, 0x05F800A8, 0x8000, 2);     /* LCTAU: one per line */
    saturn_write(sat, 0x05F800AA, 0x1800, 2);     /* LCTAL: 0x3000 / 2 */
    saturn_write(sat, 0x05E03000, 0x0002, 2);
    saturn_write(sat, 0x05E03002, 0x0003, 2);
    saturn_write(sat, 0x05F800E8, 0x0001, 2);     /* LNCLEN: under NBG0 */
    saturn_write(sat, 0x05F800EC, 0x0101, 2);     /* CCCTL: NBG0, by addition */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF8F800);                    /* red + green */
    CHECK_EQ(fb[1], 0x0000F8);                    /* NBG0 clear: back screen */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W], 0xFF0000);           /* red + half red: the channel stops at its top */

    /* by ratio 16: half and half (17 parts in 32 of the line colour) */
    saturn_write(sat, 0x05F800EC, 0x0001, 2);
    saturn_write(sat, 0x05F80108, 0x0010, 2);     /* CCRNA */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], ((0xF8u * 15) >> 5) << 16 | ((0xF8u * 17) >> 5) << 8);

    /* one colour for the whole screen: the first entry */
    saturn_write(sat, 0x05F800A8, 0x0000, 2);
    saturn_write(sat, 0x05F800EC, 0x0101, 2);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W], 0xF8F800);

    /* without colour calculation the line colour does not show */
    saturn_write(sat, 0x05F800EC, 0x0000, 2);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W], 0xF80000);

    saturn_destroy(sat);
}

/* Special priority and colour calculation from the bitmap's special bits
 * or the special codes, and sprite shadows. */
static void test_vdp2_special(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, green = 0x00F800, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen at 0x2000: blue */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);
    saturn_write(sat, 0x05F80028, 0x1212, 2);     /* NBG0, NBG1: bitmaps, 256 colours */
    saturn_write(sat, 0x05F8003C, 0x0010, 2);     /* NBG1 bitmap at 0x20000 */
    saturn_write(sat, 0x05F80010, 0x4545, 2);     /* CYCA0L: NBG0 and NBG1 dots */
    saturn_write(sat, 0x05F80020, 0x0003, 2);
    saturn_write(sat, 0x05F800F8, 0x0302, 2);     /* NBG0 priority 2, NBG1 3 */
    saturn_write(sat, 0x05F80078, 0x0001, 2);     /* zoom 1 */
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F80088, 0x0001, 2);
    saturn_write(sat, 0x05F8008C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05F00004, 0x03E0, 2);     /* colour 2: green */
    saturn_write(sat, 0x05E00000, 0x01, 1);       /* NBG0 dot (0,0): red */
    saturn_write(sat, 0x05E20000, 0x02, 1);       /* NBG1 dot (0,0): green */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], green);

    /* special priority by the bitmap's bit: NBG0 goes up to 3 and wins the tie */
    saturn_write(sat, 0x05F800EA, 0x0001, 2);     /* SFPRMD: NBG0 mode 1 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], green);                       /* bit clear: still 2 */
    saturn_write(sat, 0x05F8002C, 0x0020, 2);     /* BMPNA: special priority bit */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F8002C, 0x0000, 2);

    /* by special code: code A bit 0 stands for dots 0 and 1 */
    saturn_write(sat, 0x05F800EA, 0x0002, 2);     /* SFPRMD: NBG0 mode 2 */
    saturn_write(sat, 0x05F80026, 0x0001, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F80026, 0x0002, 2);     /* dots 2 and 3 only */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], green);
    saturn_write(sat, 0x05F80024, 0x0001, 2);     /* SFSEL: NBG0 takes code B */
    saturn_write(sat, 0x05F80026, 0x0100, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F80024, 0x0000, 2);
    saturn_write(sat, 0x05F80026, 0x0000, 2);
    saturn_write(sat, 0x05F800EA, 0x0000, 2);

    /* special colour calculation by the top bit of the colour: NBG1 off,
     * NBG0 by addition with the back screen only where colour 1 has it */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800EC, 0x0101, 2);     /* CCCTL: NBG0, by addition */
    saturn_write(sat, 0x05F800EE, 0x0003, 2);     /* SFCCMD: NBG0 mode 3 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F00002, 0x801F, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red | blue);
    saturn_write(sat, 0x05F800EE, 0x0001, 2);     /* mode 1: the bitmap's bit */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F8002C, 0x0010, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red | blue);
    saturn_write(sat, 0x05F8002C, 0x0000, 2);
    saturn_write(sat, 0x05F800EE, 0x0000, 2);
    saturn_write(sat, 0x05F800EC, 0x0000, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);

    /* a normal shadow sprite (type 0, colour code 0x7FE) over NBG0 */
    u8 *sfb = sat->vdp1.fb[sat->vdp1.draw ^ 1];
    saturn_write(sat, 0x05F800F0, 0x0007, 2);     /* PRISA: register 0 at 7 */
    be_write(&sfb[0], 0x07FE, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);                         /* NBG0 does not take shadows */
    saturn_write(sat, 0x05F800E2, 0x0001, 2);     /* SDCTL: NBG0 does */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x7C0000);
    saturn_write(sat, 0x05F800F0, 0x0001, 2);     /* shadow under NBG0: nothing */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F800F0, 0x0007, 2);

    /* top bit shadow, type 2: a sprite dot shades itself, a dot with
     * only the top bit is a transparent shadow when SDCTL allows it */
    saturn_write(sat, 0x05F800E0, 0x0002, 2);
    be_write(&sfb[0], 0x8002, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x007C00);
    be_write(&sfb[0], 0x8000, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F800E2, 0x0101, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0x7C0000);
    be_write(&sfb[0], 0, 2);

    saturn_destroy(sat);
}

/* Mosaic on NBG0: blocks of dots and lines repeat their top left dot. */
static void test_vdp2_mosaic(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, green = 0x00F800, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen at 0x2000: blue */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* NBG0: bitmap 512x256, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800F8, 0x0001, 2);
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05F00004, 0x03E0, 2);     /* colour 2: green */
    saturn_write(sat, 0x05E00000, 0x01, 1);       /* (0,0) red */
    saturn_write(sat, 0x05E00001, 0x02, 1);       /* (1,0) green */
    saturn_write(sat, 0x05E00003, 0x02, 1);       /* (3,0) green */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[1], green);
    CHECK_EQ(fb[2], blue);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W], blue);

    saturn_write(sat, 0x05F80022, 0x1101, 2);     /* MZCTL: NBG0, 2 x 2 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[1], red);
    CHECK_EQ(fb[2], blue);                        /* next block: dot 2 */
    CHECK_EQ(fb[3], blue);
    vdp2_render_line(sat, 1);                     /* line 1 repeats line 0 */
    CHECK_EQ(fb[VDP2_MAX_W], red);
    CHECK_EQ(fb[VDP2_MAX_W + 1], red);
    saturn_write(sat, 0x05F80022, 0x1100, 2);     /* NBG0 not enabled */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[1], green);

    saturn_destroy(sat);
}

/* Extended colour calculation (three screens) and gradation. */
static void test_vdp2_extended_cc(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen at 0x2000: blue */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);
    saturn_write(sat, 0x05F80028, 0x1212, 2);     /* NBG0, NBG1: bitmaps, 256 colours */
    saturn_write(sat, 0x05F8003C, 0x0010, 2);     /* NBG1 bitmap at 0x20000 */
    saturn_write(sat, 0x05F80010, 0x4545, 2);     /* CYCA0L: NBG0 and NBG1 dots */
    saturn_write(sat, 0x05F80020, 0x0003, 2);
    saturn_write(sat, 0x05F800F8, 0x0203, 2);     /* NBG0 priority 3, NBG1 2 */
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F80088, 0x0001, 2);
    saturn_write(sat, 0x05F8008C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05F00004, 0x03E0, 2);     /* colour 2: green */
    saturn_write(sat, 0x05F00006, 0x7FFF, 2);     /* colour 3: white */
    saturn_write(sat, 0x05E00000, 0x01, 1);       /* NBG0 (0,0) red */
    saturn_write(sat, 0x05E20000, 0x02, 1);       /* NBG1 (0,0) green */

    /* by addition: red + green, then with NBG1's own colour calculation on
     * NBG1 is first mixed half and half with the back screen */
    saturn_write(sat, 0x05F800EC, 0x0501, 2);     /* EXCCEN, add, NBG0 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF8F800);
    saturn_write(sat, 0x05F800EC, 0x0503, 2);     /* and NBG1 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF87C7C);
    saturn_write(sat, 0x05F800EC, 0x0103, 2);     /* not extended: red + green */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xF8F800);

    /* the line colour (white) under NBG0: with LCCCEN it takes NBG1 in,
     * and the back screen too when NBG1 calculates */
    saturn_write(sat, 0x05F800AA, 0x1800, 2);     /* LCTA: one colour at 0x3000 */
    saturn_write(sat, 0x05E03000, 0x0003, 2);
    saturn_write(sat, 0x05F800E8, 0x0001, 2);     /* LNCLEN: NBG0 */
    saturn_write(sat, 0x05F800EC, 0x0501, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xFFF8F8);                    /* red + white */
    saturn_write(sat, 0x05F800EC, 0x0521, 2);     /* LCCCEN */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xFFF87C);                    /* red + (white + green) / 2 */
    saturn_write(sat, 0x05F800EC, 0x0523, 2);     /* and NBG1 */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], 0xFFBABA);                    /* red + white/2 + green/4 + blue/4 */
    saturn_write(sat, 0x05F800E8, 0x0000, 2);

    /* gradation on NBG0 alone: red, green, blue across; at dot 2 the
     * second image is red/4 + green/4 + blue/2 */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05E00001, 0x02, 1);
    saturn_write(sat, 0x05E00002, 0x03, 1);
    saturn_write(sat, 0x05F00006, 0x7C00, 2);     /* colour 3: blue */
    saturn_write(sat, 0x05F800EC, 0xA101, 2);     /* BOKEN, NBG0, add */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[2], 0x3E3EFF);
    CHECK_EQ(fb[0], 0xFF0000);                    /* red + red */
    saturn_write(sat, 0x05F800EC, 0x0101, 2);     /* no gradation: blue + back blue */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[2], 0x0000FF);
    CHECK_EQ(fb[0], red | blue);

    saturn_destroy(sat);
}

static void test_vdp2_scroll_window(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen colour at 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* NBG0: bitmap, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800F8, 0x0001, 2);
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05E00000, 0x01, 1);                 /* dot (0,0) */
    saturn_write(sat, 0x05E00000 + 1 * 512 + 5, 0x01, 1);   /* dot (5,1) */
    saturn_write(sat, 0x05E00000 + 3 * 512 + 40, 0x01, 1);  /* dot (40,3) */

    /* window 0 covers x 0..9, y 0..10; shown only inside it */
    saturn_write(sat, 0x05F800C0, 0, 2);
    saturn_write(sat, 0x05F800C2, 0, 2);
    saturn_write(sat, 0x05F800C4, 19, 2);         /* in high resolution units */
    saturn_write(sat, 0x05F800C6, 10, 2);
    saturn_write(sat, 0x05F800D0, 0x0003, 2);     /* enabled, transparent outside */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], red);
    saturn_write(sat, 0x05F800C4, 9, 2);          /* now x 0..4 */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], blue);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F800D0, 0x0002, 2);     /* transparent inside */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], blue);
    vdp2_render_line(sat, 11);                    /* below the window: untouched */
    saturn_write(sat, 0x05F800D0, 0, 2);

    /* line scroll table at 0x4000 */
    saturn_write(sat, 0x05F800A2, 0x2000, 2);
    saturn_write(sat, 0x05E04004, 5 << 16, 4);    /* line 1: X + 5 */
    saturn_write(sat, 0x05F8009A, 0x0002, 2);     /* X only */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 0], red);
    CHECK_EQ(fb[VDP2_MAX_W + 5], blue);
    saturn_write(sat, 0x05E04000, 1 << 16, 4);    /* line 0: Y = 1 */
    saturn_write(sat, 0x05F8009A, 0x0004, 2);     /* Y only */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[5], red);
    CHECK_EQ(fb[0], blue);
    /* every 2 lines: line 1 goes on from line 0's Y by the increment */
    saturn_write(sat, 0x05E04000, 0, 4);          /* line 0: Y = 0 */
    saturn_write(sat, 0x05F8009A, 0x0014, 2);     /* Y only, every 2 lines */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], red);            /* row 1 */
    CHECK_EQ(fb[VDP2_MAX_W + 0], blue);

    /* vertical cell scroll table at 0x6000: column 5 moves down 3 lines */
    saturn_write(sat, 0x05F8009E, 0x3000, 2);
    saturn_write(sat, 0x05E06000 + 5 * 4, 3 << 16, 4);
    saturn_write(sat, 0x05F8009A, 0x0001, 2);
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[40], red);
    CHECK_EQ(fb[39], blue);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F8009A, 0, 2);

    /* line window: W0's left and right edges from a table at 0x7000 */
    saturn_write(sat, 0x05F800D8, 0x8000, 2);     /* LWTA0U: on */
    saturn_write(sat, 0x05F800DA, 0x3800, 2);     /* LWTA0L: 0x7000 / 2 */
    saturn_write(sat, 0x05E07004, 8, 2);          /* line 1: 8..13, dots 4..6 */
    saturn_write(sat, 0x05E07006, 13, 2);
    saturn_write(sat, 0x05F800D0, 0x0003, 2);     /* W0, transparent outside */
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], red);
    saturn_write(sat, 0x05E07004, 0, 2);          /* line 1: dots 0..3 */
    saturn_write(sat, 0x05E07006, 7, 2);
    vdp2_render_line(sat, 1);
    CHECK_EQ(fb[VDP2_MAX_W + 5], blue);
    saturn_write(sat, 0x05F800D8, 0, 2);
    saturn_write(sat, 0x05F800D0, 0, 2);

    /* sprite window: a type 2 sprite dot with only its top bit set marks
     * dot 0 of line 0 */
    saturn_write(sat, 0x05F800E0, 0x0012, 2);     /* SPCTL: window on, type 2 */
    be_write(&sat->vdp1.fb[sat->vdp1.draw ^ 1][0], 0x8000, 2);
    saturn_write(sat, 0x05F800D0, 0x0020, 2);     /* NBG0: transparent inside */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], blue);
    saturn_write(sat, 0x05F800D0, 0x0030, 2);     /* transparent outside */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);
    saturn_write(sat, 0x05F800E0, 0x0002, 2);     /* window off: no dot is inside */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], blue);
    saturn_write(sat, 0x05F800D0, 0, 2);

    /* colour calculation window: NBG0 mixed with the back screen, except
     * inside W0 (dots 0..4 of lines 0..10) */
    saturn_write(sat, 0x05F800EC, 0x0001, 2);     /* CCCTL: NBG0 */
    saturn_write(sat, 0x05F80108, 0x0010, 2);     /* half and half */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0] != red, 1);
    saturn_write(sat, 0x05F800D6, 0x0200, 2);     /* WCTLD: W0 inside */
    vdp2_render_line(sat, 0);
    CHECK_EQ(fb[0], red);

    saturn_destroy(sat);
}


#define FB_PX(sat, which, x, y) be_read(&(sat)->vdp1.fb[which][((y) * 512 + (x)) * 2], 2)

/* Double density interlace: the scroll screens count the lines of the
 * whole picture and each field fills every other row of the output. */
static void test_vdp2_interlace(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;
    const u32 red = 0xF80000, blue = 0x0000F8;

    saturn_write(sat, 0x05F80000, 0x80C0, 2);     /* display on, double density */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen colour at 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* NBG0: bitmap, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800F8, 0x0001, 2);
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05E00000 + 3 * 512, 0x01, 1);  /* dot (0,3) */

    sat->vdp2.odd = false;
    vdp2_render_line(sat, 1);                     /* picture line 2 */
    CHECK_EQ(fb[2 * VDP2_MAX_W], blue);
    sat->vdp2.odd = true;
    vdp2_render_line(sat, 1);                     /* picture line 3 */
    CHECK_EQ(fb[3 * VDP2_MAX_W], red);
    CHECK_EQ(fb[2 * VDP2_MAX_W], blue);           /* the other field stays */

    /* single density: both fields show the same lines */
    saturn_write(sat, 0x05F80000, 0x8080, 2);
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], red);

    /* VDP1 with double interlace draws the lines of one field only */
    static const s16 clip[8] = { 0, 0, 0, 0, 319, 447, 0, 0 };
    static const s16 quad[8] = { 0, 300, 3, 300, 3, 303, 0, 303 };
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    vdp1_cmd(sat, 1, 0x0004, 0x00C0, 0x801F, 0, 0, quad);
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00004, 2, 2);          /* PTMR: draw at frame change */
    saturn_write(sat, 0x05D00002, 0x000C, 2);     /* FBCR: DIE, odd lines */
    vdp1_frame_change(sat);
    /* the change holds the VDP1 until the next HBlank-IN: nothing is read
     * from the list before that */
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.list_count, 0);
    vdp1_tick(sat, sat->vdp2.cycles_per_line - 1);
    CHECK_EQ(sat->vdp1.list_count, 0);
    draw_done(sat);
    CHECK_EQ(FB_PX(sat, sat->vdp1.draw, 1, 150), 0x801F);  /* lines 301 and 303 */
    CHECK_EQ(FB_PX(sat, sat->vdp1.draw, 1, 151), 0x801F);
    CHECK_EQ(FB_PX(sat, sat->vdp1.draw, 1, 152), 0);
    CHECK_EQ(FB_PX(sat, sat->vdp1.draw, 1, 149), 0);

    saturn_destroy(sat);
}

/* Colour calculation: a screen mixed with the one under it. */
static void test_vdp2_colour_calculation(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    const u32 *fb = sat->vdp2.fb;

    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen colour at 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    saturn_write(sat, 0x05F80028, 0x0012, 2);     /* NBG0: bitmap, 256 colours */
    saturn_write(sat, 0x05F80010, 0x4444, 2);     /* CYCA0L: NBG0 dots */
    saturn_write(sat, 0x05F80020, 0x0001, 2);
    saturn_write(sat, 0x05F800F8, 0x0001, 2);
    saturn_write(sat, 0x05F80078, 0x0001, 2);
    saturn_write(sat, 0x05F8007C, 0x0001, 2);
    saturn_write(sat, 0x05F00002, 0x001F, 2);     /* colour 1: red */
    saturn_write(sat, 0x05E00000 + 3 * 512, 0x01, 1);  /* dot (0,3) */

    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], 0xF80000);       /* off: the top screen alone */

    saturn_write(sat, 0x05F800EC, 0x0101, 2);     /* NBG0, by addition */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], 0xF800F8);
    CHECK_EQ(fb[3 * VDP2_MAX_W + 1], 0x0000F8);   /* nothing over the back screen there */

    saturn_write(sat, 0x05F800EC, 0x0001, 2);     /* NBG0, by ratio */
    saturn_write(sat, 0x05F80108, 0x000F, 2);     /* 16 parts of each in 32 */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], 0x7C007C);
    saturn_write(sat, 0x05F80108, 0x0000, 2);     /* 31 parts of the top one */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], 0xF00007);

    saturn_write(sat, 0x05F800EC, 0x0201, 2);     /* ratio taken from the screen below */
    saturn_write(sat, 0x05F8010E, 0x0F00, 2);     /* back screen: 16 parts in 32 */
    vdp2_render_line(sat, 3);
    CHECK_EQ(fb[3 * VDP2_MAX_W], 0x7C007C);

    saturn_destroy(sat);
}

/* A frame drawn on the thread is the frame drawn in line, also when the
 * program changes the picture half way down. */
static u32 frame_sum(bool threaded, u32 *top, u32 *bottom)
{
    saturn_t *sat = idle_machine();
    u32 sum = 0;
    if (!sat) { fails++; puts("FAIL: saturn_create"); return 0; }

    sat->vdp2.render = true;
    if (threaded)
        CHECK_EQ(vdp2_thread_start(sat), true);
    saturn_write(sat, 0x05F80000, 0x8000, 2);     /* display on */
    saturn_write(sat, 0x05F800AE, 0x1000, 2);     /* back screen colour at 0x2000 */
    saturn_write(sat, 0x05E02000, 0x7C00, 2);     /* blue */
    while (sat->vdp2.line != 0 || sat->vdp2.vblank)
        vdp2_tick(sat, 16);
    while (sat->vdp2.line < 100)
        vdp2_tick(sat, 16);
    saturn_write(sat, 0x05E02000, 0x03E0, 2);     /* green from line 100 on */
    while (!sat->vdp2.vblank)
        vdp2_tick(sat, 16);
    *top = sat->vdp2.out[50 * VDP2_MAX_W + 7];
    *bottom = sat->vdp2.out[150 * VDP2_MAX_W + 7];
    for (int i = 0; i < sat->vdp2.out_h * VDP2_MAX_W; i++)
        sum = sum * 31 + sat->vdp2.out[i];
    saturn_destroy(sat);
    return sum;
}

static void test_vdp2_thread(void)
{
    u32 t1, b1, t2, b2;
    u32 plain = frame_sum(false, &t1, &b1), threaded = frame_sum(true, &t2, &b2);

    CHECK_EQ(t1, 0x0000F8); CHECK_EQ(b1, 0x00F800);
    CHECK_EQ(t2, 0x0000F8); CHECK_EQ(b2, 0x00F800);
    CHECK_EQ(threaded, plain);
}

/* FLAC frames built bit by bit. */
static u8  flac_buf[64];
static int flac_bits;

static void flac_put(u32 value, int n)
{
    for (int i = n - 1; i >= 0; i--, flac_bits++)
        if ((value >> i) & 1)
            flac_buf[flac_bits >> 3] |= (u8)(0x80 >> (flac_bits & 7));
}

static void flac_header(unsigned channels)
{
    flac_put(0x7FFC, 15); flac_put(0, 1);         /* sync, fixed block size */
    flac_put(6, 4); flac_put(0, 4);               /* block size in 8 bits, rate elsewhere */
    flac_put(channels, 4); flac_put(4, 3); flac_put(0, 1);  /* 16 bit samples */
    flac_put(0, 8);                               /* frame number */
    flac_put(3, 8);                               /* 4 samples */
    flac_put(0, 8);                               /* header CRC, not checked */
}

static void test_flac(void)
{
    s16 out[16];
    size_t used = 0;

    memset(flac_buf, 0, sizeof flac_buf);
    flac_bits = 0;

    /* frame 1: two independent channels */
    flac_header(1);
    flac_put(0, 1); flac_put(1, 6); flac_put(0, 1);        /* verbatim */
    flac_put(1, 16); flac_put(0xFFFE, 16); flac_put(300, 16); flac_put(0x8000, 16);
    flac_put(0, 1); flac_put(9, 6); flac_put(0, 1);        /* fixed predictor, order 1 */
    flac_put(100, 16);                                     /* warm-up sample */
    flac_put(0, 2); flac_put(0, 4); flac_put(2, 4);        /* Rice, one partition, parameter 2 */
    flac_put(1, 1); flac_put(2, 2);                        /* +1 */
    flac_put(1, 1); flac_put(1, 2);                        /* -1 */
    flac_put(1, 3); flac_put(2, 2);                        /* +5 */
    flac_bits = (flac_bits + 7) & ~7;
    flac_put(0, 16);                                       /* frame CRC, not checked */

    /* frame 2: middle and difference, both constant */
    flac_header(10);
    flac_put(0, 1); flac_put(0, 6); flac_put(0, 1); flac_put(5, 16);
    flac_put(0, 1); flac_put(0, 6); flac_put(0, 1); flac_put(3, 17);
    flac_bits = (flac_bits + 7) & ~7;
    flac_put(0, 16);

    CHECK_EQ(flac_decode_frames(flac_buf, (size_t)flac_bits / 8, out, 8, &used), true);
    CHECK_EQ(used, (size_t)flac_bits / 8);
    CHECK_EQ(out[0], 1);      CHECK_EQ(out[1], 100);
    CHECK_EQ(out[2], -2);     CHECK_EQ(out[3], 101);
    CHECK_EQ(out[4], 300);    CHECK_EQ(out[5], 100);
    CHECK_EQ(out[6], -32768); CHECK_EQ(out[7], 105);
    CHECK_EQ(out[8], 7);      CHECK_EQ(out[9], 4);
    CHECK_EQ(out[14], 7);     CHECK_EQ(out[15], 4);

    /* a stream cut short is refused */
    CHECK_EQ(flac_decode_frames(flac_buf, 10, out, 8, &used), false);
}

/* VDP1 in high resolution: a 1024 x 256 frame buffer with one byte per
 * pixel, read by the VDP2 without doubling. */
/* A list that never ends is cut by the frame change, or, when it is drawn
 * all at once, once its time is up: what was drawn stays, and neither the
 * end flag nor the end interrupt comes. */
static void test_vdp1_budget(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 319, 223, 0, 0 };
    static const s16 full[8] = { 0, 0, 319, 0, 319, 223, 0, 223 };
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    vdp1_cmd(sat, 1, 0x1004, 0x00C0, 0x801F, 0, 0, full);  /* polygon, then jump */
    saturn_write(sat, 0x05C00000 + 0x20 + 2, 0x20 / 8, 2);  /* ...to itself */
    sat->vdp1.edsr = 0;
    saturn_write(sat, 0x05D00002, 0, 2);       /* FBCR: automatic */
    saturn_write(sat, 0x05D00004, 1, 2);       /* PTMR: draw now */
    /* until the frame changes it takes the time it takes: still drawing
     * after three frames of clocks (a list of huge polygons in Densha de
     * Go! EX needs a little over two, and its end interrupt) */
    for (int i = 0; i < sat->vdp2.cycles_per_line * 263 * 3 / 1000; i++)
        vdp1_tick(sat, 1000);
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(vdp1_px(sat, 160, 100), 0x801F);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    vdp1_frame_change(sat);                     /* the change drops it */
    CHECK_EQ(sat->vdp1.busy, 0);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    /* started by a change it takes its time too, and the next change
     * drops it */
    saturn_write(sat, 0x05D00004, 2, 2);       /* PTMR: at the change */
    vdp1_frame_change(sat);
    vdp1_tick(sat, sat->vdp2.cycles_per_line); /* a line in */
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    saturn_write(sat, 0x05D00004, 0, 2);       /* PTMR: idle */

    /* the same polygon once, then the end: finished */
    saturn_write(sat, 0x05C00000 + 0x20, 0x0004, 2);
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00004, 1, 2);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);

    /* drawing takes time: a list still looping back when it starts is
     * ended by the CPU while the polygon is being drawn, and finishes */
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x1000, 2);      /* jump... */
    saturn_write(sat, 0x05C00000 + 2 * 0x20 + 2, 0, 2);       /* ...to the top */
    saturn_write(sat, 0x05D00004, 1, 2);
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);                          /* CEF cleared at the start */
    vdp1_tick(sat, 1000);
    CHECK_EQ(sat->vdp1.busy, 1);                              /* the polygon is 320 x 224 */
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);      /* now the end */
    draw_done(sat);
    CHECK_EQ(sat->vdp1.busy, 0);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);
    CHECK_EQ(sat->vdp1.copr, 0x40 / 8);                       /* the end command */

    /* the link counts in 8 byte steps: a jump to link 1 reads the table
     * at 0x08, not at the top of the list, which would loop for ever */
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x1000, 2);      /* jump... */
    saturn_write(sat, 0x05C00000 + 2 * 0x20 + 2, 1, 2);       /* ...to 0x08 */
    saturn_write(sat, 0x05C00000 + 0x08, 0x8000, 2);          /* an end there */
    saturn_write(sat, 0x05D00004, 1, 2);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);
    CHECK_EQ(sat->vdp1.list_count, 3);                        /* clip, polygon, jump */

    /* an automatic change starts the list, drawn as time goes by: right
     * after the change the end flag reads clear, until the list ends */
    saturn_write(sat, 0x05D00002, 0, 2);                      /* FBCR: automatic */
    saturn_write(sat, 0x05D00004, 2, 2);                      /* PTMR: at the change */
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    CHECK_EQ(sat->vdp1.edsr & 1, 1);                          /* BEF: the list before ended */
    draw_done(sat);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);

    /* a manual change asked for during the display waits for the next
     * change point; until then the end flag of the list before stays */
    int last = (sat->vdp2.pal ? 313 : 263) - 1;
    sat->vdp2.line = 10;
    sat->vdp2.vblank = sat->vdp2.hblank = false;
    int before = sat->vdp1.draw;
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: change */
    CHECK_EQ(sat->vdp1.draw, before);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);
    saturn_write(sat, 0x05D00004, 1, 2);                      /* PTMR: draw now */
    CHECK_EQ(sat->vdp1.draw, before);                         /* not in the display */
    draw_done(sat);
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.draw, before ^ 1);
    CHECK_EQ(sat->vdp1.manual_change, 0);
    vdp1_frame_change(sat);                                   /* asked once, made once */
    CHECK_EQ(sat->vdp1.draw, before ^ 1);

    /* a list asked for between VBlank-OUT and the change point while a
     * change waits goes into the frame the change hands over, so the
     * change is made first (Alone in the Dark 2) */
    saturn_write(sat, 0x05D00004, 0, 2);                      /* PTMR: idle */
    sat->vdp2.line = last;
    before = sat->vdp1.draw;
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: change */
    CHECK_EQ(sat->vdp1.draw, before);
    saturn_write(sat, 0x05D00004, 1, 2);                      /* PTMR: draw now */
    CHECK_EQ(sat->vdp1.draw, before ^ 1);
    CHECK_EQ(sat->vdp1.manual_change, 0);
    CHECK_EQ(sat->vdp1.busy, 1);
    draw_done(sat);
    vdp1_frame_change(sat);                                   /* nothing left */
    CHECK_EQ(sat->vdp1.draw, before ^ 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);

    /* an erase asked for in one frame and a change in the next: the
     * buffer shown until the change is the one erased, not the one the
     * change puts on screen (Shin Megami Tensei Devil Summoner Akuma
     * Zensho did this, and its pictures were wiped as they came up) */
    sat->vdp2.line = 10;
    saturn_write(sat, 0x05D00004, 0, 2);                      /* PTMR: idle */
    saturn_write(sat, 0x05D00006, 0, 2);                      /* EWDR */
    saturn_write(sat, 0x05D00008, 0, 2);                      /* EWLR: 0,0 */
    saturn_write(sat, 0x05D0000A, 0x28DF, 2);                 /* EWRR: 160,223 */
    memset(sat->vdp1.fb, 0x55, sizeof sat->vdp1.fb);
    saturn_write(sat, 0x05D00002, 2, 2);                      /* FBCR: erase */
    vdp1_frame_change(sat);
    int shown = sat->vdp1.draw ^ 1;
    CHECK_EQ(sat->vdp1.fb[shown][0], 0x55);
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: change */
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.draw, shown);
    CHECK_EQ(sat->vdp1.fb[shown][0], 0);
    CHECK_EQ(sat->vdp1.fb[shown ^ 1][0], 0x55);

    /* VBE set when VBlank-OUT comes: the blanking erases the buffer shown,
     * even if the VBlank-OUT handler clears VBE before the change (Wipeout
     * XL); set again only in the handler, it erases too (Thunderstrike 2) */
    for (int late = 0; late < 2; late++) {
        memset(sat->vdp1.fb, 0x55, sizeof sat->vdp1.fb);
        saturn_write(sat, 0x05D00000, late ? 0 : 8, 2);       /* TVMR: VBE */
        saturn_write(sat, 0x05D00002, 3, 2);                  /* FBCR: change */
        vdp1_vblank_out(sat);
        saturn_write(sat, 0x05D00000, late ? 8 : 0, 2);
        shown = sat->vdp1.draw ^ 1;
        vdp1_frame_change(sat);
        CHECK_EQ(sat->vdp1.fb[shown][0], 0);
        CHECK_EQ(sat->vdp1.fb[shown ^ 1][0], 0x55);
        saturn_write(sat, 0x05D00000, 0, 2);
        vdp1_frame_change(sat);                               /* nothing left to erase */
        CHECK_EQ(sat->vdp1.fb[shown ^ 1][0], 0x55);
    }

    /* an inverted area erases the one dot at its start */
    memset(sat->vdp1.fb, 0x55, sizeof sat->vdp1.fb);
    saturn_write(sat, 0x05D00008, 0x1005, 2);                 /* EWLR: 64,5 */
    saturn_write(sat, 0x05D0000A, 0x1004, 2);                 /* EWRR: 64,4 */
    saturn_write(sat, 0x05D00002, 2, 2);                      /* FBCR: erase */
    vdp1_frame_change(sat);
    shown = sat->vdp1.draw ^ 1;
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.fb[shown][(5 * 512 + 64) * 2], 0);
    CHECK_EQ(sat->vdp1.fb[shown][(5 * 512 + 65) * 2], 0x55);
    saturn_write(sat, 0x05D00008, 0, 2);
    saturn_write(sat, 0x05D0000A, 0x28DF, 2);

    /* a change made at once after VBlank-OUT erases first, as it would at
     * the change point: the buffer the change puts on screen is kept */
    memset(sat->vdp1.fb, 0x55, sizeof sat->vdp1.fb);
    saturn_write(sat, 0x05D00000, 8, 2);                      /* TVMR: VBE */
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: change */
    sat->vdp2.line = last;
    vdp1_vblank_out(sat);
    saturn_write(sat, 0x05D00000, 0, 2);
    shown = sat->vdp1.draw ^ 1;
    saturn_write(sat, 0x05D00004, 1, 2);                      /* PTMR: draw now */
    CHECK_EQ(sat->vdp1.draw, shown);
    CHECK_EQ(sat->vdp1.fb[shown][0], 0);
    draw_done(sat);
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.fb[shown ^ 1][0], 0x55);               /* the new picture stays */

    /* and with VBE still set at the change point there is no second
     * change in the same blanking (All-Star Baseball '97) */
    saturn_write(sat, 0x05D00000, 8, 2);                      /* TVMR: VBE */
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: change */
    sat->vdp2.line = last;
    vdp1_vblank_out(sat);
    int drawing = sat->vdp1.draw ^ 1;
    saturn_write(sat, 0x05D00004, 1, 2);                      /* PTMR: draw now */
    CHECK_EQ(sat->vdp1.draw, drawing);
    draw_done(sat);
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.draw, drawing);
    saturn_write(sat, 0x05D00000, 0, 2);

    saturn_destroy(sat);
}

/* Vertex coordinates are 13 bit signed: what programs leave in the three
 * bits above does not count. */
/* The sound RAM is 512 KB and is not mirrored above: the space of the
 * second chip reads 0 and keeps nothing (BlackFire sends its sound driver
 * with a 1 MB transfer). */
static void test_scsp_loop_whole(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    /* loop start and end both 0: the 16 bit counter runs through all
     * 65536 samples and wraps, as streamed sound expects */
    saturn_write(sat, 0x05B00002, 0x6000, 2);           /* SA */
    saturn_write(sat, 0x05B00004, 0, 2);                /* LSA */
    saturn_write(sat, 0x05B00006, 0, 2);                /* LEA */
    saturn_write(sat, 0x05B00008, 0x001F, 2);           /* fastest attack */
    saturn_write(sat, 0x05B00010, 0x0000, 2);           /* one sample per sample */
    saturn_write(sat, 0x05B00000, 0x1820, 2);           /* KYONEX, KYONB, normal loop */
    for (int i = 0; i < 2000 && (sat->scsp.slot[0].phase >> 18) < 3000; i++)
        scsp_tick(sat, 1708);
    CHECK_EQ(sat->scsp.slot[0].on, 1);
    CHECK_EQ((sat->scsp.slot[0].phase >> 18) >= 3000, 1);
    sat->scsp.slot[0].phase = (u64)0xFFFE << 18;
    scsp_tick(sat, 1708 * 2);
    CHECK_EQ((sat->scsp.slot[0].phase >> 18) < 0x100, 1); /* wrapped */

    /* no loop: an end of 0 stops the reading at once; the slot stays
     * keyed on, so a KYONEX for another slot does not start it again
     * (Sega Rally); a key off and a key on do */
    saturn_write(sat, 0x05B00000, 0x1800, 2);
    scsp_tick(sat, 1708);
    CHECK_EQ(sat->scsp.slot[0].stopped, 1);
    u64 at = sat->scsp.slot[0].phase;
    saturn_write(sat, 0x05B00020, 0x1000, 2);           /* KYONEX from slot 1 */
    scsp_tick(sat, 1708);
    CHECK_EQ(sat->scsp.slot[0].stopped, 1);
    CHECK_EQ(sat->scsp.slot[0].phase, at);
    saturn_write(sat, 0x05B00000, 0x1000, 2);           /* key off */
    saturn_write(sat, 0x05B00000, 0x1800, 2);           /* key on */
    CHECK_EQ(sat->scsp.slot[0].stopped, 0);
    CHECK_EQ(sat->scsp.slot[0].phase, 0);
    saturn_destroy(sat);
}

/* LPSLNK ties the end of the attack to the loop start (ST-077): a fast
 * attack waits at the top until the sample gets there, a slow one ends
 * there at whatever level it reached. */
static void test_scsp_lpslnk(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    saturn_write(sat, 0x05B00002, 0x6000, 2);           /* SA */
    saturn_write(sat, 0x05B00004, 3000, 2);             /* LSA */
    saturn_write(sat, 0x05B00006, 4000, 2);             /* LEA */
    saturn_write(sat, 0x05B00008, 0x001F, 2);           /* fastest attack */
    saturn_write(sat, 0x05B0000A, 0x4000, 2);           /* LPSLNK */
    saturn_write(sat, 0x05B00010, 0x0000, 2);           /* one sample per sample */
    saturn_write(sat, 0x05B00000, 0x1820, 2);           /* KYONEX, KYONB, loop */
    scsp_tick(sat, 1708 * 4);
    CHECK_EQ(sat->scsp.slot[0].eg_state, 0);            /* at the top, waiting */
    CHECK_EQ(sat->scsp.slot[0].eg, 0);
    for (int i = 0; i < 2000 && (sat->scsp.slot[0].phase >> 18) < 3000; i++)
        scsp_tick(sat, 1708);
    scsp_tick(sat, 1708);
    CHECK_EQ(sat->scsp.slot[0].eg_state >= 1, 1);       /* decay from the loop start */

    /* without it the attack ends at the top */
    saturn_write(sat, 0x05B00000, 0x1000, 2);           /* key off */
    for (int i = 0; i < 200 && sat->scsp.slot[0].on; i++)
        scsp_tick(sat, 1708 * 16);
    saturn_write(sat, 0x05B0000A, 0x0000, 2);
    saturn_write(sat, 0x05B00000, 0x1820, 2);
    scsp_tick(sat, 1708 * 4);
    CHECK_EQ(sat->scsp.slot[0].eg_state >= 1, 1);

    /* a slow attack and a near loop start: decay starts before the top */
    saturn_write(sat, 0x05B00000, 0x1000, 2);
    for (int i = 0; i < 200 && sat->scsp.slot[0].on; i++)
        scsp_tick(sat, 1708 * 16);
    saturn_write(sat, 0x05B00004, 4, 2);                /* LSA */
    saturn_write(sat, 0x05B00008, 0x0004, 2);           /* slow attack */
    saturn_write(sat, 0x05B0000A, 0x4000, 2);
    saturn_write(sat, 0x05B00000, 0x1820, 2);
    scsp_tick(sat, 1708 * 4);
    CHECK_EQ(sat->scsp.slot[0].eg_state >= 1, 1);
    CHECK_EQ(sat->scsp.slot[0].eg > 0, 1);
    saturn_destroy(sat);
}

/* The sound timers count up and ask for their interrupt as they reach
 * FF; writing TxCTL alone, the upper byte, does not start them again
 * (ST-077, TIMA). */
static void test_scsp_timer(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }
    scsp_t *s = &sat->scsp;

    saturn_write(sat, 0x05B00418, 0x00FD, 2);           /* TACTL 0, TIMA FD */
    s->scipd = 0;
    for (int i = 0; i < 100000 && s->timer[0] == 0xFD; i++)
        scsp_tick(sat, 16);
    CHECK_EQ(s->timer[0], 0xFE);
    CHECK_EQ(s->scipd & 0x40, 0);
    for (int i = 0; i < 100000 && s->timer[0] == 0xFE; i++)
        scsp_tick(sat, 16);
    CHECK_EQ(s->timer[0], 0xFF);
    CHECK_EQ(s->scipd & 0x40, 0x40);                    /* at FF */

    saturn_write(sat, 0x05B00418, 0x00F0, 2);           /* TIMA F0 */
    saturn_write(sat, 0x05B00418, 0x07, 1);             /* TACTL 7 only */
    CHECK_EQ(s->timer[0], 0xF0);
    CHECK_EQ(saturn_read(sat, 0x05B00418, 2) & 0x0700, 0x0700);
    for (int i = 0; i < 100000 && s->timer[0] == 0xF0; i++)
        scsp_tick(sat, 16);
    saturn_write(sat, 0x05B00418, 0x07, 1);             /* again: no restart */
    CHECK_EQ(s->timer[0], 0xF1);
    saturn_destroy(sat);
}

static void test_sound_hole(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    saturn_write(sat, 0x05A00404, 0x00000318, 4);
    saturn_write(sat, 0x05A80404, 0x04180000, 4);
    CHECK_EQ(saturn_read(sat, 0x05A00404, 4), 0x00000318);
    CHECK_EQ(saturn_read(sat, 0x05A80404, 4), 0);
    CHECK_EQ(saturn_read(sat, 0x25A7FFFE, 2), 0);
    saturn_write(sat, 0x25A7FFFE, 0x1234, 2);
    CHECK_EQ(saturn_read(sat, 0x25A7FFFE, 2), 0x1234);
    CHECK_EQ(saturn_read(sat, 0x25AFFFFE, 2), 0);
    saturn_destroy(sat);
}

/* A list longer than a frame, drawn at a change the program asked for:
 * nothing comes to stop it, so it goes on as time goes by and ends with
 * the end flag (Funky Fantasy waits for it). Changing frames by itself,
 * the VDP1 drops it at the next change. */
static void test_vdp1_manual_long(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 319, 223, 0, 0 };
    static const s16 full[8] = { 0, 0, 319, 0, 319, 223, 0, 223 };
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    for (int i = 1; i <= 30; i++) /* some 2 million pixels */
        vdp1_cmd(sat, i, 0x0004, 0x00C0, 0x801F, 0, 0, full);
    saturn_write(sat, 0x05C00000 + 31 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00004, 2, 2);       /* PTMR: at the change */

    saturn_write(sat, 0x05D00002, 3, 2);       /* FBCR: manual, change */
    sat->vdp1.edsr = 0;
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    for (int i = 0; i < sat->vdp2.cycles_per_line * 263 * 6 / 1000 && sat->vdp1.busy; i++)
        vdp1_tick(sat, 1000);
    CHECK_EQ(sat->vdp1.busy, 0);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);

    saturn_write(sat, 0x05D00002, 0, 2);       /* FBCR: automatic */
    sat->vdp1.edsr = 0;
    vdp1_frame_change(sat);
    vdp1_tick(sat, sat->vdp2.cycles_per_line); /* a line in */
    CHECK_EQ(sat->vdp1.busy, 1);
    vdp1_frame_change(sat);                     /* the next change drops it */
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    saturn_destroy(sat);
}

/* A list that jumps to itself has no end: no count of commands gives it
 * one. Drawn at a change asked for by hand it goes round until the
 * program points the jump elsewhere, then ends (Stellar Assault). */
static void test_vdp1_endless(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 319, 223, 0, 0 };
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    saturn_write(sat, 0x05C00000 + 0x20, 0x5000, 2);          /* skipped, jump... */
    saturn_write(sat, 0x05C00000 + 0x20 + 2, 0x20 / 8, 2);    /* ...to itself */
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00004, 2, 2);                      /* PTMR: at the change */
    saturn_write(sat, 0x05D00002, 3, 2);                      /* FBCR: manual, change */
    sat->vdp1.edsr = 0;
    vdp1_frame_change(sat);
    for (int i = 0; i < sat->vdp2.cycles_per_line * 263 * 4 / 1000; i++)
        vdp1_tick(sat, 1000);
    CHECK_EQ(sat->vdp1.busy, 1);
    CHECK_EQ(sat->vdp1.edsr & 2, 0);
    CHECK_EQ(sat->vdp1.list_count > 4096, 1);
    saturn_write(sat, 0x05C00000 + 0x20 + 2, 0x40 / 8, 2);    /* on to the end */
    vdp1_tick(sat, 1000);
    CHECK_EQ(sat->vdp1.busy, 0);
    CHECK_EQ(sat->vdp1.edsr & 2, 2);
    saturn_destroy(sat);
}

static void test_vdp1_coordinates(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 319, 223, 0, 0 };
    /* a 4 x 4 red polygon at 100, 100, with junk above bit 12 */
    static const s16 quad[8] = { (s16)0x6064, (s16)0xE064, (s16)0x2067, (s16)0x4064,
                                 (s16)0xA067, (s16)0x8067, (s16)0x6064, (s16)0x2067 };
    /* an outline from 40,50 to 47,52, junk above bit 12 again */
    static const s16 box[8]  = { (s16)0x8028, (s16)0x7FF2 + 0x40, 47, (s16)0xE032,
                                 (s16)0x202F, (s16)0xE034, 40, (s16)0x6034 };

    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    vdp1_cmd(sat, 1, 0x0004, 0x00C0, 0x801F, 0, 0, quad);
    vdp1_cmd(sat, 2, 0x0005, 0x00C0, 0x83E0, 0, 0, box);       /* polyline */
    saturn_write(sat, 0x05C00000 + 3 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00004, 1, 2);       /* PTMR: draw now */
    draw_done(sat);

    CHECK_EQ(vdp1_px(sat, 100, 100), 0x801F);
    CHECK_EQ(vdp1_px(sat, 103, 103), 0x801F);
    CHECK_EQ(vdp1_px(sat, 104, 104), 0);
    CHECK_EQ(vdp1_px(sat, 100, 0), 0);         /* no column down from the top */
    CHECK_EQ(vdp1_px(sat, 100, 223), 0);       /* nor up from the bottom */
    CHECK_EQ(vdp1_px(sat, 40, 50), 0x83E0);    /* the corners of the outline: 40,50 */
    CHECK_EQ(vdp1_px(sat, 47, 52), 0x83E0);    /* and 47,52 */
    CHECK_EQ(vdp1_px(sat, 40, 10), 0);

    saturn_destroy(sat);
}

static void test_vdp1_hires(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 703, 223, 0, 0 };
    static const s16 quad[8] = { 600, 10, 603, 10, 603, 13, 600, 13 };
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    vdp1_cmd(sat, 1, 0x0004, 0x00C0, 0x0145, 0, 0, quad);
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00000, 1, 2);       /* TVMR: high resolution */
    saturn_write(sat, 0x05D00004, 2, 2);       /* PTMR: draw at frame change */
    saturn_write(sat, 0x05D00002, 3, 2);       /* FBCR: change */
    vdp1_frame_change(sat);
    draw_done(sat);
    int drawn = sat->vdp1.draw;
    CHECK_EQ(sat->vdp1.fb[drawn][11 * 1024 + 601], 0x45);
    CHECK_EQ(sat->vdp1.fb[drawn][11 * 1024 + 604], 0);
    CHECK_EQ(sat->vdp1.fb[drawn][11 * 1024 + 300], 0);  /* not where a 512 wide buffer would put it */

    /* shown: sprite type 8 (8 bit pixels), colour 0x45 red, on a 704 wide screen */
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    saturn_write(sat, 0x05F80000, 0x8003, 2);  /* display on, 704 wide */
    saturn_write(sat, 0x05F800E0, 0x0008, 2);  /* SPCTL: type 8 */
    saturn_write(sat, 0x05F800F0, 0x0003, 2);  /* sprite priority */
    saturn_write(sat, 0x05F00000 + 0x45 * 2, 0x001F, 2);
    vdp2_render_line(sat, 11);
    CHECK_EQ(sat->vdp2.fb[11 * VDP2_MAX_W + 601], 0xF80000);
    CHECK_EQ(sat->vdp2.fb[11 * VDP2_MAX_W + 604] == 0xF80000, 0);

    saturn_destroy(sat);
}

/* Manual frame buffer control: an erase and a change asked in separate
 * frames, the way a 30 frames per second program does it. */
static void test_vdp1_manual(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const s16 clip[8] = { 0, 0, 0, 0, 319, 223, 0, 0 };
    static const s16 quad[8] = { 0, 0, 3, 0, 3, 3, 0, 3 };

    sat->vdp2.line = 100; /* requests made in the middle of a frame wait for the next one */
    vdp1_cmd(sat, 0, 0x0009, 0, 0, 0, 0, clip);
    vdp1_cmd(sat, 1, 0x0004, 0x00C0, 0x801F, 0, 0, quad);
    saturn_write(sat, 0x05C00000 + 2 * 0x20, 0x8000, 2);
    saturn_write(sat, 0x05D00006, 0x0000, 2);  /* erase colour */
    saturn_write(sat, 0x05D00008, 0x0000, 2);  /* erase window, upper left */
    saturn_write(sat, 0x05D0000A, 0x50DF, 2);  /* lower right: 320 x 224 */
    saturn_write(sat, 0x05D00004, 2, 2);       /* PTMR: draw at frame change */

    saturn_write(sat, 0x05D00002, 3, 2);       /* FBCR: change */
    vdp1_frame_change(sat);
    draw_done(sat);
    int drawn = sat->vdp1.draw;
    CHECK_EQ(FB_PX(sat, drawn, 1, 1), 0x801F);

    /* an erase on its own must not touch the frame that was just drawn,
     * and the frame on screen stays until it has been shown */
    be_write(&sat->vdp1.fb[drawn ^ 1][(100 * 512 + 100) * 2], 0x1234, 2);
    saturn_write(sat, 0x05D00002, 2, 2);       /* FBCR: erase */
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.draw, drawn);
    CHECK_EQ(FB_PX(sat, drawn, 1, 1), 0x801F);
    CHECK_EQ(FB_PX(sat, drawn ^ 1, 100, 100), 0x1234);

    /* the change puts the drawn frame on screen and draws on the erased one */
    saturn_write(sat, 0x05C00000, 0x8000, 2);  /* empty list from now on */
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.draw, drawn ^ 1);
    CHECK_EQ(FB_PX(sat, drawn, 1, 1), 0x801F);          /* on screen now */
    CHECK_EQ(FB_PX(sat, drawn ^ 1, 100, 100), 0);       /* erased before drawing */

    /* automatic mode changes every frame and erases what was on screen;
     * the erase of a frame is decided when its display starts */
    saturn_write(sat, 0x05D00002, 0, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.draw, drawn);
    CHECK_EQ(FB_PX(sat, drawn, 1, 1), 0x801F);          /* shown without an erase request */
    vdp1_frame_change(sat);
    draw_done(sat);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.draw, drawn);
    CHECK_EQ(FB_PX(sat, drawn, 1, 1), 0);

    /* leaving automatic mode: the frame on screen at that moment is still
     * erased, so a change with an empty list ends on a clean screen */
    be_write(&sat->vdp1.fb[0][(50 * 512 + 50) * 2], 0x1234, 2);
    be_write(&sat->vdp1.fb[1][(50 * 512 + 50) * 2], 0x1234, 2);
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(FB_PX(sat, sat->vdp1.draw ^ 1, 50, 50), 0);

    /* VBE: erase inside the vertical blanking, together with a change */
    int shown = sat->vdp1.draw ^ 1;
    be_write(&sat->vdp1.fb[shown][(60 * 512 + 60) * 2], 0x1234, 2);
    saturn_write(sat, 0x05D00000, 8, 2);       /* TVMR: VBE */
    saturn_write(sat, 0x05D00002, 3, 2);
    vdp1_frame_change(sat);
    draw_done(sat);
    saturn_write(sat, 0x05D00000, 0, 2);
    CHECK_EQ(sat->vdp1.draw, shown);
    CHECK_EQ(FB_PX(sat, shown, 60, 60), 0);

    /* VBE on through the vertical blanking, the change asked for in the
     * VBlank-OUT handler, which also clears VBE: the change is made in
     * this frame, so the frame erased in the blanking is drawn on and the
     * other one is shown */
    shown = sat->vdp1.draw ^ 1;
    be_write(&sat->vdp1.fb[shown][(70 * 512 + 70) * 2], 0x4321, 2);
    saturn_write(sat, 0x05D00002, 3, 2);       /* manual mode */
    vdp1_frame_change(sat);
    draw_done(sat);
    shown = sat->vdp1.draw ^ 1;
    be_write(&sat->vdp1.fb[shown][(70 * 512 + 70) * 2], 0x4321, 2);
    saturn_write(sat, 0x05D00000, 8, 2);       /* VBE, from VBlank-IN */
    vdp1_vblank_out(sat);
    saturn_write(sat, 0x05D00000, 0, 2);       /* the handler clears it... */
    saturn_write(sat, 0x05D00002, 3, 2);       /* ...and asks for the change */
    vdp1_frame_change(sat);
    CHECK_EQ(sat->vdp1.draw, shown);           /* drawing on the erased one */
    CHECK_EQ(FB_PX(sat, shown, 70, 70), 0);
    draw_done(sat);
    vdp1_frame_change(sat);                    /* and no second change */
    CHECK_EQ(sat->vdp1.draw, shown);

    /* VBE alone, the change asked for some frames before: erase and
     * change still go together, every frame VBE is on (Panzer Dragoon) */
    shown = sat->vdp1.draw ^ 1;
    be_write(&sat->vdp1.fb[shown][(80 * 512 + 80) * 2], 0x2222, 2);
    be_write(&sat->vdp1.fb[shown ^ 1][(80 * 512 + 80) * 2], 0x3333, 2);
    saturn_write(sat, 0x05D00000, 8, 2);       /* VBE, from VBlank-IN */
    vdp1_vblank_out(sat);
    vdp1_frame_change(sat);
    draw_done(sat);
    CHECK_EQ(sat->vdp1.draw, shown);           /* the erased one is drawn on */
    CHECK_EQ(FB_PX(sat, shown, 80, 80), 0);
    CHECK_EQ(FB_PX(sat, shown ^ 1, 80, 80), 0x3333); /* the drawn one is shown */
    saturn_write(sat, 0x05D00000, 0, 2);
    vdp1_vblank_out(sat);
    vdp1_frame_change(sat);                    /* VBE off, no request: nothing */
    CHECK_EQ(sat->vdp1.draw, shown);

    saturn_destroy(sat);
}

/* Compressed with a reference implementation; see the text in test_codecs. */
static const u8 vec_deflate[84] = {
    0xCD, 0xC9, 0xD9, 0x15, 0x40, 0x30, 0x10, 0x05, 0xD0, 0x56, 0x5E, 0x05, 0x8E, 0x7D, 0xA9, 0x83,
    0x06, 0x42, 0xC6, 0x2E, 0x43, 0x46, 0x6C, 0xD5, 0x53, 0x86, 0xFB, 0x7B, 0x4B, 0xB5, 0xB3, 0x81,
    0x25, 0xA5, 0x05, 0x0D, 0x2F, 0xAB, 0x25, 0x11, 0xD2, 0xE8, 0x9D, 0x99, 0xC4, 0x43, 0xF9, 0xCB,
    0xAD, 0x7A, 0xC2, 0xE6, 0x86, 0x66, 0x42, 0x6D, 0xF9, 0x34, 0x68, 0xF9, 0xC2, 0xE8, 0x96, 0x55,
    0xC0, 0x07, 0x59, 0xEC, 0x5F, 0xCF, 0xEA, 0xB9, 0xA1, 0xB9, 0x83, 0x1F, 0x84, 0x51, 0x9C, 0xA4,
    0x59, 0x5E, 0x78, 0x2F
};
static const u8 vec_lzma[93] = {
    0x00, 0x29, 0x98, 0x4A, 0x87, 0x11, 0x5F, 0x4C, 0x6C, 0x27, 0xA5, 0xB2, 0xA2, 0xFA, 0x12, 0x7A,
    0x43, 0xAB, 0xA8, 0xB1, 0x08, 0x0E, 0x49, 0x3B, 0x59, 0x90, 0x41, 0x8F, 0xB7, 0x15, 0x9B, 0x0F,
    0x0D, 0x14, 0xA0, 0x99, 0x4D, 0xBD, 0x68, 0x83, 0x1F, 0x66, 0x06, 0x0C, 0xC7, 0x58, 0x22, 0x4A,
    0x90, 0xB4, 0x21, 0x3E, 0x67, 0x9F, 0x8F, 0xB0, 0xD8, 0x3E, 0xF2, 0x17, 0xFB, 0x70, 0xE0, 0x0C,
    0x75, 0x4C, 0x18, 0x8A, 0x7C, 0x81, 0xD0, 0xF8, 0x79, 0x0C, 0xA0, 0x07, 0x0D, 0xFD, 0x3B, 0x80,
    0xCD, 0xC4, 0x27, 0x64, 0x6C, 0xEE, 0x88, 0xC3, 0xFF, 0xFE, 0xE4, 0xEC, 0x00
};
#define VEC_TEXT_LEN 235

static void test_codecs(void)
{
    static const char prefix[] = "Saton reads compressed hunks. Saton reads";
    static const u8 stored[] = { 0x01, 0x05, 0x00, 0xFA, 0xFF, 'h', 'e', 'l', 'l', 'o' };
    u8 out[VEC_TEXT_LEN + 8];

    memset(out, 0, sizeof out);
    CHECK_EQ(inflate_raw(stored, sizeof stored, out, 5), 1);
    CHECK_EQ(memcmp(out, "hello", 5), 0);

    memset(out, 0, sizeof out);
    CHECK_EQ(inflate_raw(vec_deflate, sizeof vec_deflate, out, VEC_TEXT_LEN), 1);
    CHECK_EQ(memcmp(out, prefix, sizeof prefix - 1), 0);
    CHECK_EQ(memcmp(out + VEC_TEXT_LEN - 11, "0123456789.", 11), 0);
    CHECK_EQ(inflate_raw(vec_deflate, sizeof vec_deflate / 2, out, VEC_TEXT_LEN), 0); /* truncated */

    memset(out, 0, sizeof out);
    CHECK_EQ(lzma_raw(vec_lzma, sizeof vec_lzma, out, VEC_TEXT_LEN), 1);
    CHECK_EQ(memcmp(out, prefix, sizeof prefix - 1), 0);
    CHECK_EQ(memcmp(out + VEC_TEXT_LEN - 11, "0123456789.", 11), 0);
    CHECK_EQ(lzma_raw(vec_lzma, 8, out, VEC_TEXT_LEN), 0); /* truncated */
}

static void test_dmac(void)
{
    begin();
    for (u32 i = 0; i < 8; i++)
        ram[0x2000 + i] = (u8)(0x10 + i);
    sh2_mem_write(&cpu, 0xFFFFFF80, 0x2000, 4);  /* SAR0 */
    sh2_mem_write(&cpu, 0xFFFFFF84, 0x3000, 4);  /* DAR0 */
    sh2_mem_write(&cpu, 0xFFFFFF88, 8, 4);       /* TCR0 */
    sh2_mem_write(&cpu, 0xFFFFFFB0, 1, 4);       /* DMAOR: master enable */
    CHECK_EQ(ram[0x3000], 0);
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5201, 4);  /* CHCR0: byte, both incrementing, enable */
    CHECK_EQ(be_read(&ram[0x3000], 4), 0x10111213);
    CHECK_EQ(be_read(&ram[0x3004], 4), 0x14151617);
    CHECK_EQ(ram[0x3008], 0);
    /* TE comes when the bus cycles of the transfer are over (SH7604 9.3.5):
     * eight bytes, each one read and one write */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF8C, 4) & 3, 1);
    cpu.cycles += 100;
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF8C, 4) & 3, 3);   /* TE set */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF88, 4), 0);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFF84, 4), 0x3008);

    /* transfer end interrupt */
    begin();
    vector(0x60, 0x1600);
    emit(NOP);
    cpu.sr = 0;
    sh2_mem_write(&cpu, 0xFFFFFEE2, 0x0300, 2);  /* IPRA: DMAC level 3 */
    sh2_mem_write(&cpu, 0xFFFFFFA0, 0x60, 4);    /* VCRDMA0 */
    sh2_mem_write(&cpu, 0xFFFFFF88, 1, 4);
    sh2_mem_write(&cpu, 0xFFFFFFB0, 1, 4);
    sh2_mem_write(&cpu, 0xFFFFFF8C, 0x5205, 4);  /* same, with interrupt enable */
    cpu.cycles += 100;
    sh2_mem_read(&cpu, 0xFFFFFF8C, 4);           /* the CPU sees the end */
    step(1); CHECK_EQ(cpu.pc, 0x1600); CHECK_EQ((cpu.sr >> 4) & 0xF, 3);
}

static void test_scu_dsp(void)
{
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    static const u32 program[] = {
        0x02400000, /* MOV MC0,X */
        0x00090000, /* MOV MC0,Y */
        0x03400000, /* MOV MC0,X / MOV MUL,P: the product of the X and Y from before */
        0x00020000, /* CLR A */
        0x18040000, /* AD2 / MOV ALU,A */
        0x00003109, /* MOV ALL,MC1 */
        0x84000007, /* MVI #7,MC1 */
        0xF0000000  /* END */
    };

    saturn_write(sat, 0x05FE0088, 0x00, 4);          /* PDA: page 0 */
    saturn_write(sat, 0x05FE008C, 3, 4);
    saturn_write(sat, 0x05FE008C, (u32)-4, 4);
    saturn_write(sat, 0x05FE008C, 5, 4);
    saturn_write(sat, 0x05FE0080, 0x8000, 4);        /* PPAF: load PC = 0 */
    for (unsigned i = 0; i < sizeof program / sizeof program[0]; i++)
        saturn_write(sat, 0x05FE0084, program[i], 4);
    saturn_write(sat, 0x05FE0080, 0x18000, 4);       /* PC = 0 and run */
    CHECK_EQ(sat->scu.dsp.ex, 1);
    spin(sat, 200);
    CHECK_EQ(sat->scu.dsp.ex, 0);
    CHECK_EQ(saturn_read(sat, 0x05FE0080, 4) & 0x50000, 0x40000); /* ended, not running */
    CHECK_EQ(saturn_read(sat, 0x05FE0080, 4) & 0x40000, 0);       /* end flag clears on read */
    saturn_write(sat, 0x05FE0088, 0x40, 4);          /* PDA: page 1 */
    CHECK_EQ(saturn_read(sat, 0x05FE008C, 4), (u32)-12);          /* 3 * -4 */
    CHECK_EQ(saturn_read(sat, 0x05FE008C, 4), 7);

    saturn_destroy(sat);
}

/* Builds a tiny ISO 9660 image: system area, volume descriptor, a root
 * directory with one file. */
static bool make_test_iso(const char *path)
{
    static u8 img[20 * 2048];
    u8 *pvd = img + 16 * 2048, *dir = img + 18 * 2048, *rec;

    memset(img, 0, sizeof img);
    memcpy(img, "SEGA SEGASATURN ", 16);
    for (int i = 0; i < 2048; i++)
        img[19 * 2048 + i] = (u8)(i * 7);
    memcpy(img + 19 * 2048, "FILEDATA", 8);

    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    rec = pvd + 156;                 /* root directory record */
    rec[0] = 34; rec[2] = 18; rec[10] = 0x00; rec[11] = 0x08; rec[25] = 2;

    rec = dir;                       /* "." */
    rec[0] = 34; rec[2] = 18; rec[11] = 0x08; rec[25] = 2; rec[32] = 1;
    rec = dir + 34;                  /* ".." */
    rec[0] = 34; rec[2] = 18; rec[11] = 0x08; rec[25] = 2; rec[32] = 1; rec[33] = 1;
    rec = dir + 68;                  /* the file: 3000 bytes at sector 19 */
    rec[0] = 42; rec[2] = 19; rec[10] = 0xB8; rec[11] = 0x0B; rec[32] = 8;
    memcpy(rec + 33, "TEST.BIN", 8);

    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    bool ok = fwrite(img, 1, sizeof img, f) == sizeof img;
    fclose(f);
    return ok;
}

static void cd_command(saturn_t *sat, u16 c1, u16 c2, u16 c3, u16 c4)
{
    saturn_write(sat, 0x05890008, 0xFFFE, 2); /* clear CMOK */
    saturn_write(sat, 0x05890018, c1, 2);
    saturn_write(sat, 0x0589001C, c2, 2);
    saturn_write(sat, 0x05890020, c3, 2);
    saturn_write(sat, 0x05890024, c4, 2);
}

static void test_cdblock(void)
{
    const char *path = "build/test_disc.iso";
    char err[128] = "";
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    /* no disc in the drive */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2), 0x0043); /* "C" of CDBLOCK */
    /* hardware info: no MPEG card flagged */
    spin(sat, 1000);
    cd_command(sat, 0x0100, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2) & 0x0200, 0);
    CHECK_EQ(saturn_read(sat, 0x05890020, 2) & 0xFF, 0);
    cd_command(sat, 0x0000, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x07);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 1, 1);

    if (!make_test_iso(path)) { fails++; puts("FAIL: cannot write the test image"); return; }
    sat->cd.disc = disc_open(path, err, sizeof err);
    if (!sat->cd.disc) { fails++; printf("FAIL: disc_open: %s\n", err); return; }
    CHECK_EQ(disc_track_count(sat->cd.disc), 1);
    CHECK_EQ(disc_leadout_fad(sat->cd.disc), 170);
    saturn_reset(sat);

    cd_command(sat, 0x0000, 0, 0, 0);                  /* get status */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x01);  /* paused */
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 0x4101);     /* data track 1 */
    CHECK_EQ(saturn_read(sat, 0x05890024, 2), 150);

    cd_command(sat, 0x0200, 0, 0, 0);                  /* table of contents */
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 0x00CC);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 2, 2);      /* data ready */
    CHECK_EQ(saturn_read(sat, 0x05898000, 2), 0x4100);
    CHECK_EQ(saturn_read(sat, 0x05898000, 2), 150);
    CHECK_EQ(saturn_read(sat, 0x05898000, 2), 0xFFFF);     /* track 2 does not exist */
    for (int i = 0; i < 97 * 2 + 1; i++)
        saturn_read(sat, 0x05898000, 2);
    CHECK_EQ(saturn_read(sat, 0x05898000, 4), 0x41010000); /* first track */
    CHECK_EQ(saturn_read(sat, 0x05898000, 4), 0x41010000); /* last track */
    CHECK_EQ(saturn_read(sat, 0x05898000, 4), 0x410000AA); /* lead-out at FAD 170 */
    cd_command(sat, 0x0600, 0, 0, 0);                  /* end data transfer */
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 0x00CC);     /* words transferred */

    cd_command(sat, 0xE000, 0, 0, 0);                  /* authenticate */
    cd_command(sat, 0xE100, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 4);

    /* a pause asked for while paused: busy for a moment in the answers to
     * every command, while the periodic reports show the pause, then
     * paused again */
    cd_command(sat, 0x11FF, 0xFFFF, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x00);
    cd_command(sat, 0x4800, 0, 0, 0);                  /* reset selector */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x00);
    cd_command(sat, 0x0200, 0, 0, 0);                  /* table of contents */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x00);
    cd_command(sat, 0x0600, 0, 0, 0);
    spin(sat, 179000 * 2);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x21);  /* periodic report */
    spin(sat, 179000 * 7);
    cd_command(sat, 0x0000, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x01);
    cd_command(sat, 0x0400, 0, 0, 0);                  /* so does an initialization */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x00);
    spin(sat, 179000 * 9);
    cd_command(sat, 0x0000, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x01);
    /* a seek to a place goes there paused, answering so at once */
    cd_command(sat, 0x1180, 300, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x01);

    /* play 3 sectors from FAD 150 into partition 0 */
    cd_command(sat, 0x3000, 0, 0x0000, 0);             /* CD device -> filter 0 */
    cd_command(sat, 0x1080, 150, 0x0080, 3);
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x04);  /* seeking first */
    saturn_write(sat, 0x05890008, 0, 2);
    spin(sat, 179000 * 3);
    CHECK_EQ(sat->cd.status, 3);                           /* then playing */
    spin(sat, 179000 * 4);
    CHECK_EQ(sat->cd.part_count[0], 3);
    CHECK_EQ(sat->cd.free_blocks, 197);
    CHECK_EQ(sat->cd.status, 1);                           /* paused at the end */
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x14, 0x04);/* CSCT, PEND not yet */
    spin(sat, 179000 * 2);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x14, 0x14);/* PEND some 13 ms on */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0x21);  /* periodic report */
    saturn_write(sat, 0x05890008, 0xFFFD, 2);          /* clear DRDY */
    cd_command(sat, 0x5100, 0, 0x0000, 0);             /* get sector number */
    CHECK_EQ(saturn_read(sat, 0x05890024, 2), 3);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 2, 0);     /* a query: no DRDY */

    cd_command(sat, 0x6300, 0, 0x0000, 4);             /* more sectors than there are */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2), 0x8100);    /* paused, and WAIT */
    CHECK_EQ(sat->cd.part_count[0], 3);
    cd_command(sat, 0x6300, 0, 0x0000, 0);             /* none at all: the same */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2), 0x8100);
    CHECK_EQ(sat->cd.xfer, 0);
    cd_command(sat, 0x6200, 2, 0x0000, 2);             /* deleting past the end */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2), 0x8100);
    CHECK_EQ(sat->cd.part_count[0], 3);
    /* copy one sector to partition 5, then move it back */
    saturn_write(sat, 0x05890008, 0, 2);
    cd_command(sat, 0x6505, 0, 0x0000, 1);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x100, 0x100); /* ECPY */
    CHECK_EQ(sat->cd.part_count[5], 1);
    CHECK_EQ(sat->cd.part_count[0], 3);
    CHECK_EQ(sat->cd.free_blocks, 196);
    CHECK_EQ(sat->cd.block[sat->cd.part[5][0]].fad, sat->cd.block[sat->cd.part[0][0]].fad);
    cd_command(sat, 0x6600, 0, 0x0500, 1);
    CHECK_EQ(sat->cd.part_count[5], 0);
    CHECK_EQ(sat->cd.part_count[0], 4);
    CHECK_EQ(sat->cd.free_blocks, 196);
    cd_command(sat, 0x6200, 3, 0x0000, 1);
    CHECK_EQ(sat->cd.part_count[0], 3);
    cd_command(sat, 0x6300, 0, 0x0000, 1);             /* get then delete, one sector */
    CHECK_EQ(saturn_read(sat, 0x05818000, 4), 0x53454741); /* "SEGA" */
    CHECK_EQ(saturn_read(sat, 0x05818000, 4), 0x20534547); /* " SEG" */
    cd_command(sat, 0x0600, 0, 0, 0);
    CHECK_EQ(sat->cd.part_count[0], 2);
    cd_command(sat, 0x6200, 0, 0x0000, 0xFFFF);        /* delete the rest */
    CHECK_EQ(sat->cd.part_count[0], 0);
    CHECK_EQ(sat->cd.free_blocks, 200);

    /* initialize pauses where the pickup is, and a play that changes
     * nothing goes on from there (Galaxy Fight resumes after it) */
    u32 at = sat->cd.fad;
    CHECK_EQ(at > 150, 1);
    cd_command(sat, 0x0400, 0, 0, 0x050F);
    spin(sat, 179000 * 4);
    CHECK_EQ(sat->cd.status, 1);
    CHECK_EQ(sat->cd.fad, at);

    /* a filter with a FAD range sends everything else nowhere */
    cd_command(sat, 0x4000, 151, 0x0000, 1);           /* filter 0: only FAD 151 */
    cd_command(sat, 0x4440, 0, 0x0000, 0);             /* filter 0 mode: range check */
    cd_command(sat, 0x1080, 150, 0x0080, 3);
    spin(sat, 179000 * 7);                             /* seek, then play */
    CHECK_EQ(sat->cd.part_count[0], 1);
    CHECK_EQ(sat->cd.block[sat->cd.part[0][0]].fad, 151);
    cd_command(sat, 0x4800 | 0xFC, 0, 0, 0);           /* reset selector: everything */
    CHECK_EQ(sat->cd.part_count[0], 0);
    CHECK_EQ(sat->cd.filter[0].mode, 0);

    /* initialize with the software reset bit: the same filter and the
     * sector it let through are gone, every sector reaches partition 0 */
    cd_command(sat, 0x4000, 151, 0x0000, 1);
    cd_command(sat, 0x4440, 0, 0x0000, 0);
    cd_command(sat, 0x4602, 0x0003, 0x0000, 0);        /* filter 0: false -> filter 3 */
    cd_command(sat, 0x3000, 0, 0x0000, 0);
    cd_command(sat, 0x1080, 150, 0x0080, 3);
    spin(sat, 179000 * 7);                             /* seek, then play */
    CHECK_EQ(sat->cd.part_count[0], 1);
    saturn_write(sat, 0x05890008, 0, 2);               /* clear every flag */
    cd_command(sat, 0x0401, 0, 0, 0);                  /* initialize: software reset */
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x03C0, 0x03C0); /* EFLS ECPY EHST ESEL */
    CHECK_EQ(sat->cd.part_count[0], 0);
    CHECK_EQ(sat->cd.free_blocks, 200);
    CHECK_EQ(sat->cd.filter[0].mode, 0);
    CHECK_EQ(sat->cd.filter[0].false_conn, 0xFF);
    CHECK_EQ(sat->cd.cd_conn, 0xFF);
    cd_command(sat, 0x3000, 0, 0x0000, 0);
    cd_command(sat, 0x1080, 150, 0x0080, 3);
    spin(sat, 179000 * 7);                             /* seek, then play */
    CHECK_EQ(sat->cd.part_count[0], 3);
    cd_command(sat, 0x4800 | 0xFC, 0, 0, 0);

    /* a new start with the end left unchanged keeps the end of the last
     * play: two sectors, from 151 to 153 */
    cd_command(sat, 0x3000, 0, 0x0000, 0);
    cd_command(sat, 0x1080, 151, 0x00FF, 0xFFFF);
    CHECK_EQ(sat->cd.play_end, 153);
    spin(sat, 179000 * 7);                             /* seek, then play */
    CHECK_EQ(sat->cd.part_count[0], 2);
    CHECK_EQ(sat->cd.status, 1);
    cd_command(sat, 0x4800 | 0xFC, 0, 0, 0);

    /* file system: root directory, then read the file into partition 1 */
    cd_command(sat, 0x7000, 0, 0x00FF, 0xFFFF);        /* change directory: root */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8 != 0xFF, 1);
    cd_command(sat, 0x7200, 0, 0, 0);                  /* file system scope */
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 1);          /* one file */
    CHECK_EQ(saturn_read(sat, 0x05890024, 2), 2);          /* first file id */
    cd_command(sat, 0x7300, 0, 0x0000, 2);             /* file info */
    CHECK_EQ(saturn_read(sat, 0x05898000, 4), 169);        /* FAD */
    CHECK_EQ(saturn_read(sat, 0x05898000, 4), 3000);       /* size */
    cd_command(sat, 0x0600, 0, 0, 0);

    /* read directory: the same directory, held from a file id on (the
     * Preview Sega Saturn demo loader waits for its EFLS) */
    saturn_write(sat, 0x05890008, 0xFDFF, 2);          /* clear EFLS */
    cd_command(sat, 0x7100, 0, 0x0000, 3);             /* from file 3: none left */
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x200, 0x200);
    cd_command(sat, 0x7200, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 0);
    CHECK_EQ(saturn_read(sat, 0x05890024, 2), 3);
    cd_command(sat, 0x7100, 0, 0x0000, 2);             /* from file 2 again */
    cd_command(sat, 0x7200, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 1);
    CHECK_EQ(saturn_read(sat, 0x05890024, 2), 2);
    cd_command(sat, 0x7400, 0, 0x0100, 2);             /* read file 2 through filter 1 */
    spin(sat, 179000 * 4);
    CHECK_EQ(sat->cd.part_count[1], 2);                    /* 3000 bytes = 2 sectors */
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x200, 0x200); /* EFLS */
    cd_command(sat, 0x6100, 0, 0x0100, 1);             /* get sector data */
    CHECK_EQ(saturn_read(sat, 0x05818000, 4), 0x46494C45); /* "FILE" */
    saturn_write(sat, 0x05890008, 0xFF7F, 2);          /* clear EHST */
    cd_command(sat, 0x0600, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x80, 0x80); /* ending it sets EHST */
    CHECK_EQ(sat->cd.part_count[1], 2);                    /* plain get keeps the sectors */

    /* put sector data: the host writes two sectors into partition 3;
     * they join it only when the transfer ends (Fighter's History
     * Dynamite hands its sound driver over this way) */
    int free_before = sat->cd.free_blocks;
    saturn_write(sat, 0x05890008, 0, 2);
    cd_command(sat, 0x6000, 0x0000, 0, 0);             /* put length 2048 */
    cd_command(sat, 0x6400, 0, 0x0300, 0);             /* count 0: wait */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8 & 0x80, 0x80);
    cd_command(sat, 0x6400, 0, 0x0300, 2);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 2, 2);      /* DRDY */
    saturn_write(sat, 0x05818000, 0x12345678, 4);
    saturn_write(sat, 0x05818000, 0x9ABC, 2);
    CHECK_EQ(sat->cd.part_count[3], 0);
    cd_command(sat, 0x0600, 0, 0, 0);
    CHECK_EQ(saturn_read(sat, 0x0589001C, 2), 3);          /* words written */
    CHECK_EQ(sat->cd.part_count[3], 2);
    CHECK_EQ(sat->cd.free_blocks, free_before - 2);
    CHECK_EQ(saturn_read(sat, 0x05890008, 2) & 0x80, 0x80); /* EHST */
    cd_command(sat, 0x6003, 0xFF00, 0, 0);             /* get whole sectors */
    cd_command(sat, 0x6100, 0, 0x0300, 1);             /* and back out: a 2048 */
    for (int i = 0; i < 6; i++)                        /* byte put starts at 24 */
        saturn_read(sat, 0x05818000, 4);
    CHECK_EQ(saturn_read(sat, 0x05818000, 4), 0x12345678);
    CHECK_EQ(saturn_read(sat, 0x05818000, 4), 0x9ABC0000);
    cd_command(sat, 0x0600, 0, 0, 0);
    cd_command(sat, 0x6000, 0, 0, 0);
    cd_command(sat, 0x6400, 0, 0xFF00, 1);             /* no such partition */
    CHECK_EQ(saturn_read(sat, 0x05890018, 2) >> 8, 0xFF);

    saturn_destroy(sat);
    remove(path);
}

/* An audio track played into the queue the sound chip reads from. */
static void test_cd_audio(void)
{
    const char *bin = "build/test_audio.bin", *cue = "build/test_audio.cue";
    char err[128] = "";
    static u8 pcm[4 * 2352];
    saturn_t *sat = idle_machine();
    if (!sat) { fails++; puts("FAIL: saturn_create"); return; }

    for (int i = 0; i < 4 * 588; i++) {           /* left counts up, right counts down */
        pcm[i * 4] = (u8)i;      pcm[i * 4 + 1] = (u8)(i >> 8);
        pcm[i * 4 + 2] = (u8)-i; pcm[i * 4 + 3] = (u8)(-i >> 8);
    }
    FILE *f = fopen(bin, "wb");
    if (!f || fwrite(pcm, 1, sizeof pcm, f) != sizeof pcm) { fails++; puts("FAIL: cannot write the audio image"); return; }
    fclose(f);
    f = fopen(cue, "w");
    if (!f) { fails++; puts("FAIL: cannot write the cue sheet"); return; }
    fputs("FILE \"test_audio.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n", f);
    fclose(f);

    sat->cd.disc = disc_open(cue, err, sizeof err);
    if (!sat->cd.disc) { fails++; printf("FAIL: disc_open: %s\n", err); return; }
    saturn_reset(sat);

    cd_command(sat, 0x1000, 0x0100, 0x0100, 0x0100);  /* play track 1, repeat once */
    CHECK_EQ(sat->cd.status & 0x0F, 0x04);              /* seeking first */
    for (int i = 0; i < 3; i++)
        cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.status & 0x0F, 0x03);
    u32 first = sat->cd.fad;

    /* single speed: one sector for every two steps of the drive */
    cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.cdda_len, 0);
    cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.cdda_len, 588 * 2);
    CHECK_EQ(sat->cd.fad, first + 1);

    s32 l = 99, r = 99;
    cdblock_audio_sample(sat, &l, &r);
    CHECK_EQ(l, 0); CHECK_EQ(r, 0);
    cdblock_audio_sample(sat, &l, &r);
    CHECK_EQ(l, 1); CHECK_EQ(r, -1);
    for (int i = 2; i < 588; i++)
        cdblock_audio_sample(sat, &l, &r);
    CHECK_EQ(l, 587); CHECK_EQ(r, -587);
    cdblock_audio_sample(sat, &l, &r);            /* queue empty: silence */
    CHECK_EQ(l, 0); CHECK_EQ(r, 0);

    /* the end of the track sends the pickup back once, then the drive pauses */
    for (int i = 0; i < 6; i++)
        cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.fad, first);
    CHECK_EQ(sat->cd.repcnt, 1);
    CHECK_EQ(sat->cd.status & 0x0F, 0x03);
    for (int i = 0; i < 9; i++) /* the pause a step after the last sector */
        cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.status & 0x0F, 0x01);

    /* a play from where the drive stopped seeks back there first, even
     * with bit 7 of the play mode set; one while it plays goes on */
    cd_command(sat, 0x10FF, 0xFFFF, 0xFFFF, 0xFFFF);
    CHECK_EQ(sat->cd.status & 0x0F, 0x04);
    for (int i = 0; i < 3; i++)
        cdblock_tick(sat, 200000);
    CHECK_EQ(sat->cd.status & 0x0F, 0x03);
    cd_command(sat, 0x10FF, 0xFFFF, 0xFFFF, 0xFFFF);
    CHECK_EQ(sat->cd.status & 0x0F, 0x03);

    saturn_destroy(sat);
    remove(bin);
    remove(cue);
}

/* The cache: lines filled on reads keep what memory held then while
 * something else writes the memory; write-through; the purges. */
static void test_cache(void)
{
    begin();
    /* plain memory: only that is filled into the cache */
    cpu.bus.rpage[0] = cpu.bus.wpage[0] = ram;
    cpu.bus.rpage[1] = cpu.bus.wpage[1] = ram + 0x80000;
    be_write(&ram[0x2100], 0x11111111, 4);
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x11, 1); /* purge, enable */
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE92, 1), 0x01); /* CP reads back as 0 */
    cpu.r[3] = 0x2100; cpu.r[4] = 0x20002100; cpu.r[6] = 0x33333333;
    cpu.r[9] = 0x40002100; cpu.r[12] = 0x60000100; cpu.r[14] = 0x2110;
    emit(0x6132); /* mov.l @r3,r1: fills the line */
    emit(0x6232); /* mov.l @r3,r2 */
    emit(0x6542); /* mov.l @r4,r5: cache-through */
    emit(0x2362); /* mov.l r6,@r3: a hit, memory and line both */
    emit(0x6732); /* mov.l @r3,r7 */
    emit(0x6832); /* mov.l @r3,r8 */
    emit(0x2902); /* mov.l r0,@r9: associative purge of the line */
    emit(0x6A32); /* mov.l @r3,r10 */
    emit(0x2E62); /* mov.l r6,@r14: a miss, the line is not filled */
    emit(0x61E2); /* mov.l @r14,r1 */
    emit(0x6B32); /* mov.l @r3,r11 */
    emit(0x6DC2); /* mov.l @r12,r13: address array */

    step(1); CHECK_EQ(cpu.r[1], 0x11111111);
    be_write(&ram[0x2100], 0x22222222, 4); /* written behind the CPU's back */
    step(1); CHECK_EQ(cpu.r[2], 0x11111111);
    step(1); CHECK_EQ(cpu.r[5], 0x22222222);
    step(1); CHECK_EQ(be_read(&ram[0x2100], 4), 0x33333333);
    step(1); CHECK_EQ(cpu.r[7], 0x33333333);
    be_write(&ram[0x2100], 0x44444444, 4);
    step(1); CHECK_EQ(cpu.r[8], 0x33333333);
    step(2); CHECK_EQ(cpu.r[10], 0x44444444);
    step(1); CHECK_EQ(be_read(&ram[0x2110], 4), 0x33333333);
    be_write(&ram[0x2110], 0x66666666, 4);
    step(1); CHECK_EQ(cpu.r[1], 0x66666666);
    be_write(&ram[0x2100], 0x55555555, 4);
    sh2_mem_write(&cpu, 0xFFFFFE92, 0xD1, 1); /* purge again, way 3 for the address array */
    step(1); CHECK_EQ(cpu.r[11], 0x55555555);
    /* the first line of a purged set goes to way 3: tag, LRU 001011, valid */
    step(1); CHECK_EQ(cpu.r[13], 0x2000 | (0x0B << 4) | 4);

    /* a word access to the register: the byte on both halves when read,
     * the low byte taken when written, so the read, set CP, write back
     * that programs do purges the cache */
    be_write(&ram[0x2100], 0x88888888, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE92, 2), 0xC1C1);
    sh2_mem_write(&cpu, 0xFFFFFE92, 0xC1C1 | 0x10, 2);
    CHECK_EQ(sh2_mem_read(&cpu, 0xFFFFFE92, 1), 0xC1);
    CHECK_EQ(sh2_mem_read(&cpu, 0x2100, 4), 0x88888888);

    /* TAS.B reads memory, never the line, and writes through it */
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x11, 1);
    cpu.r[3] = 0x2100;
    emit(0x431B); /* tas.b @r3 */
    CHECK_EQ(sh2_mem_read(&cpu, 0x2100, 4), 0x88888888); /* in the line */
    ram[0x2100] = 0x00; /* the other CPU let go */
    step(1);
    CHECK_EQ(T(), SH2_SR_T);
    CHECK_EQ(ram[0x2100], 0x80);
    CHECK_EQ(sh2_mem_read(&cpu, 0x2100, 1), 0x80); /* the line has it too */

    /* code in the cache runs as the cache holds it, even when memory under
     * it was written behind the cache's back (by the other CPU, a DMA) */
    begin();
    cpu.bus.rpage[0] = cpu.bus.wpage[0] = ram;          /* fetched as plain memory */
    cpu.bus.rpage[1] = cpu.bus.wpage[1] = ram + 0x80000;
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x01, 1);           /* cache on */
    emit(0xE001);                                       /* mov #1,r0 */
    halt();
    run(); CHECK_EQ(cpu.r[0], 1);
    be_write(&ram[CODE], 0xE002, 2);                    /* mov #2,r0, in memory only */
    cpu.pc = CODE; cpu.r[0] = 0;
    run(); CHECK_EQ(cpu.r[0], 1);
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x11, 1);           /* purge: now memory is fetched */
    cpu.pc = CODE; cpu.r[0] = 0;
    run(); CHECK_EQ(cpu.r[0], 2);

    /* off: memory as it is */
    sh2_mem_write(&cpu, 0xFFFFFE92, 0x00, 1);
    be_write(&ram[0x2100], 0x77777777, 4);
    CHECK_EQ(sh2_mem_read(&cpu, 0x2100, 4), 0x77777777);
}

static void cpu_tests(void)
{
    test_cache();
    test_arith();
    test_branches();
    test_div1();
    test_mul();
    test_memory();
    test_shifts();
    test_misc();
    test_exceptions();
    test_onchip();
}

/* The SH-1: memory map, ITU compare match with its interrupt, clocked
 * synchronous SCI, auto request DMA and an edge triggered IRQ. */
static u8 sh1_sent[8];
static int sh1_nsent;
static u8 sh1_shift(void *ctx, unsigned ch, u8 out)
{
    (void)ctx;
    if (ch == 0 && sh1_nsent < 8)
        sh1_sent[sh1_nsent++] = out;
    return (u8)(out ^ 0xFF);
}

static void test_sh1(void)
{
    static u8 rom[0x10000];
    static sh1_t c;
    sh1_board_t board = { .sci_shift = sh1_shift };
    u16 *code = NULL;
    unsigned pc = 0x400;

    memset(rom, 0, sizeof rom);
    /* reset vector, stack at the top of on-chip RAM, IMIA0 (80) and IRQ3 (67) */
    rom[2] = 0x04; rom[4] = 0x0F; rom[6] = 0x10;
    rom[80 * 4 + 2] = 0x05;
    rom[67 * 4 + 2] = 0x05; rom[67 * 4 + 3] = 0x40;
    (void)code;
#define OP(x) do { rom[pc] = (u8)((x) >> 8); rom[pc + 1] = (u8)(x); pc += 2; } while (0)
    OP(0xE000);                 /* mov #0,r0 */
    OP(0x400E);                 /* ldc r0,sr: interrupts open */
    OP(0xAFFE);                 /* bra . */
    OP(0x0009);
    /* IMIA0: count in r8, clear IMFA (TSR0 at 0x5FFFF07), rte */
    pc = 0x500;
    OP(0x7801);                 /* add #1,r8 */
    OP(0xD102);                 /* mov.l @(8,pc),r1 */
    OP(0xE0F8);                 /* mov #-8,r0 */
    OP(0x2100);                 /* mov.b r0,@r1 */
    OP(0x002B);                 /* rte */
    OP(0x0009);
    rom[0x50C] = 0x05; rom[0x50D] = 0xFF; rom[0x50E] = 0xFF; rom[0x50F] = 0x07;
    /* IRQ3: r9 += 1, rte */
    pc = 0x540;
    OP(0x7901);
    OP(0x002B);
    OP(0x0009);
#undef OP
    rom[0x2000] = 0x12; rom[0x2001] = 0x34;
    sh1_init(&c, &board, rom);
    sh1_reset(&c);
    CHECK_EQ(c.cpu.pc, 0x400);
    CHECK_EQ(c.cpu.r[15], 0x0F001000);

    /* ROM shadows every 64K, RAM every 4K */
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x00012000, 2), 0x1234);
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x08002000, 2), 0x1234);
    sh2_mem_write(&c.cpu, 0x0F000100, 0xCAFEBABE, 4);
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x0F001100, 4), 0xCAFEBABE);

    /* ITU0 counts every cycle up to GRA = 99 and clears; IMIA0 at level 5 */
    sh2_mem_write(&c.cpu, 0x05FFFF04, 0x20, 1);    /* TCR0: clear on GRA, clock/1 */
    sh2_mem_write(&c.cpu, 0x05FFFF0A, 99, 2);      /* GRA0 */
    sh2_mem_write(&c.cpu, 0x05FFFF06, 0xF9, 1);    /* TIER0: IMIEA */
    sh2_mem_write(&c.cpu, 0x05FFFF88, 0x0050, 2);  /* IPRC: ITU0 at 5 */
    sh2_mem_write(&c.cpu, 0x05FFFF00, 0xE1, 1);    /* TSTR: start 0 */
    sh1_run(&c, 1000);
    CHECK_EQ(c.cpu.r[8] >= 9 && c.cpu.r[8] <= 10, 1);
    /* waiting in the idle loop, time goes straight to the next compare
     * match: no interrupt is lost and the loop itself hardly runs */
    {
        u32 n0 = c.cpu.r[8];
        u64 ran = c.cpu.executed;
        sh1_run(&c, 100000);
        CHECK_EQ(c.cpu.r[8] - n0, 1000);
        CHECK_EQ(c.cpu.executed - ran < 10000, 1);
    }
    sh2_mem_write(&c.cpu, 0x05FFFF00, 0xE0, 1);

    /* IRQ3 falling edge, taken once though the pin stays low */
    sh2_mem_write(&c.cpu, 0x05FFFF8E, 0x0010, 2);  /* ICR: IRQ3 on the edge */
    sh2_mem_write(&c.cpu, 0x05FFFF84, 0x0004, 2);  /* IPRA: IRQ3 at 4 */
    sh1_set_irq(&c, 3, true);
    sh1_run(&c, 200);
    CHECK_EQ(c.cpu.r[9], 1);
    sh1_set_irq(&c, 3, false);
    sh1_set_irq(&c, 3, true);
    sh1_run(&c, 200);
    CHECK_EQ(c.cpu.r[9], 2);

    /* SCI0 clocked synchronous on the internal clock: BRR 9 gives 4 x 10
     * cycles a bit, 320 a byte; what comes back lands in RDR */
    sh2_mem_write(&c.cpu, 0x05FFFEC0, 0x80, 1);    /* SMR0: clocked synchronous */
    sh2_mem_write(&c.cpu, 0x05FFFEC1, 9, 1);       /* BRR0 */
    sh2_mem_write(&c.cpu, 0x05FFFEC2, 0x30, 1);    /* SCR0: TE and RE */
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x05FFFEC4, 1) & 0x84, 0x84);
    sh2_mem_write(&c.cpu, 0x05FFFEC3, 0x5A, 1);    /* TDR0 */
    sh2_mem_write(&c.cpu, 0x05FFFEC4, 0x7F, 1);    /* TDRE written 0 */
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x05FFFEC4, 1) & 0xC4, 0x80); /* moved to the shifter */
    sh1_run(&c, 300);
    CHECK_EQ(sh1_nsent, 0);
    sh1_run(&c, 40);
    CHECK_EQ(sh1_nsent, 1);
    CHECK_EQ(sh1_sent[0], 0x5A);
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x05FFFEC4, 1) & 0xC4, 0xC4);
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x05FFFEC5, 1), 0xA5);

    /* DMAC channel 0, auto request, words from ROM to RAM */
    sh2_mem_write(&c.cpu, 0x05FFFF40, 0x00002000, 4); /* SAR0 */
    sh2_mem_write(&c.cpu, 0x05FFFF44, 0x0F000200, 4); /* DAR0 */
    sh2_mem_write(&c.cpu, 0x05FFFF4A, 1, 2);          /* TCR0 */
    sh2_mem_write(&c.cpu, 0x05FFFF48, 1, 2);          /* DMAOR: DME */
    sh2_mem_write(&c.cpu, 0x05FFFF4E, 0x5C09, 2);     /* CHCR0: both increment, auto, word, DE */
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x0F000200, 2), 0x1234);
    CHECK_EQ(sh2_mem_read(&c.cpu, 0x05FFFF4E, 2) & 2, 2); /* TE */
}

/* a security ring sector: header and subheader in the clear, user data
 * that descrambles to A8 59, and an EDC that checks */
/* The pickup's travel grows with the radius it crosses: nothing for the
 * same place, the same both ways, and some 400 ms for a third of a disc */
static void test_disc_travel(void)
{
    CHECK_EQ(disc_travel_us(150, 150), 0);
    CHECK_EQ(disc_travel_us(150, 111000), disc_travel_us(111000, 150));
    u32 third = disc_travel_us(150, 111000);
    CHECK_EQ(third > 300000 && third < 500000, 1);
    CHECK_EQ(disc_travel_us(150, 160) < 2000, 1);                  /* a few frames: almost nothing */
    CHECK_EQ(disc_travel_us(200000, 210000) < disc_travel_us(150, 10150), 1); /* outer tracks hold more */
}

static void test_cdlle_ring(void)
{
    static u8 raw[DISC_SECTOR_SIZE];
    cdlle_ring_sector(315653, raw);                   /* 70:08:53 */
    CHECK_EQ(raw[0], 0x00);
    CHECK_EQ(raw[1], 0xFF);
    CHECK_EQ(raw[11], 0x00);
    CHECK_EQ(raw[12], 0x70);
    CHECK_EQ(raw[13], 0x08);
    CHECK_EQ(raw[14], 0x53);
    CHECK_EQ(raw[15], 0x02);
    CHECK_EQ(raw[18], 0x1C);
    CHECK_EQ(raw[22], 0x1C);

    unsigned lfsr = 1, bad = 0;
    for (int i = 12; i < DISC_SECTOR_SIZE; i++) {
        unsigned b = 0;
        for (int k = 0; k < 8; k++) {
            b |= (lfsr & 1) << k;
            unsigned fb = (lfsr ^ (lfsr >> 1)) & 1;
            lfsr = (lfsr >> 1) | (fb << 14);
        }
        if (i >= 24 && i < DISC_SECTOR_SIZE - 4 && (raw[i] ^ b) != (i & 1 ? 0x59 : 0xA8))
            bad++;
    }
    CHECK_EQ(bad, 0);

    u32 edc = 0;
    for (int i = 0; i < 2068; i++) {                  /* data and EDC: remainder 0 */
        edc ^= raw[i < 2064 ? i : DISC_SECTOR_SIZE - 2068 + i];
        for (int k = 0; k < 8; k++)
            edc = (edc >> 1) ^ (edc & 1 ? 0xD8018001u : 0);
    }
    CHECK_EQ(edc, 0);
}

int main(void)
{
    cpu_tests();
    test_idle_loops();
    jit = sh2_jit_create();
    if (jit) {
        int before = checks;
        cpu_tests();
        jit_blocks = true;
        cpu_tests();
        printf("%d checks through translated code\n", checks - before);
        sh2_jit_destroy(jit);
        jit = NULL;
        jit_blocks = false;
    } else {
        puts("no translated code on this platform: those checks were skipped");
    }
    test_dasm();
    test_sh1();
    test_cdlle_ring();
    test_disc_travel();
    test_saturn_bus();
    test_save_state();
    test_smpc();
    test_cart();
    test_game_profiles();
    test_scu_and_timing();
    test_scu_timer1();
    test_scu_held_interrupt();
    test_modem();
    test_vdp2_render();
    test_vdp2_dense_back();
    test_vdp2_rotation();
    test_vdp2_line_colour();
    test_vdp2_special();
    test_vdp2_mosaic();
    test_vdp2_extended_cc();
    test_vdp2_scroll_window();
    test_vdp1();
    test_vdp1_coordinates();
    test_vdp1_budget();
    test_vdp1_manual_long();
    test_sound_hole();
    test_scsp_loop_whole();
    test_scsp_lpslnk();
    test_scsp_timer();
    test_vdp1_endless();
    test_vdp1_manual();
    test_vdp1_hires();
    test_vdp2_interlace();
    test_vdp2_colour_calculation();
    test_vdp2_thread();
    test_flac();
    test_codecs();
    test_dmac();
    test_scu_dsp();
    test_cdblock();
    test_cd_audio();

    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
