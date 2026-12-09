#include "gamedb.h"
#include "saturn.h"
#include <string.h>

/* Keep in order of product number. Every entry comes from looking at the
 * game itself; say what was seen. */
static const game_profile_t profiles[] = {
    /* The King of Fighters '95 (Europe): came with a ROM cartridge that
     * holds part of the game, and stops without it. */
    { "MK-81088", NULL, -1, "the game's ROM cartridge", false },
    /* Ultraman: Hikari no Kyojin Densetsu: came with a ROM cartridge of
     * data, and stops without it. */
    { "T-13308G", NULL, -1, "the game's ROM cartridge", false },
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
