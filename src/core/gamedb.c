#include "gamedb.h"
#include "saturn.h"
#include <string.h>

/* Keep in order of product number. Every entry comes from looking at the
 * game itself; say what was seen. */
static const game_profile_t profiles[] = {
    /* Pad Nifty (NIFTY-Serve), Habitat II and Dragon's Dream: online
     * games, made for the Saturn modem; each reads its identification at
     * 0x05885029 at start and stops on a screen asking for it. Dragon's
     * Dream asks next for the Saturn keyboard on port 2. */
    { "GS-7101", NULL, SAT_CART_MODEM, NULL, false, false, NULL, false },
    { "GS-7105", NULL, SAT_CART_MODEM, NULL, false, false, NULL, false },
    { "GS-7114", NULL, SAT_CART_MODEM, NULL, false, false, NULL, true },
    /* The King of Fighters '95 (Europe): came with a ROM cartridge that
     * holds part of the game (MPR-18811), and stops without it. */
    { "MK-81088", NULL, SAT_CART_ROM, "the game's ROM cartridge", false, false, "mpr-18811-mx.ic1", false },
    /* Ultraman: Hikari no Kyojin Densetsu: came with a ROM cartridge of
     * data (MPR-19367), and stops without it. */
    { "T-13308G", NULL, SAT_CART_ROM, "the game's ROM cartridge", false, false, "mpr-19367-mx.ic1", false },
    /* Die Hard Trilogy: the slave waits for bit 2 of a word at 0x025E7FFE,
     * in the cartridge area, while the master copies TVSTAT to 0x25E7FFFE
     * in VDP2 VRAM. With nothing in the slot the read is not zero and the
     * wait ends; a RAM cartridge reads back 0 and the game stops at the
     * title. It uses no cartridge. */
    { "T-16103H", NULL, SAT_CART_NONE, NULL, false, false, NULL, false },
    /* X-Men vs. Street Fighter: the main loop sends small DMAs to the
     * VDP1 all through heavy frames. When the end of one is taken in the
     * last few dozen cycles before VBlank-IN or VBlank-OUT, the blank
     * interrupt cuts into the SGL's entry code before the end handler
     * runs, and the blank handler starts a DMA of its own and waits for
     * the busy mark only that end handler clears. On the console the main
     * loop is done well before the blank; here it can run late. A late end
     * is taken inside the blank handler's wait instead. Workaround. */
    { "T-1226G", NULL, -1, NULL, true, true, NULL, false },
    /* Game Basic for SegaSaturn: a BASIC made for the Saturn keyboard,
     * which waits at Ready for what is typed on it. */
    { "T-2111G", NULL, -1, NULL, false, false, NULL, true },
};

/* Copies a field of the header without the spaces at its end. */
static void field(char *out, const u8 *in, size_t len)
{
    memcpy(out, in, len);
    out[len] = '\0';
    for (size_t i = len; i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\0'); i--)
        out[i - 1] = '\0';
}

bool game_id_read(disc_t *d, game_id_t *id)
{
    u8 sec[DISC_SECTOR_SIZE];

    memset(id, 0, sizeof *id);
    if (!disc_read_sector(d, 150, sec) || memcmp(sec + 16, "SEGA SEGASATURN", 15))
        return false;
    field(id->product, sec + 16 + 0x20, 10);
    field(id->version, sec + 16 + 0x2A, 6);
    return true;
}

const game_profile_t *game_profile_find(const game_id_t *id)
{
    for (size_t i = 0; i < sizeof profiles / sizeof profiles[0]; i++) {
        const game_profile_t *p = &profiles[i];
        if (!strcmp(p->product, id->product) && (!p->version || !strcmp(p->version, id->version)))
            return p;
    }
    return NULL;
}
