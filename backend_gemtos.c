/* backend_gemtos.c — the Atari ST backend (the product): ST low-res with 4
 * bitplanes (plane map in backend.h), double-buffered with dirty-range clears,
 * the asm line rasterizer, an IKBD interrupt handler for joystick, mouse
 * button and keyboard, palette glow, and YM2149 music and effects.
 * Unity-included by main_gemtos.c after atari_serial.c. */

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/types.h>
#include <osbind.h>
#include <mintbind.h>
#include <mint/sysvars.h>
#include "backend.h"
#include "atari_common.h"
#include "glow.h"

#define ST_LOW_REZ_MODE    0

/* from segline.s (segmented-line.git/ also holds clipline.s and usage.s,
 * upstream reference only — not linked) */
void SegmentedLineSetup(void);
void SegmentedLine(uint16_t x0, uint16_t y0,
                   uint16_t x1, uint16_t y1, void *buffer);
void SegmentedMultiLine(const Line *lines, void *buffer);

static screen_t *gScreenBufferA;
static screen_t *gScreenBufferB;
static screen_t *gActiveBuffer;
static screen_t *gDrawingBuffer;

static int           gOriginalRez = -1;
static uint16_t gOriginalPalette[16];
static void  *gOriginalPhysbase;
static void  *gOriginalLogbase;
static void  *gRawBuffer;

static uint8_t  gGlowFrame;
static bool     gFlash;

/* Sound timer (Timer A) ticks since init: 2457600 Hz / 200 / 246 = 49.95 Hz
 * whatever the display rate, so it serves as backend_ticks() for free. */
static volatile uint16_t gTicks;

/* Raw IKBD ACIA data register — one byte per interrupt */
#define KBD_DATA (*(volatile uint8_t *)0xfffc02)

/* KEY_* bitmask maintained by the IKBD interrupt handler */
static volatile uint8_t gKeyState;

/* Refresh rate, as last set via F2 (see ikbdsys_handler).  Cached rather
 * than read back from SYNCMODE ($FF820A, a hardware register unreadable
 * from user mode) on every backend_get_hz() call: the IKBD interrupt
 * already runs in supervisor mode, so it updates this directly for free —
 * only the initial seed at backend_init needs a Supexec.  gHzChanged is
 * set alongside it so the main loop redraws the HUD only on the rare F2
 * press instead of polling every frame. */
static volatile uint8_t gSyncHz;
static volatile uint8_t gHzChanged;
static long int (*gOldIkbdSys)(void);
static _KBDVECS *gKbdVecs;

/* Opponent colour last passed to backend_draw_remote_lines: yellow (bot)
   until a live serial peer is drawn. */
static bool gOpponentIsBot = true;

/* Rebuild all 16 palette entries from current glow phase and flash state.
   Priority: HUD (plane 2) > remote (planes 0+1) > alien (plane 1)
             > grid (plane 0) > stars (plane 3).
   Indices 3/11 (planes 0+1 both set) are the remote player.  With only two
   per-frame-cleared planes there are exactly three dynamic colours, so
   plane-1 pixels over grid pixels show it too: grid×alien line crossings,
   and the finish line on the frames it lands on a grid row — accepted.
   Called once at init and once per frame in backend_present(); the alien
   glow only steps every 2nd frame, so on the others nothing changed and the
   Setpalette trap is skipped. */
static void update_palette(void) {
    static uint8_t shown = 0xFF;   /* never a valid key: the first call sets */
    uint8_t key = (uint8_t)(((gGlowFrame >> 1) & 31)   /* alien+star phase */
                            | (gFlash ? 0x20 : 0) | (gOpponentIsBot ? 0x40 : 0));
    if (key == shown) return;
    shown = key;
    uint16_t alien  = glow_alien(gGlowFrame);
    uint16_t remote = glow_remote(gGlowFrame, gOpponentIsBot);
    uint16_t star   = glow_star(gGlowFrame);
    uint16_t bg     = gFlash ? PAL_FLASH : PAL_BG;
    /* static: Setpalette() stores the pointer and applies it at the next VBL,
     * so the array must outlive this stack frame.  The grid and HUD entries
     * never change; only the six below are rewritten. */
    static uint16_t pal[16] = {
        0,       PAL_LINE, 0,       0,       PAL_HUD, PAL_LINE, PAL_HUD, PAL_HUD,
        0,       PAL_LINE, 0,       0,       PAL_HUD, PAL_LINE, PAL_HUD, PAL_HUD,
    };
    pal[0] = bg;    pal[2]  = alien; pal[3]  = remote;
    pal[8] = star;  pal[10] = alien; pal[11] = remote;
    Setpalette(pal);
}

static int init_system(void) {
    int i;

    gOriginalRez = Getrez();
    if (gOriginalRez < 0) return 0;

    for (i = 0; i < 16; ++i)
        gOriginalPalette[i] = (uint16_t)Setcolor(i, -1);

    /* gScreenBufferA = current physical screen (seamless: stays displayed during init).
     * gScreenBufferB = Logbase if distinct from Physbase (GEM sets them apart), otherwise
     * allocate a separate buffer (bare TOS without GEM has Physbase == Logbase). */
    gScreenBufferA = gOriginalPhysbase = (void *)Physbase();
    gScreenBufferB = gOriginalLogbase = (void *)Logbase();
    if (gScreenBufferB == gScreenBufferA)
    {
        gRawBuffer = malloc(SCREEN_SIZE + 256);
        if (!gRawBuffer) return 0;
        gScreenBufferB = (void *)(((uintptr_t)gRawBuffer + 255) & ~(uintptr_t)255);
    }

    gFlash = false;
    gGlowFrame = 0;

    (void)Cursconf(0, 0);

    /* Set LOW_RES only if needed; skip when already set (e.g. launched from loader)
     * to avoid the mode-reset glitch on the currently-displayed screen.
     * TOS resets the target buffer on a mode change, so this must come before memset. */
    if (gOriginalRez != ST_LOW_REZ_MODE)
        Setscreen(gScreenBufferA, gScreenBufferA, ST_LOW_REZ_MODE);

    /* Draw stars into gScreenBufferB while gScreenBufferA is still displayed */
    memset(gScreenBufferB, 0, SCREEN_SIZE);
    stars_init();

    /* Switch display to gScreenBufferB at the next VBL, then mirror stars into A */
    Setscreen(gScreenBufferB, gScreenBufferB, -1);
    Vsync();
    memcpy(gScreenBufferA, gScreenBufferB, SCREEN_SIZE);

    update_palette();

    /* gScreenBufferB is now active/displayed; gScreenBufferA is the drawing buffer */
    gActiveBuffer  = gScreenBufferB;
    gDrawingBuffer = gScreenBufferA;

    return 1;
}

static void restore_system(void) {
    int i;
    (void)Cursconf(1, 0);
    for (i = 0; i < 16; ++i)
        (void)Setcolor(i, gOriginalPalette[i]);
    Setscreen(gOriginalPhysbase, gOriginalLogbase, gOriginalRez);
    Vsync();
    if (gRawBuffer) { free(gRawBuffer); }
}

/* Atari ST scan codes */
#define SCAN_ESC   0x01
#define SCAN_UP    0x48
#define SCAN_DOWN  0x50
#define SCAN_LEFT  0x4B
#define SCAN_RIGHT 0x4D
#define SCAN_SPACE 0x39
#define SCAN_F1    0x3b
#define SCAN_F2    0x3c
#define SCAN_D     0x20
#define SCAN_T     0x14

static void snd_test_sfx(void);

