/* SH-2 disassembler, table driven. */
#include "sh2.h"

#include <stdio.h>

/* Format codes (after '%'):
 *   N, M   register in bits 11-8 / 7-4
 *   I, U   8-bit immediate, signed / unsigned
 *   a b c  4-bit displacement scaled by 1 / 2 / 4
 *   e f g  8-bit displacement scaled by 1 / 2 / 4
 *   p q    PC-relative data address, word / long
 *   j k    branch target with 8-bit / 12-bit displacement */
typedef struct {
    u16 mask, value;
    const char *fmt;
} dasm_entry_t;

static const dasm_entry_t table[] = {
    {0xFFFF, 0x0008, "clrt"},
    {0xFFFF, 0x0009, "nop"},
    {0xFFFF, 0x000B, "rts"},
    {0xFFFF, 0x0018, "sett"},
    {0xFFFF, 0x0019, "div0u"},
    {0xFFFF, 0x001B, "sleep"},
    {0xFFFF, 0x0028, "clrmac"},
    {0xFFFF, 0x002B, "rte"},
    {0xF0FF, 0x0002, "stc     sr,%N"},
    {0xF0FF, 0x0012, "stc     gbr,%N"},
    {0xF0FF, 0x0022, "stc     vbr,%N"},
    {0xF0FF, 0x0003, "bsrf    %N"},
    {0xF0FF, 0x0023, "braf    %N"},
    {0xF0FF, 0x0029, "movt    %N"},
    {0xF0FF, 0x000A, "sts     mach,%N"},
    {0xF0FF, 0x001A, "sts     macl,%N"},
    {0xF0FF, 0x002A, "sts     pr,%N"},
    {0xF00F, 0x0004, "mov.b   %M,@(r0,%N)"},
    {0xF00F, 0x0005, "mov.w   %M,@(r0,%N)"},
    {0xF00F, 0x0006, "mov.l   %M,@(r0,%N)"},
    {0xF00F, 0x0007, "mul.l   %M,%N"},
    {0xF00F, 0x000C, "mov.b   @(r0,%M),%N"},
    {0xF00F, 0x000D, "mov.w   @(r0,%M),%N"},
    {0xF00F, 0x000E, "mov.l   @(r0,%M),%N"},
    {0xF00F, 0x000F, "mac.l   @%M+,@%N+"},

    {0xF000, 0x1000, "mov.l   %M,@(%c,%N)"},

    {0xF00F, 0x2000, "mov.b   %M,@%N"},
    {0xF00F, 0x2001, "mov.w   %M,@%N"},
    {0xF00F, 0x2002, "mov.l   %M,@%N"},
    {0xF00F, 0x2004, "mov.b   %M,@-%N"},
    {0xF00F, 0x2005, "mov.w   %M,@-%N"},
    {0xF00F, 0x2006, "mov.l   %M,@-%N"},
    {0xF00F, 0x2007, "div0s   %M,%N"},
    {0xF00F, 0x2008, "tst     %M,%N"},
    {0xF00F, 0x2009, "and     %M,%N"},
    {0xF00F, 0x200A, "xor     %M,%N"},
    {0xF00F, 0x200B, "or      %M,%N"},
    {0xF00F, 0x200C, "cmp/str %M,%N"},
    {0xF00F, 0x200D, "xtrct   %M,%N"},
    {0xF00F, 0x200E, "mulu.w  %M,%N"},
    {0xF00F, 0x200F, "muls.w  %M,%N"},

    {0xF00F, 0x3000, "cmp/eq  %M,%N"},
    {0xF00F, 0x3002, "cmp/hs  %M,%N"},
    {0xF00F, 0x3003, "cmp/ge  %M,%N"},
    {0xF00F, 0x3004, "div1    %M,%N"},
    {0xF00F, 0x3005, "dmulu.l %M,%N"},
    {0xF00F, 0x3006, "cmp/hi  %M,%N"},
    {0xF00F, 0x3007, "cmp/gt  %M,%N"},
    {0xF00F, 0x3008, "sub     %M,%N"},
    {0xF00F, 0x300A, "subc    %M,%N"},
    {0xF00F, 0x300B, "subv    %M,%N"},
    {0xF00F, 0x300C, "add     %M,%N"},
    {0xF00F, 0x300D, "dmuls.l %M,%N"},
    {0xF00F, 0x300E, "addc    %M,%N"},
    {0xF00F, 0x300F, "addv    %M,%N"},

    {0xF0FF, 0x4000, "shll    %N"},
    {0xF0FF, 0x4010, "dt      %N"},
    {0xF0FF, 0x4020, "shal    %N"},
    {0xF0FF, 0x4001, "shlr    %N"},
    {0xF0FF, 0x4011, "cmp/pz  %N"},
    {0xF0FF, 0x4021, "shar    %N"},
    {0xF0FF, 0x4002, "sts.l   mach,@-%N"},
    {0xF0FF, 0x4012, "sts.l   macl,@-%N"},
    {0xF0FF, 0x4022, "sts.l   pr,@-%N"},
    {0xF0FF, 0x4003, "stc.l   sr,@-%N"},
    {0xF0FF, 0x4013, "stc.l   gbr,@-%N"},
    {0xF0FF, 0x4023, "stc.l   vbr,@-%N"},
    {0xF0FF, 0x4004, "rotl    %N"},
    {0xF0FF, 0x4024, "rotcl   %N"},
    {0xF0FF, 0x4005, "rotr    %N"},
    {0xF0FF, 0x4015, "cmp/pl  %N"},
    {0xF0FF, 0x4025, "rotcr   %N"},
    {0xF0FF, 0x4006, "lds.l   @%N+,mach"},
    {0xF0FF, 0x4016, "lds.l   @%N+,macl"},
    {0xF0FF, 0x4026, "lds.l   @%N+,pr"},
    {0xF0FF, 0x4007, "ldc.l   @%N+,sr"},
    {0xF0FF, 0x4017, "ldc.l   @%N+,gbr"},
    {0xF0FF, 0x4027, "ldc.l   @%N+,vbr"},
    {0xF0FF, 0x4008, "shll2   %N"},
    {0xF0FF, 0x4018, "shll8   %N"},
    {0xF0FF, 0x4028, "shll16  %N"},
    {0xF0FF, 0x4009, "shlr2   %N"},
    {0xF0FF, 0x4019, "shlr8   %N"},
    {0xF0FF, 0x4029, "shlr16  %N"},
    {0xF0FF, 0x400A, "lds     %N,mach"},
    {0xF0FF, 0x401A, "lds     %N,macl"},
    {0xF0FF, 0x402A, "lds     %N,pr"},
    {0xF0FF, 0x400B, "jsr     @%N"},
    {0xF0FF, 0x401B, "tas.b   @%N"},
    {0xF0FF, 0x402B, "jmp     @%N"},
    {0xF0FF, 0x400E, "ldc     %N,sr"},
    {0xF0FF, 0x401E, "ldc     %N,gbr"},
    {0xF0FF, 0x402E, "ldc     %N,vbr"},
    {0xF00F, 0x400F, "mac.w   @%M+,@%N+"},

    {0xF000, 0x5000, "mov.l   @(%c,%M),%N"},

    {0xF00F, 0x6000, "mov.b   @%M,%N"},
    {0xF00F, 0x6001, "mov.w   @%M,%N"},
    {0xF00F, 0x6002, "mov.l   @%M,%N"},
    {0xF00F, 0x6003, "mov     %M,%N"},
    {0xF00F, 0x6004, "mov.b   @%M+,%N"},
    {0xF00F, 0x6005, "mov.w   @%M+,%N"},
    {0xF00F, 0x6006, "mov.l   @%M+,%N"},
    {0xF00F, 0x6007, "not     %M,%N"},
    {0xF00F, 0x6008, "swap.b  %M,%N"},
    {0xF00F, 0x6009, "swap.w  %M,%N"},
    {0xF00F, 0x600A, "negc    %M,%N"},
    {0xF00F, 0x600B, "neg     %M,%N"},
    {0xF00F, 0x600C, "extu.b  %M,%N"},
    {0xF00F, 0x600D, "extu.w  %M,%N"},
    {0xF00F, 0x600E, "exts.b  %M,%N"},
    {0xF00F, 0x600F, "exts.w  %M,%N"},

    {0xF000, 0x7000, "add     #%I,%N"},

    {0xFF00, 0x8000, "mov.b   r0,@(%a,%M)"},
    {0xFF00, 0x8100, "mov.w   r0,@(%b,%M)"},
    {0xFF00, 0x8400, "mov.b   @(%a,%M),r0"},
    {0xFF00, 0x8500, "mov.w   @(%b,%M),r0"},
    {0xFF00, 0x8800, "cmp/eq  #%I,r0"},
    {0xFF00, 0x8900, "bt      %j"},
    {0xFF00, 0x8B00, "bf      %j"},
    {0xFF00, 0x8D00, "bt/s    %j"},
    {0xFF00, 0x8F00, "bf/s    %j"},

    {0xF000, 0x9000, "mov.w   @(%p),%N"},
    {0xF000, 0xA000, "bra     %k"},
    {0xF000, 0xB000, "bsr     %k"},

    {0xFF00, 0xC000, "mov.b   r0,@(%e,gbr)"},
    {0xFF00, 0xC100, "mov.w   r0,@(%f,gbr)"},
    {0xFF00, 0xC200, "mov.l   r0,@(%g,gbr)"},
    {0xFF00, 0xC300, "trapa   #%U"},
    {0xFF00, 0xC400, "mov.b   @(%e,gbr),r0"},
    {0xFF00, 0xC500, "mov.w   @(%f,gbr),r0"},
    {0xFF00, 0xC600, "mov.l   @(%g,gbr),r0"},
    {0xFF00, 0xC700, "mova    @(%q),r0"},
    {0xFF00, 0xC800, "tst     #%U,r0"},
    {0xFF00, 0xC900, "and     #%U,r0"},
    {0xFF00, 0xCA00, "xor     #%U,r0"},
    {0xFF00, 0xCB00, "or      #%U,r0"},
    {0xFF00, 0xCC00, "tst.b   #%U,@(r0,gbr)"},
    {0xFF00, 0xCD00, "and.b   #%U,@(r0,gbr)"},
    {0xFF00, 0xCE00, "xor.b   #%U,@(r0,gbr)"},
    {0xFF00, 0xCF00, "or.b    #%U,@(r0,gbr)"},

    {0xF000, 0xD000, "mov.l   @(%q),%N"},
    {0xF000, 0xE000, "mov     #%I,%N"},
};

