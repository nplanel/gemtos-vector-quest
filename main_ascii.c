/* main_ascii.c — the ascii debug backend, vq-ascii (Linux).
 * Unity-build root: includes backend.h, then the shared modules (draw.c,
 * hud.c, stars.c, credits.c), a serial file and the backend, and last
 * vquest.c, which pulls in the game logic.  Compiled as one translation
 * unit (-fwhole-program); never add these files as separate objects.
 * #undef NDEBUG turns assert() back on: the Makefile's -DNDEBUG is for the ST
 * build, while the Linux builds run under ASan/UBSan and are where the
 * game's asserts (range checks, S16/U16W narrowing) get exercised.
 */
#undef NDEBUG
#include "backend.h"
#include "draw.c"
#include "hud.c"
#include "stars.c"
#include "credits.c"
#include "posix_serial.c"
#include "backend_ascii.c"
#include "vquest.c"