/* ikbdsys replacement: called from the ACIA interrupt once per received byte.
   Reads the raw byte directly from the ACIA data register (clears RDRF so the
   original ikbdsys would see no data and return immediately if called).
   Joystick 1 arrives as a 2-byte sequence: 0xFF header, then direction/fire byte
     bit 0: up (physical fwd), bit 1: down (physical back),
     bit 2: left, bit 3: right, bit 7: fire button.
   Keyboard bytes: scan code | 0x80 on release, bare scan code on press. */
static long int ikbdsys_handler(void) {
    static uint8_t joy_pending = 0; /* waiting for 2nd byte of 0xFF joystick packet */
    static uint8_t mouse_skip  = 0; /* dx/dy bytes left to discard in mouse packet  */
    uint8_t data = KBD_DATA;
    if (joy_pending) {
        /* Push forward = accelerate, matching the keyboard's up-arrow
           (the keyboard branch below maps SCAN_UP to KEY_UP);
           pull back = brake, and later doubles as the mine-drop gesture
           (FIRE + KEY_DOWN). */
        uint8_t m = 0;
        if (data & 0x01) m |= KEY_UP;
        if (data & 0x02) m |= KEY_DOWN;
        if (data & 0x04) m |= KEY_LEFT;
        if (data & 0x08) m |= KEY_RIGHT;
        if (data & 0x80) m |= KEY_FIRE;
        gKeyState = (gKeyState & ~(KEY_UP|KEY_DOWN|KEY_LEFT|KEY_RIGHT|KEY_FIRE)) | m;
        joy_pending = 0;
    } else if (mouse_skip) {
        mouse_skip--;
    } else if (data == 0xFF) {
        joy_pending = 1;
    } else if ((data & 0xFC) == 0xF8) {
        /* Mouse relative position header 0xF8-0xFB:
           bits 0-1 encode fire buttons (bit0=joy0/LMB, bit1=joy1/RMB).
           Followed by dx, dy bytes which we discard. */
        if (data & 0x03) gKeyState |=  KEY_FIRE;
        else             gKeyState &= ~KEY_FIRE;
        mouse_skip = 2;
    } else {
        uint8_t scan    = data & 0x7F;
        uint8_t release = data & 0x80;
        uint8_t bit     = 0;
        if (scan == SCAN_UP)    bit = KEY_UP;
        if (scan == SCAN_DOWN)  bit = KEY_DOWN;
        if (scan == SCAN_LEFT)  bit = KEY_LEFT;
        if (scan == SCAN_RIGHT) bit = KEY_RIGHT;
        if (scan == SCAN_ESC)   bit = KEY_QUIT;
        /* Quirk: releasing Space clears FIRE even if the stick or mouse
         * button is still held (no fix). */
        if (scan == SCAN_SPACE) bit = KEY_FIRE;
        if (scan == SCAN_D)     bit = KEY_DEBUG;
        if (scan == SCAN_F1)    bit = KEY_MODE;
        if (scan == SCAN_T && !release) snd_test_sfx();
        /* F2: switch between 50Hz and 60Hz */
        if (scan == SCAN_F2 && release) {
            SYNCMODE ^= 0x02;
            gSyncHz = (SYNCMODE & 0x02) ? 50 : 60;
            gHzChanged = 1;
        }
        if (bit) {
            if (release) gKeyState &= ~bit;
            else         gKeyState |=  bit;
        }
    }
    return 0;
}

/* These run inside Supexec (supervisor mode) — no trap calls allowed.
   gKbdVecs is fetched from user mode before Supexec is invoked. */
static void install_ikbdsys(void) {
    gOldIkbdSys      = gKbdVecs->ikbdsys;
    gKbdVecs->ikbdsys = ikbdsys_handler;
}

static void restore_ikbdsys(void) {
    gKbdVecs->ikbdsys = gOldIkbdSys;
}

/* Supexec: SYNCMODE ($FF820A) is a hardware register, unreadable from user
 * mode.  Seeds gSyncHz once at init; PAL vs NTSC machines power on to
 * different SYNCMODE values, so this must never be assumed. */
#ifdef VQ_PERF
static uint8_t gPerfHz = 50;   /* perf runs pin this rate; set by vquest.c */
#endif
static void read_syncmode(void) {
#ifdef VQ_PERF
    if (gPerfHz == 60) SYNCMODE &= ~0x02;
    else               SYNCMODE |= 0x02;
#endif
    gSyncHz = (SYNCMODE & 0x02) ? 50 : 60;
}

static void snd_setup(void);
static void snd_teardown(void);
static void snd_load_test_sfx(void);
static void glyphs_init(void);

void backend_init(void) {
    snd_load_test_sfx();
    snd_setup();
    if (!init_system()) {
        /* Returning would run the game without SegmentedLineSetup()/IKBD
         * installed; stop the sound timer and bail out instead. */
        snd_teardown();
        (void)Cconws("System initialization failed!\r\n");
        exit(1);
    }
    SegmentedLineSetup();
    glyphs_init();
    /* Fetch KBDVECS pointer from user mode — calling Kbdvbase() (trap #14) from
     * inside Supexec risks re-entering XBIOS in a non-reentrant way on some TOS
     * versions.  We store the pointer so install_ikbdsys/restore_ikbdsys can use it
     * without making any trap calls in supervisor mode. */
    gKbdVecs  = Kbdvbase();
    gKeyState = 0;
    Supexec(read_syncmode);
    Supexec(install_ikbdsys);
}

/* Cold: init only, never runs per frame — compiles at the global -Os. */
void backend_draw_star(uint16_t x, uint16_t y) {
    atari_draw_star(gScreenBufferB, x, y);
}

/* Clear one bitplane in a screen buffer.
   plane_word: word index within each 8-byte interleaved group (0=plane0, 2=plane2, …).
   Inlined so constant plane_word folds into fixed offsets.  Unrolled, unlike
   clear_rect_plane2: clearing whole planes through that loop instead
   measured ~2k cycles a frame more, averaged over the intro. */
static inline void clear_plane(screen_t *buf, uint8_t plane_word) {
    uint16_t *p = buf->w + plane_word;
    uint8_t row;
    for (row = 0; row < SCREEN_HEIGHT; row++, p += SCREEN_BYTES_PER_ROW / 2) {
        p[ 0]=0; p[ 4]=0; p[ 8]=0; p[12]=0; p[16]=0;
        p[20]=0; p[24]=0; p[28]=0; p[32]=0; p[36]=0;
        p[40]=0; p[44]=0; p[48]=0; p[52]=0; p[56]=0;
        p[60]=0; p[64]=0; p[68]=0; p[72]=0; p[76]=0;
    }
}

/* Cold: only runs at the intro and race end, never per frame. */
void backend_hud_begin(void) {
    /* Clear plane 2 of both buffers; HUD is redrawn into both each time. */
    clear_plane(gScreenBufferA, 2);
    clear_plane(gScreenBufferB, 2);
}

void backend_hud_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
    /* SegmentedLine with buffer offset +4 writes to plane 2.
       a0 = (buf+4) + y*160 + (x>>4)*8, so all OR.W offsets hit plane 2 words. */
    SegmentedLine(x0, y0, x1, y1, (uint8_t *)gScreenBufferA + 4);
    SegmentedLine(x0, y0, x1, y1, (uint8_t *)gScreenBufferB + 4);
}

/* Same interleave as clear_plane: plane 2 is word 2 of each 8-byte group,
   groups are 4 words apart, rows are SCREEN_BYTES_PER_ROW/2 words apart.
   x and w must be 16-px aligned (caller contract, see backend.h). */
