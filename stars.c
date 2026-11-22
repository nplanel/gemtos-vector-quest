/* stars.c — the static star-field (plane 3).  Shared by the game and the
 * loader, which supply backend_draw_star() (the loader defines it itself). */
#include <stdint.h>
#include "backend.h"

#define NSTARS 96

/* stars_init — draw NSTARS stars once at startup, at positions from a 16-bit
 * Galois LFSR (x then y per star), so the field is identical on every backend
 * and every run.  Plane 3 is never cleared afterwards. */
static void stars_init(void) {
    uint16_t rng = 0xACE1u;
    int i;
    for (i = 0; i < NSTARS; i++) {
        rng = (uint16_t)((rng >> 1) ^ (uint16_t)(-(rng & 1u) & 0xB400u));
        uint16_t x = (uint16_t)(rng % SCREEN_WIDTH);
        rng = (uint16_t)((rng >> 1) ^ (uint16_t)(-(rng & 1u) & 0xB400u));
        uint16_t y = (uint16_t)(rng % SCREEN_HEIGHT);
        backend_draw_star(x, y);
    }
}
