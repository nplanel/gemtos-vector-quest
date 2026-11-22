/* main_gemtos.c — the Atari ST game (vquest.tos).
 * Unity-build root: includes backend.h, then the shared modules (draw.c,
 * hud.c, stars.c, credits.c), a serial file and the backend, and last
 * vquest.c, which pulls in the game logic.  Compiled as one translation
 * unit (-fwhole-program); never add these files as separate objects.
 */
#include "backend.h"
#include "draw.c"
#include "hud.c"
#include "stars.c"
#include "credits.c"
#include "atari_serial.c"
#include "backend_gemtos.c"
#include "vquest.c"