static void clear_rect_plane2(screen_t *buf, int16_t x, int16_t y,
                              int16_t w, int16_t h) {
    uint16_t *p = buf->w + 2 + (x >> 4) * 4
                + (int32_t)y * (SCREEN_BYTES_PER_ROW / 2);
    int16_t row, col, nwords = (int16_t)(w >> 4);
    for (row = 0; row < h; row++, p += SCREEN_BYTES_PER_ROW / 2) {
        uint16_t *q = p;   /* a stepped pointer: p[col * 4] cost ~50 cycles a word */
        for (col = 0; col < nwords; col++, q += 4) *q = 0;
    }
}

void backend_hud_clear_rect(int16_t x, int16_t y, int16_t w, int16_t h) {
    clear_rect_plane2(gScreenBufferA, x, y, w, h);
    clear_rect_plane2(gScreenBufferB, x, y, w, h);
}

void backend_hud_note(const char *tag __attribute__((unused))) {}
void backend_debug_item(char label __attribute__((unused)), int16_t val __attribute__((unused))) {}

uint8_t backend_get_hz(void) { return gSyncHz; }

bool backend_hz_changed(void) {
    if (!gHzChanged) return false;
    gHzChanged = 0;
    return true;
}

/* Per-frame backend code (plane clears, line batches, present).  Compiled at
 * the global -Os like everything else: O3 pragma islands here measured +816 B
 * of text for no frame-time change (2026-10, VBL-exact perf_frames.sh) — the
 * time is in SegmentedLine and the asm clear below. */

/* Clear planes 0 and 1 of nrows rows from row0 using 32-bit stores: each
   8-byte group is [P0 2B][P1 2B][P2 2B][P3 2B]; the uint32_t at offset 0
   covers P0+P1.  Inline asm because GCC emits clr.l here, a read-modify-
   write (24 cycles/store on 68000) — move.l Dn,d16(An) is 16, cutting the
   clear from ~500 to ~340 cycles per row. */
static void clear_planes_01_rows(void *buf, int16_t row0, int16_t nrows) {
    uint8_t *p = (uint8_t *)buf + (int32_t)row0 * SCREEN_BYTES_PER_ROW;
    uint32_t zero = 0;
    int16_t  n = (int16_t)(nrows - 1);
    __asm__ volatile(
        "0:\n\t"
        "move.l %2,(%0)\n\t"
        "move.l %2,8(%0)\n\t"   "move.l %2,16(%0)\n\t"
        "move.l %2,24(%0)\n\t"  "move.l %2,32(%0)\n\t"
        "move.l %2,40(%0)\n\t"  "move.l %2,48(%0)\n\t"
        "move.l %2,56(%0)\n\t"  "move.l %2,64(%0)\n\t"
        "move.l %2,72(%0)\n\t"  "move.l %2,80(%0)\n\t"
        "move.l %2,88(%0)\n\t"  "move.l %2,96(%0)\n\t"
        "move.l %2,104(%0)\n\t" "move.l %2,112(%0)\n\t"
        "move.l %2,120(%0)\n\t" "move.l %2,128(%0)\n\t"
        "move.l %2,136(%0)\n\t" "move.l %2,144(%0)\n\t"
        "move.l %2,152(%0)\n\t"
        "lea 160(%0),%0\n\t"
        "dbra %1,0b"
        : "+a"(p), "+d"(n)
        : "d"(zero)
        : "memory");
}

/* Clear planes 0+1 of nrows rows from row0, word columns c0..c0+ncols-1
   (ncols 1..20), by a computed jump into the same unrolled store run: a
   row costs 22 + 16*ncols cycles instead of 338, for the narrow spans the
   alien batch leaves above the grid.  The entry skips the first 20-ncols
   stores, which are 4 bytes each (the .if checks it). */
static void clear_planes_01_cols(void *buf, int16_t row0, int16_t nrows,
                                 int16_t c0, int16_t ncols) {
    uint8_t *p = (uint8_t *)buf + (int32_t)row0 * SCREEN_BYTES_PER_ROW + (c0 << 3);
    uint32_t zero = 0;
    int16_t  n    = (int16_t)(nrows - 1);
    int16_t  skip = (int16_t)((20 - ncols) << 2);
    void    *entry;
    __asm__ volatile(
        "lea 1f(%%pc,%4.w),%2\n\t"
        "0:\n\t"
        "jmp (%2)\n"
        "1:\n\t"
        "move.l %3,152(%0)\n\t"
        "move.l %3,144(%0)\n\t" "move.l %3,136(%0)\n\t"
        "move.l %3,128(%0)\n\t" "move.l %3,120(%0)\n\t"
        "move.l %3,112(%0)\n\t" "move.l %3,104(%0)\n\t"
        "move.l %3,96(%0)\n\t"  "move.l %3,88(%0)\n\t"
        "move.l %3,80(%0)\n\t"  "move.l %3,72(%0)\n\t"
        "move.l %3,64(%0)\n\t"  "move.l %3,56(%0)\n\t"
        "move.l %3,48(%0)\n\t"  "move.l %3,40(%0)\n\t"
        "move.l %3,32(%0)\n\t"  "move.l %3,24(%0)\n\t"
        "move.l %3,16(%0)\n\t"  "move.l %3,8(%0)\n"
        "2:\n\t"
        "move.l %3,(%0)\n\t"
        ".if (2b - 1b) - 76\n\t"
        ".error \"clear_planes_01_cols: stores are not 4 bytes each\"\n\t"
        ".endif\n\t"
        "lea 160(%0),%0\n\t"
        "dbra %1,0b"
        : "+a"(p), "+d"(n), "=&a"(entry)
        : "d"(zero), "d"(skip)
        : "memory");
}

/* Per-buffer dirty ranges for planes 0+1: what lines touched since that
   buffer was last cleared, which backend_clear() erases.  Two rectangles:
   the world batch (grid, finish line, credits) as full-width rows, and the
   alien batch (aliens, missiles, ghost, mines, logo) as rows x word
   columns — it mostly holds small far objects, so the rows above the grid
   that only it reaches need only its columns.  The draw calls merge each
   batch's range (gLinesYMin/Max from draw.c; the alien batch's x scanned
   here) into the buffer they target.  The world rows start full-screen so
   the first clears wipe whatever init/intro left behind.  y0 > y1 means
   that rectangle is clean. */
typedef struct {
    int16_t y0, y1;      /* world rows, full width          */
    int16_t ay0, ay1;    /* alien rectangle: rows ...       */
    int16_t ax0, ax1;    /* ... by pixel columns            */
    int16_t ly0, ly1;    /* rows the axis lines span        */
    int16_t nl;          /* axis lines in gAxis[buffer]     */
} DirtyRanges;

static const DirtyRanges kDirtyClean = {
    SCREEN_HEIGHT, -1, SCREEN_HEIGHT, -1, SCREEN_WIDTH, -1, SCREEN_HEIGHT, -1, 0
};
static DirtyRanges gDirty[2] = {
    { 0, SCREEN_HEIGHT - 1, SCREEN_HEIGHT, -1, SCREEN_WIDTH, -1, SCREEN_HEIGHT, -1, 0 },
    { 0, SCREEN_HEIGHT - 1, SCREEN_HEIGHT, -1, SCREEN_WIDTH, -1, SCREEN_HEIGHT, -1, 0 },
};
/* The axis lines (backend_draw_axis_lines) each buffer holds, erased one by
   one: x0 <= x1, y0 <= y1. */
#define AXIS_MAX 12
static Line gAxis[2][AXIS_MAX];
/* The drawing buffer's ranges: swapped by backend_present along with the
   buffers, so the per-call merges below are plain d16(An) accesses. */