char *sh2_dasm(u32 pc, u16 op, char *out, size_t cap)
{
    const dasm_entry_t *e = NULL;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if ((op & table[i].mask) == table[i].value) {
            e = &table[i];
            break;
        }
    }
    if (!e) {
        snprintf(out, cap, ".word   0x%04X", op);
        return out;
    }

    const unsigned n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
    const unsigned d4 = op & 0xF, d8 = op & 0xFF;
    const s32 s12 = (s32)((op & 0xFFF) ^ 0x800) - 0x800;
    size_t pos = 0;

    if (cap == 0)
        return out;
    out[0] = '\0';

    for (const char *f = e->fmt; *f && pos + 1 < cap; f++) {
        char tmp[24];
        if (*f != '%') {
            out[pos++] = *f;
            out[pos] = '\0';
            continue;
        }
        switch (*++f) {
        case 'N': snprintf(tmp, sizeof tmp, "r%u", n); break;
        case 'M': snprintf(tmp, sizeof tmp, "r%u", m); break;
        case 'I': snprintf(tmp, sizeof tmp, "%d", (int)(s8)op); break;
        case 'U': snprintf(tmp, sizeof tmp, "%u", d8); break;
        case 'a': snprintf(tmp, sizeof tmp, "%u", d4); break;
        case 'b': snprintf(tmp, sizeof tmp, "%u", d4 * 2); break;
        case 'c': snprintf(tmp, sizeof tmp, "%u", d4 * 4); break;
        case 'e': snprintf(tmp, sizeof tmp, "%u", d8); break;
        case 'f': snprintf(tmp, sizeof tmp, "%u", d8 * 2); break;
        case 'g': snprintf(tmp, sizeof tmp, "%u", d8 * 4); break;
        case 'p': snprintf(tmp, sizeof tmp, "0x%08X", (unsigned)(pc + 4 + d8 * 2)); break;
        case 'q': snprintf(tmp, sizeof tmp, "0x%08X", (unsigned)(((pc + 4) & ~3u) + d8 * 4)); break;
        case 'j': snprintf(tmp, sizeof tmp, "0x%08X", (unsigned)(pc + 4 + (u32)((s8)op * 2))); break;
        case 'k': snprintf(tmp, sizeof tmp, "0x%08X", (unsigned)(pc + 4 + (u32)(s12 * 2))); break;
        default:  tmp[0] = '\0'; break;
        }
        int w = snprintf(out + pos, cap - pos, "%s", tmp);
        if (w < 0)
            break;
        pos += (size_t)w < cap - pos ? (size_t)w : cap - pos - 1;
    }
    return out;
}
