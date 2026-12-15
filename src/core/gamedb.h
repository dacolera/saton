#ifndef SATON_GAMEDB_H
#define SATON_GAMEDB_H

#include "disc.h"

/* Profiles of single games, for the core only: what a game needs that
 * the console does not tell apart by itself, such as the cartridge it
 * came with. Nothing here is a setting for the person playing.
 *
 * Each entry says why it is there. An entry that works around a fault of
 * the emulator rather than describing the game is marked as such, and
 * goes away once the fault is fixed. */

/* What identifies a disc: product number and version from its header. */
typedef struct game_id {
    char product[11];          /* "T-13308G", spaces cut */
    char version[7];           /* "V1.001" */
} game_id_t;

typedef struct game_profile {
    const char *product;
    const char *version;       /* NULL: any version */
    int  cart;                 /* SAT_CART_* to put in the slot, or -1 for the default */
    const char *needs;         /* hardware the game needs and the emulator does not have, or NULL */
    bool workaround;           /* covers a fault of the emulator, to be removed */
    bool dma_end_off_blank;    /* no SCU DMA end just before a VBlank */
    const char *cart_rom;      /* the dump of the game's ROM cartridge, a file next to the BIOS, or NULL */
    bool keyboard;             /* made for the Saturn keyboard, on port 2 */
} game_profile_t;

/* False when the disc has no Saturn header. */
bool game_id_read(disc_t *d, game_id_t *id);
/* The profile of a game, or NULL when it has none. */
const game_profile_t *game_profile_find(const game_id_t *id);

#endif