static DirtyRanges *gDirtyDraw = &gDirty[0];   /* gDrawingBuffer starts as A */

/* Grow the drawing buffer's world rows to cover y0..y1. */
static inline __attribute__((always_inline))
void dirty_rows(int16_t y0, int16_t y1) {
    DirtyRanges *d = gDirtyDraw;
    if (y0 < d->y0) d->y0 = y0;
    if (y1 > d->y1) d->y1 = y1;
}

/* Grow the drawing buffer's alien rectangle to cover x0..x1 x y0..y1. */
static inline __attribute__((always_inline))
void dirty_alien(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
    DirtyRanges *d = gDirtyDraw;
    if (x0 < d->ax0) d->ax0 = x0;
    if (x1 > d->ax1) d->ax1 = x1;
    if (y0 < d->ay0) d->ay0 = y0;
    if (y1 > d->ay1) d->ay1 = y1;
}

/* Widen *lo..*hi to the x-extent of count lines. */
static inline __attribute__((always_inline))
void lines_x_range(const Line *l, int count,
                                 int16_t *lo, int16_t *hi) {
    for (; count > 0; count--, l++) {
        int16_t a = l->p0.x, b = l->p1.x;
        if (a > b) { int16_t t = a; a = b; b = t; }
        if (a < *lo) *lo = a;
        if (b > *hi) *hi = b;
    }
}

/* Plane 1 of word column c, rows row0..row0+nrows-1 (nrows >= 1): what a
   vertical axis line drew there.  12 cycles a row (an unrolled
   move.w d0,d16(a0) per row) where clear_planes_01_cols's computed jump
   per row costs 38.  The first ((nrows-1) & 15) + 1 rows run from a jump
   into the block, a0 biased back so the entry store lands on row0; the
   block's offsets start at 160 so none assembles to a 2-byte (a0) form. */
static void clear_plane1_col(void *buf, int16_t row0, int16_t nrows, int16_t c) {
    int16_t  skip   = (int16_t)(15 - ((nrows - 1) & 15));   /* rows not run first */
    int16_t  blocks = (int16_t)((nrows - 1) >> 4);
    uint8_t *p = (uint8_t *)buf + (int32_t)(row0 - 1 - skip) * SCREEN_BYTES_PER_ROW
               + (c << 3) + 2;
    uint16_t zero = 0;
    void    *entry;
    __asm__ volatile(
        "lea 1f(%%pc,%4.w),%2\n\t"
        "jmp (%2)\n"
        "1:\n\t"
        "move.w %3,160(%0)\n\t"  "move.w %3,320(%0)\n\t"
        "move.w %3,480(%0)\n\t"  "move.w %3,640(%0)\n\t"
        "move.w %3,800(%0)\n\t"  "move.w %3,960(%0)\n\t"
        "move.w %3,1120(%0)\n\t" "move.w %3,1280(%0)\n\t"
        "move.w %3,1440(%0)\n\t" "move.w %3,1600(%0)\n\t"
        "move.w %3,1760(%0)\n\t" "move.w %3,1920(%0)\n\t"
        "move.w %3,2080(%0)\n\t" "move.w %3,2240(%0)\n\t"
        "move.w %3,2400(%0)\n\t" "move.w %3,2560(%0)\n"
        "2:\n\t"
        ".if (2b - 1b) - 64\n\t"
        ".error \"clear_plane1_col: stores are not 4 bytes each\"\n\t"
        ".endif\n\t"
        "lea 2560(%0),%0\n\t"
        "dbra %1,1b"
        : "+a"(p), "+d"(blocks), "=&a"(entry)
        : "d"(zero), "d"((int16_t)(skip << 2))
        : "memory");
}

/* Rows y0..y1 (none if y0 > y1) of plane 1 of word column c. */
static void clear_col_span(int16_t y0, int16_t y1, int16_t c) {
    if (y0 <= y1)
        clear_plane1_col(gDrawingBuffer, y0, (int16_t)(y1 - y0 + 1), c);
}

/* Rows y0..y1 (none if y0 > y1) of the alien columns c0..c0+nc-1. */
static void clear_alien_span(int16_t y0, int16_t y1, int16_t c0, int16_t nc) {
    if (y0 <= y1)
        clear_planes_01_cols(gDrawingBuffer, y0, (int16_t)(y1 - y0 + 1), c0, nc);
}

/* Rows ay0..ay1 of columns c0..c0+nc-1, less the world rows y0..y1 (empty
   if y0 > y1) that clear_planes_01_rows already took. */
static void clear_outside_rows(int16_t ay0, int16_t ay1, int16_t c0, int16_t nc,
                               int16_t y0, int16_t y1) {
    if (y0 > y1) {
        clear_alien_span(ay0, ay1, c0, nc);
    } else {
        clear_alien_span(ay0, ay1 < y0 ? ay1 : (int16_t)(y0 - 1), c0, nc);
        clear_alien_span(ay0 > y1 ? ay0 : (int16_t)(y1 + 1), ay1, c0, nc);
    }
}

/* Last-lap alert box (backend_alert_glyphs, below).  It lives in plane 1,
   which backend_clear() wipes wherever anything was drawn: it is stored to
   both buffers on change, then put back into the drawing buffer after any
   clear that reached its rows (aliens are drawn over it). */
#define HUD_BOX_STRIDE 4
static uint16_t gAlertBox[8 * HUD_BOX_STRIDE];
static int16_t  gAlertOff;
static int16_t  gAlertY = SCREEN_HEIGHT;   /* top row; SCREEN_HEIGHT = no alert */

void backend_clear(void) {
    DirtyRanges *d = gDirtyDraw;
    int16_t y0 = d->y0, y1 = d->y1;
    int16_t ay0 = d->ay0, ay1 = d->ay1, ly0 = d->ly0, ly1 = d->ly1;
    if (y0 <= y1)
        clear_planes_01_rows(gDrawingBuffer, y0, (int16_t)(y1 - y0 + 1));
    if (ay0 <= ay1) {   /* the alien rows the full-width ones did not cover */
        int16_t c0 = (int16_t)(d->ax0 >> 4);
        clear_outside_rows(ay0, ay1, c0, (int16_t)((d->ax1 >> 4) - c0 + 1), y0, y1);
    }
    {   /* each axis line: its row's word span, or its word column's rows */
        const Line *l = gAxis[d != &gDirty[0]];
        int16_t     n = d->nl;
        for (; n > 0; n--, l++) {
            int16_t c0 = (int16_t)(l->p0.x >> 4);
            if (l->p0.y == l->p1.y) {           /* horizontal: one row */
                clear_outside_rows(l->p0.y, l->p0.y, c0,
                                   (int16_t)((l->p1.x >> 4) - c0 + 1), y0, y1);
            } else {                             /* vertical: one column */
                int16_t ly = l->p0.y, hy = l->p1.y;
                if (y0 > y1) {
                    clear_col_span(ly, hy, c0);
                } else {
                    clear_col_span(ly, hy < y0 ? hy : (int16_t)(y0 - 1), c0);
                    clear_col_span(ly > y1 ? ly : (int16_t)(y1 + 1), hy, c0);
                }
            }
        }
    }
    *d = kDirtyClean;
    /* Put the alert back only if this clear reached its rows: it sits above
       the aliens, so in a race that is almost never (an empty range is
       SCREEN_HEIGHT..-1 and never overlaps). */
    if (unlikely((y0  <= gAlertY + 7 && y1  >= gAlertY) ||
                 (ay0 <= gAlertY + 7 && ay1 >= gAlertY) ||
                 (ly0 <= gAlertY + 7 && ly1 >= gAlertY))) {   /* ~0.6k cycles */
        uint16_t *a = gDrawingBuffer->w + gAlertOff;
        const uint16_t *p = gAlertBox;
        int16_t r;
        for (r = 7; r >= 0; r--, p += HUD_BOX_STRIDE, a += SCREEN_BYTES_PER_ROW / 2) {
            a[0] = p[0]; a[4] = p[1]; a[8] = p[2];
        }
    }
}

/* Plane 1 is cleared every frame by backend_clear().  Lines are accumulated
   in draw.c's gLines[], then drawn in one pass.  A race batch is at most
   ~30 lines, so scanning its x-range (~80 cycles a line) is cheap next to
   the clearing it saves.  The gate's logo and text (~200 lines) span the
   screen anyway: past ALIEN_SCAN_MAX the batch is taken as full width
   unscanned. */
#define ALIEN_SCAN_MAX 64
void backend_draw_alien_lines(const Line *lines, int count) {
    int16_t lo = SCREEN_WIDTH, hi = -1;
    if (count > ALIEN_SCAN_MAX) { lo = 0; hi = SCREEN_WIDTH - 1; }
    else                        lines_x_range(lines, count, &lo, &hi);
    dirty_alien(lo, gLinesYMin, hi, gLinesYMax);
    SegmentedMultiLine(lines, (uint8_t *)gDrawingBuffer + 2);
}

/* draw.c's kGlyphSegs, pre-rendered for the opponent marker and the HUD race
   readout (backend.h): 8 rows of one word, the glyph's columns from bit 15
   down.  SegmentedLine draws a segment shorter than 16 px with the same
   pixels whatever x & 15 is, so OR-ing these in at any x is pixel-identical
   to drawing the segments there (checked on Hatari for the marker glyphs at
   all 16 sub-word offsets, and for every race readout state).  A marker
   blit is 8 word pairs where the lines were ~24 SegmentedLine calls, each
   done twice (plane 1, then plane 0 for the opponent colour). */
static uint16_t gGlyphs[NUM_GLYPHS][8];

/* Cold: init only.  Rasterizes each glyph at x = 16 into rows 0-7 of the
   drawing buffer's plane 0 (blank: stars are plane 3, and the buffer is
   not displayed yet), reads the word column back and blanks it again. */
static void glyphs_init(void) {
    uint16_t *col = gDrawingBuffer->w + 4;    /* x = 16..31, plane 0 */
    const Seg *seg;
    uint8_t g, r;
    for (g = 0; g < NUM_GLYPHS; g++) {
        for (seg = kGlyphSegs[g]; seg->x0 >= 0; seg++)
            SegmentedLine((uint16_t)(16 + seg->x0), (uint16_t)seg->y0,
                          (uint16_t)(16 + seg->x1), (uint16_t)seg->y1,
                          gDrawingBuffer);
        for (r = 0; r < 8; r++) {
            uint16_t *w = col + r * (SCREEN_BYTES_PER_ROW / 2);
            gGlyphs[g][r] = *w;
            *w = 0;
        }
    }
}

/* Word ORs into planes 0+1, no 32-bit shift: a marker glyph is 5 px wide,
   so it spills into the next word only past x & 15 == 11 (−1.5k cycles a
   cruise frame against shifting each row through a long). */
void backend_draw_marker_glyph(uint8_t g, int16_t x, int16_t y) {
    const uint16_t *bits = gGlyphs[g];
    uint16_t *row = gDrawingBuffer->w + (int32_t)y * (SCREEN_BYTES_PER_ROW / 2)
                  + ((x >> 4) << 2);
    uint8_t sh = (uint8_t)(x & 15), r;
    dirty_alien(x, y, (int16_t)(x + 4), (int16_t)(y + 7));
    if (sh <= 11) {   /* the 5 columns stay inside this word */
        for (r = 0; r < 8; r++, row += SCREEN_BYTES_PER_ROW / 2) {
            uint16_t b = (uint16_t)(bits[r] >> sh);
            row[0] |= b; row[1] |= b;
        }
    } else {
        for (r = 0; r < 8; r++, row += SCREEN_BYTES_PER_ROW / 2) {
            uint16_t hi = (uint16_t)(bits[r] >> sh);
            uint16_t lo = (uint16_t)(bits[r] << (16 - sh));
            row[0] |= hi; row[1] |= hi;   /* this word ...    */
            row[4] |= lo; row[5] |= lo;   /* ... and the next */
        }
    }
}

/* The box is composed in a scratch copy, 4 words a row (one spare for a
   glyph's empty spill past the last column), then stored to plane 2 of
   both buffers: no clear pass, and no OR into screen memory, twice. */
_Static_assert(HUD_BOX_MAX_W / 16 < HUD_BOX_STRIDE, "HUD box needs a spill word");
static void box_compose(uint16_t *box, int16_t x, const HudGlyph *gl, uint8_t n) {
    uint32_t *z = (uint32_t *)box;
    uint16_t *p;
    uint8_t  r;
    for (r = 0; r < 8 * HUD_BOX_STRIDE / 2; r++) *z++ = 0;
    for (; n; n--, gl++) {
        const uint16_t *bits = gGlyphs[gl->g];
        int16_t  rel = (int16_t)(gl->x - x);
        uint8_t  sh  = (uint8_t)(rel & 15);
        p = box + (rel >> 4);
        if (sh)
            for (r = 0; r < 8; r++, p += HUD_BOX_STRIDE) {
                p[0] |= (uint16_t)(bits[r] >> sh);
                p[1] |= (uint16_t)(bits[r] << (16 - sh));
            }
        else
            for (r = 0; r < 8; r++, p += HUD_BOX_STRIDE) p[0] |= bits[r];
    }
}

/* Word offset of plane `plane` at (x, y), x 16-px aligned. */
static int16_t box_off(int16_t x, int16_t y, uint8_t plane) {
    return (int16_t)(plane + y * (SCREEN_BYTES_PER_ROW / 2) + ((x >> 4) << 2));
}

/* Store nw plane words a row of box at a and b. */
static void box_store(uint16_t *a, uint16_t *b, const uint16_t *box, uint8_t nw) {
    uint8_t r, c;
    for (r = 0; r < 8; r++, box += HUD_BOX_STRIDE,
         a += SCREEN_BYTES_PER_ROW / 2, b += SCREEN_BYTES_PER_ROW / 2) {
        uint16_t *qa = a, *qb = b;
        for (c = 0; c < nw; c++, qa += 4, qb += 4) *qa = *qb = box[c];
    }
}

void backend_hud_glyphs(int16_t x, int16_t y, int16_t w, const HudGlyph *gl, uint8_t n) {
    uint16_t box[8 * HUD_BOX_STRIDE];
    int16_t  off = box_off(x, y, 2);
    box_compose(box, x, gl, n);
    box_store(gScreenBufferA->w + off, gScreenBufferB->w + off, box, (uint8_t)(w >> 4));
}

void backend_alert_glyphs(int16_t x, int16_t y, int16_t w, const HudGlyph *gl, uint8_t n) {
    gAlertOff = box_off(x, y, 1);
    box_compose(gAlertBox, x, gl, n);
    box_store(gScreenBufferA->w + gAlertOff, gScreenBufferB->w + gAlertOff,
              gAlertBox, (uint8_t)(w >> 4));
    gAlertY = n ? y : SCREEN_HEIGHT;
}

/* Remote-player lines are the tail of the alien batch: already in plane 1,
   already merged into its dirty rectangle.  One extra pass writes the identical
   pixels into plane 0, turning them into index 3 (yellow vs the bot, purple
   with a live serial peer). */
void backend_draw_remote_lines(const Line *lines, int count __attribute__((unused)),
                               bool bot) {
    gOpponentIsBot = bot;
    SegmentedMultiLine(lines, gDrawingBuffer);
}

void backend_draw_lines(const Line *lines, int count __attribute__((unused))) {
    /* SegmentedMultiLine stops at the x0 == 0 sentinel lines_seal() put at
       lines[count] */
    dirty_rows(gLinesYMin, gLinesYMax);
    SegmentedMultiLine(lines, gDrawingBuffer);
}

/* Plane 1, recorded line by line so backend_clear erases each one alone:
   a horizontal line costs one row of its word span, a vertical one plane 1
   of its word column's rows (12 cycles a row), where the alien rectangle would take
   every column of every row between them (~338 a row).  A slanted line, or
   one past AXIS_MAX, falls back to the alien rectangle. */
void backend_draw_axis_lines(const Line *lines, int count) {
    DirtyRanges *d = gDirtyDraw;
    Line        *a = gAxis[d != &gDirty[0]];
    const Line  *l = lines;
    for (; count > 0; count--, l++) {
        int16_t x0 = l->p0.x, x1 = l->p1.x, y0 = l->p0.y, y1 = l->p1.y, t;
        if (x0 > x1) { t = x0; x0 = x1; x1 = t; }
        if (y0 > y1) { t = y0; y0 = y1; y1 = t; }
        if ((x0 == x1 || y0 == y1) && d->nl < AXIS_MAX) {
            Line *o = &a[d->nl++];
            o->p0.x = x0; o->p0.y = y0; o->p1.x = x1; o->p1.y = y1;
            if (y0 < d->ly0) d->ly0 = y0;
            if (y1 > d->ly1) d->ly1 = y1;
        } else {
            dirty_alien(x0, y0, x1, y1);
        }
    }
    SegmentedMultiLine(lines, (uint8_t *)gDrawingBuffer + 2);
}

/* Raster caches (see backend.h): the gate credits (plane 0) and the gate
   text (plane 1) never change while they are on screen, so the first frame
   that draws them captures the words of each one's bounding box, and later
   frames store those back over the clean plane instead of rasterizing the
   lines again.  A box is rows y0..y1 of word columns c0..c0+cols-1. */
typedef struct {
    int16_t y0, y1, c0, cols;
} RasterBox;

/* The box around count lines (y range from draw.c's batch tracking); false
   for an empty batch. */
static bool raster_box(const Line *lines, int count, RasterBox *b) {
    int16_t x0 = SCREEN_WIDTH, x1 = -1;
    lines_x_range(lines, count, &x0, &x1);
    if (x1 < x0) return false;
    b->y0   = gLinesYMin;
    b->y1   = gLinesYMax;
    b->c0   = (int16_t)(x0 >> 4);
    b->cols = (int16_t)((x1 >> 4) - b->c0 + 1);
    return true;
}

static int16_t raster_words(const RasterBox *b) {
    return (int16_t)((b->y1 - b->y0 + 1) * b->cols);
}

/* Copy box b of the drawing buffer's plane (0 or 1) into c. */
static void raster_capture(uint16_t *c, const RasterBox *b, uint8_t plane) {
    const uint16_t *row = gDrawingBuffer->w + plane
                        + (int32_t)b->y0 * (SCREEN_BYTES_PER_ROW / 2) + b->c0 * 4;
    int16_t y, x;
    for (y = b->y0; y <= b->y1; y++, row += SCREEN_BYTES_PER_ROW / 2) {
        const uint16_t *p = row;
        for (x = 0; x < b->cols; x++, p += 4) *c++ = *p;
    }
}

/* Store c back into box b of the drawing buffer's plane: a computed jump
   into an unrolled run of 20 move.w (cache)+,d16(row) per row, like
   clear_planes_01_cols — 16 cycles a word where a C loop took ~40.
   Offsets start at 8, not 0, so every store assembles to 4 bytes (the .if
   checks it).  Returns the word after the box's last one. */
static const uint16_t *raster_restore(const uint16_t *c, const RasterBox *b,
                                      uint8_t plane) {
    uint8_t *p = (uint8_t *)gDrawingBuffer + 2 * plane
               + (int32_t)b->y0 * SCREEN_BYTES_PER_ROW
               + ((b->c0 + b->cols - 20 - 1) << 3);
    int16_t  n    = (int16_t)(b->y1 - b->y0);
    int16_t  skip = (int16_t)((20 - b->cols) << 2);
    void    *entry;
    __asm__ volatile(
        "lea 1f(%%pc,%4.w),%3\n\t"
        "0:\n\t"
        "jmp (%3)\n"
        "1:\n\t"
        "move.w (%1)+,8(%0)\n\t"   "move.w (%1)+,16(%0)\n\t"
        "move.w (%1)+,24(%0)\n\t"  "move.w (%1)+,32(%0)\n\t"
        "move.w (%1)+,40(%0)\n\t"  "move.w (%1)+,48(%0)\n\t"
        "move.w (%1)+,56(%0)\n\t"  "move.w (%1)+,64(%0)\n\t"
        "move.w (%1)+,72(%0)\n\t"  "move.w (%1)+,80(%0)\n\t"
        "move.w (%1)+,88(%0)\n\t"  "move.w (%1)+,96(%0)\n\t"
        "move.w (%1)+,104(%0)\n\t" "move.w (%1)+,112(%0)\n\t"
        "move.w (%1)+,120(%0)\n\t" "move.w (%1)+,128(%0)\n\t"
        "move.w (%1)+,136(%0)\n\t" "move.w (%1)+,144(%0)\n\t"
        "move.w (%1)+,152(%0)\n"
        "2:\n\t"
        "move.w (%1)+,160(%0)\n\t"
        ".if (2b - 1b) - 76\n\t"
        ".error \"raster_restore: stores are not 4 bytes each\"\n\t"
        ".endif\n\t"
        "lea 160(%0),%0\n\t"
        "dbra %2,0b"
        : "+a"(p), "+a"(c), "+d"(n), "=&a"(entry)
        : "d"(skip)
        : "memory");
    return c;
}

/* Credits: one box, ~89 rows x 12 words (~2.1 KB).  Rasterizing the ~300
   credit lines costs ~350k cycles per gate frame; a bigger layout simply
   isn't cached. */
#define CREDITS_CACHE_WORDS 1152
static uint16_t  gCreditsCache[CREDITS_CACHE_WORDS];
static RasterBox gCreditsBox;
static bool      gCreditsValid;

bool backend_credits_blit(void) {
    if (!gCreditsValid) return false;
    raster_restore(gCreditsCache, &gCreditsBox, 0);
    dirty_rows(gCreditsBox.y0, gCreditsBox.y1);
    return true;
}

/* Cold: draws, then captures, once. */
void backend_draw_credits(const Line *lines, int count) {
    backend_draw_lines(lines, count);
    if (!raster_box(lines, count, &gCreditsBox) ||
        raster_words(&gCreditsBox) > CREDITS_CACHE_WORDS) return;
    raster_capture(gCreditsCache, &gCreditsBox, 0);
    gCreditsValid = true;
}

/* Gate text: one box per group (verdict, stats, prompt), ~450 words in all
   against ~110k cycles a frame to build and rasterize its ~160 lines.  The
   prompt's box overlaps the stats', so the boxes are stored back in capture
   order: each was captured after the groups before it were drawn, so a
   later box's words already hold the earlier groups' pixels. */
#define GATE_TEXT_BOXES       3
#define GATE_TEXT_CACHE_WORDS 640
static uint16_t  gTextCache[GATE_TEXT_CACHE_WORDS];
static RasterBox gTextBoxes[GATE_TEXT_BOXES];
static int16_t   gTextNBoxes, gTextWords;
static uint16_t  gTextKey;
static bool      gTextValid;   /* the cache holds every group for gTextKey */

static void dirty_box(const RasterBox *b) {
    dirty_alien((int16_t)(b->c0 << 4), b->y0,
                (int16_t)(((b->c0 + b->cols) << 4) - 1), b->y1);
}

bool backend_gate_text_blit(uint16_t key) {
    const uint16_t *c = gTextCache;
    int16_t i;
    if (!gTextValid || key != gTextKey) return false;
    for (i = 0; i < gTextNBoxes; i++) {
        c = raster_restore(c, &gTextBoxes[i], 1);
        dirty_box(&gTextBoxes[i]);
    }
    return true;
}

void backend_gate_text_begin(uint16_t key) {
    gTextKey    = key;
    gTextNBoxes = 0;
    gTextWords  = 0;
    gTextValid  = true;
}

/* Cold: the first frame for a key, and any later prompt change. */
void backend_draw_gate_text(const Line *lines, int count) {
    RasterBox b;
    if (!raster_box(lines, count, &b)) return;
    dirty_box(&b);
    SegmentedMultiLine(lines, (uint8_t *)gDrawingBuffer + 2);
    if (!gTextValid) return;
    if (gTextNBoxes == GATE_TEXT_BOXES ||
        gTextWords + raster_words(&b) > GATE_TEXT_CACHE_WORDS) {
        gTextValid = false;   /* drawn, but not cacheable: redrawn every frame */
        return;
    }
    raster_capture(gTextCache + gTextWords, &b, 1);
    gTextWords = (int16_t)(gTextWords + raster_words(&b));
    gTextBoxes[gTextNBoxes++] = b;
}

#ifdef VQ_PERF
/* ── CPU-cost instrumentation (VQ_PERF builds only) ─────────────────────────
 * backend_present's Vsync() is replaced by a counted busy-wait on the TOS
 * VBL frame counter (_frclock, $466).  A frame that overruns its VBL does not
 * spin zero times — it spins until the NEXT VBL — so spare spins alone say
 * nothing once frames take more than one VBL.  Each frame therefore records
 * both the VBLs it spanned (frclock delta since the previous wait ended) and
 * the spins it burned; with the idle spins-per-VBL calibrated at exit, the
 * CPU work of a frame is  vbls * cal - spins  (in spin units), which is exact
 * however many VBLs the frame took.  Sums are kept per bucket (the GameState
 * vquest.c renders, PERF_BUCKET_INTRO for the title reveal), printed by
 * backend_cleanup and turned into cycles/frame by perf_frames.sh. */
#include <stdio.h>
#define PERF_BUCKETS 5
#define PERF_BUCKET_INTRO 4
static uint8_t  gPerfBucket = PERF_BUCKET_INTRO;   /* set by vquest.c */
static uint32_t gPerfFrames[PERF_BUCKETS], gPerfVbls[PERF_BUCKETS],
                gPerfSpins[PERF_BUCKETS];
static int32_t  gPerfPrevEnd;                     /* frclock after last wait */
static uint32_t gPerfLastSpins;

static void perf_wait_vbl(void)   /* Supexec: _frclock is protected memory */
{
    volatile int32_t *frclock = (volatile int32_t *)0x466;
    uint32_t spins = 0;
    int32_t  f     = *frclock;
    while (*frclock == f) spins++;
    gPerfLastSpins = spins;
    if (gPerfPrevEnd) {   /* the first call only opens the first frame */
        gPerfFrames[gPerfBucket]++;
        gPerfVbls[gPerfBucket]  += (uint32_t)(*frclock - gPerfPrevEnd);
        gPerfSpins[gPerfBucket] += spins;
    }
    gPerfPrevEnd = *frclock;
}

/* Spins in one idle VBL (timer interrupts included, as in a real frame). */
static uint32_t perf_calibrate(void)
{
    uint32_t sum = 0;
    int k;
    gPerfPrevEnd = 0;          /* stop accounting */
    Supexec(perf_wait_vbl);    /* align to a VBL edge */
    for (k = 0; k < 50; k++) {
        gPerfPrevEnd = 0;
        Supexec(perf_wait_vbl);
        sum += gPerfLastSpins;
    }
    return sum / 50;
}
#endif

void backend_present(void) {
    void *temp;
    update_palette();
    Setscreen(gDrawingBuffer, gDrawingBuffer, -1);
#ifdef VQ_PERF
    Supexec(perf_wait_vbl);
#else
    Vsync();
#endif
    temp           = gActiveBuffer;
    gActiveBuffer  = gDrawingBuffer;
    gDrawingBuffer = temp;
    gDirtyDraw     = &gDirty[gDirtyDraw == &gDirty[0]];
    gGlowFrame++;
}

uint8_t backend_get_keys(void) {
    return gKeyState;
}

uint16_t backend_ticks(void) { return gTicks; }

void backend_set_flash(bool on) {
    gFlash = on;
}

/* Cold: exit only, never runs per frame — compiles at the global -Os. */
void backend_cleanup(void) {
#ifdef VQ_PERF
    uint32_t cal = perf_calibrate();   /* sound timer still running: counted */
    int b;
#endif
    snd_teardown();
    Supexec(restore_ikbdsys);
    restore_system();
#ifdef VQ_PERF
    printf("PERF cal=%lu\r\n", (unsigned long)cal);
    for (b = 0; b < PERF_BUCKETS; b++)
        printf("PERF bucket=%d frames=%lu vbls=%lu spins=%lu\r\n", b,
               (unsigned long)gPerfFrames[b], (unsigned long)gPerfVbls[b],
               (unsigned long)gPerfSpins[b]);
#endif
}

/* ── Sound backend ──────────────────────────────────────────────────────────── */

#include "snd_data.h"   /* kZik*[] / kZik*Frames, baked by gen_snd.c */
_Static_assert(SND_DATA_REGS == YM_SOUND_REGS, "gen_snd.c and the player disagree");

/* A theme as gen_snd's --theme blocks: R<r> at frame f is
 * pool[idx[r * nbBlocks + f / 16] * 16 + f % 16]. */
typedef struct {
    const uint8_t *idx, *pool;
    uint16_t       nbFrames, nbBlocks;
} YmBlockTrack;

static const YmBlockTrack kSndThemes[] = {
    [SND_INTRO]    = { kZikIntroIdx,    kZikIntroPool,    kZikIntroFrames,    kZikIntroBlocks },
    [SND_MAIN]     = { kZikMainIdx,     kZikMainPool,     kZikMainFrames,     kZikMainBlocks },
    [SND_GAMEOVER] = { kZikGameoverIdx, kZikGameoverPool, kZikGameoverFrames, kZikGameoverBlocks },
};
/* Backend-internal effect slot: \SFXTEST.SFX, when present at start-up. */
#define SND_TEST     (SND_ENMYHIT + 1)   /* after backend.h's last SND_* */
static YmTrack sndEffects[] = {
    [SND_FIRE]     = { kZikFire,     kZikFireFrames,     0 },
    [SND_ENMYHIT]  = { kZikEnmyhit,  kZikEnmyhitFrames,  0 },
    [SND_TEST]     = { 0,            0,                  0 },
};

static const YmBlockTrack *sndTheme;
static uint16_t      sndThemeFrame;
static const uint8_t *sndThemeBlk[YM_SOUND_REGS];  /* each register's current block */
static YmTrack       sndCurrentSfx;
static int           sfxActive = 0;

/* Requests to the timer-A ISR: (toggle << 8) | slot in one 16-bit word, so
 * the ISR reads slot and toggle atomically and acts when the word differs
 * from the last one it saw (two requests for the same slot within one tick
 * collapse into one, which is harmless).  Nothing is cleared, so a request stored while
 * the ISR runs cannot be lost. */
static volatile uint16_t sndReqSlot = SND_INTRO;
static volatile uint16_t sndReqSfx  = 0;
static uint16_t sndSeenSlot = 0xFFFF;   /* != sndReqSlot: apply the intro */
static uint16_t sndSeenSfx  = 0;

#define SND_REQ(var, slot) ((var) = (uint16_t)((~(var) & 0x100) | (slot)))

static unsigned char sndOriginalKeyClick;

/* Sound-effect test: \SFXTEST.SFX on the current drive, an effect baked
 * on the host by `make sfxtest SFX=path.ym` (gen_snd --bin: a big-endian
 * frame count, then the rows of an --sfx track), is loaded here and played
 * over the current theme on each T key press.  Cold: init only.  A file
 * that does not load is reported and the game goes on without it. */
static void snd_load_test_sfx(void)
{
    uint16_t n;
    uint8_t *data;
    long len, f = Fopen("\\SFXTEST.SFX", 0);

    if (f < 0) return;                          /* no test file: nothing to do */
    if (Fread((int16_t)f, 2, &n) == 2 && n &&
        (data = malloc(len = (long)n * (YM_SOUND_REGS + 3))) != 0) {
        if (Fread((int16_t)f, len, data) == len) {
            sndEffects[SND_TEST].data     = data;
            sndEffects[SND_TEST].nbFrames = n;
        } else free(data);
    }
    (void)Fclose((int16_t)f);
    if (!sndEffects[SND_TEST].data) {
        (void)Cconws("SFXTEST.SFX: cannot load\r\nPress a key\r\n");
        (void)Cnecin();
    }
}

/* T key, from the IKBD interrupt. */
static void snd_test_sfx(void)
{
    if (sndEffects[SND_TEST].data) SND_REQ(sndReqSfx, SND_TEST);
}

static void snd_silence(void)
{
    write_psg(7, 0b01111111);  /* disable all channels; bit 6 keeps Port A as output */
    write_psg(8, 0);
    write_psg(9, 0);
    write_psg(10, 0);
}

/* Write one tick with the sound effect overlaid on the theme, in one pass
 * straight to the PSG.  gen_snd baked, per effect frame, which registers
 * the effect takes (the channels it enables, their noise period and
 * envelope: see gen_snd.c's sfx_masks) and which R7 mixer bits it owns;
 * the theme keeps everything else.  R13 follows ym_write_frame's 0xFF
 * rule.  Unrolled: one bit test per register, no shifting mask.  Out of
 * line: it only runs while an effect plays, and inlined, its registers
 * made every tick save them. */
static __attribute__((noinline)) void snd_write_mixed(void)
{
    const uint8_t * const *t = sndThemeBlk;
    uint16_t o = sndThemeFrame & 15;
    const uint8_t *s = sndCurrentSfx.data + sndCurrentSfx.frame;
    uint16_t ns = sndCurrentSfx.nbFrames;
    const uint8_t *m = s + YM_SOUND_REGS * ns;    /* the mask rows */
    uint8_t lo = m[0], hi = m[ns], own = m[2 * ns], v;
#define MIX(r, bits, b) \
    v = ((bits) & (1u << (b))) ? *s : t[r][o];    \
    *PSG_REGISTER_INDEX = (r); *PSG_REGISTER_DATA = v; s += ns;
    MIX(0, lo, 0) MIX(1, lo, 1) MIX(2, lo, 2) MIX(3, lo, 3)
    MIX(4, lo, 4) MIX(5, lo, 5) MIX(6, lo, 6)
    v = (uint8_t)((t[7][o] & ~own) | (*s & own));
    *PSG_REGISTER_INDEX = 7; *PSG_REGISTER_DATA = v; s += ns;
    MIX(8, hi, 0) MIX(9, hi, 1) MIX(10, hi, 2) MIX(11, hi, 3) MIX(12, hi, 4)
#undef MIX
    v = (hi & 0x20) ? *s : t[13][o];
    if (v != 0xff) { *PSG_REGISTER_INDEX = 13; *PSG_REGISTER_DATA = v; }
}

static void __attribute__((interrupt)) timera_interrupt(void)
{
    uint16_t req = sndReqSlot;
    if (req != sndSeenSlot) {
        sndSeenSlot   = req;
        sndTheme      = &kSndThemes[req & 0xFF];
        sndThemeFrame = 0;
    }
    req = sndReqSfx;
    if (req != sndSeenSfx) {
        sndSeenSfx    = req;
        sndCurrentSfx = sndEffects[req & 0xFF];
        sfxActive = 1;
    }

    if ((sndThemeFrame & 15) == 0) {             /* entering a new block */
        const uint8_t *ix = sndTheme->idx + (sndThemeFrame >> 4);
        uint16_t nb = sndTheme->nbBlocks;
        int16_t r;
        for (r = 0; r < YM_SOUND_REGS; r++, ix += nb)
            sndThemeBlk[r] = sndTheme->pool + ((uint16_t)*ix << 4);
    }
    if (likely(!sfxActive)) {
        const uint8_t * const *b = sndThemeBlk;
        uint16_t o = sndThemeFrame & 15;
        uint8_t  r;
        for (r = 0; r < YM_SOUND_REGS - 1; r++, b++) {
            *PSG_REGISTER_INDEX = r;
            *PSG_REGISTER_DATA  = (*b)[o];
        }
        if ((*b)[o] != 0xff) { *PSG_REGISTER_INDEX = 13; *PSG_REGISTER_DATA = (*b)[o]; }
    } else {
        snd_write_mixed();
        if (ym_advance(&sndCurrentSfx)) sfxActive = 0;
    }
    if (++sndThemeFrame >= sndTheme->nbFrames) {
        sndThemeFrame = 0;
        if (sndTheme == &kSndThemes[SND_GAMEOVER])   /* jingle plays once */
            sndTheme = &kSndThemes[SND_INTRO];
    }
    gTicks++;

    *(SND_ISR_ADDRESS) &= SND_END_OF_INTERRUPT;
}

static void snd_supervisor_init(void) {
    sndOriginalKeyClick = *(conterm);
    snd_disable_key_click();
}
static void snd_restore_key_click(void) { *(conterm) = sndOriginalKeyClick; }

static void snd_play_supervisor(void)
{
    Jdisint(13);
    Xbtimer(0, 7, 246, timera_interrupt);
    Jenabint(13);
}

static void snd_stop_supervisor(void) {
    Jdisint(13);
    *(volatile uint8_t *)0xFFFFFA19 = 0;  /* TACR=0: stop Timer A so no tick fires after Jdisint */
    snd_silence();
}

static void snd_setup(void)
{
    Supexec(snd_supervisor_init);
    Supexec(snd_play_supervisor);
}

static void snd_teardown(void)
{
    Supexec(snd_stop_supervisor);
    Supexec(snd_restore_key_click);
}

void backend_snd_switch(int slot) { BARRIER(); SND_REQ(sndReqSlot, slot); }
void backend_snd_sfx(int slot)    { BARRIER(); SND_REQ(sndReqSfx, slot); }
