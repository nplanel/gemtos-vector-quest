/*
 * hud.c — HUD plane (plane 2): the "VECTOR QUEST" title + subtitle reveal,
 * the player-mode box with its link-health indicator, the race readout
 * (lap, mines left) and the refresh-rate indicator.
 *
 * Font: single-stroke vector, 5-column × 8-row unit grid (x:0-4, y:0-7) of
 * draw.c's Seg glyphs, drawn at x4 / x2 / x1 (kFontBig / kFontMed /
 * kFontSml).  Retro-futurist style: geometric, chamfered corners on enclosed
 * shapes.
 *
 * Layout:
 *   Title    — rows TITLE_Y0 .. TITLE_Y0+CELL_H-1  (centred)
 *   Subtitle — row  SUBTITLE_Y0, shared by the mode box and the Hz
 *              indicator
 *   Race     — row  RACE_Y
 */

/* Redundant under the unity build (main_*.c and vquest.c already pulled these
 * in); kept so editors and tools can resolve the names. */
#include <stddef.h>
#include "backend.h"
#include "vquest.h"   /* LINK_*, LAPS_PER_RACE */
#include "tuning.h"   /* MINES_PER_RACE */

/* ── geometry constants ──────────────────────────────────────────────── */

#define CELL_GAP  4      /* gap between character cells */
#define SPACE_W   8      /* width of space character */
#define TITLE_Y0  3      /* screen row of top of font */

#define SUB_GAP    1      /* small cell gap (inside FONT_SML_STEP) */
#define SUBTITLE_Y0 34    /* top of subtitle (title ends at ~30, 3px gap) */

/* ── character table ─────────────────────────────────────────────────── */

static const char kTitle[] = "VECTOR QUEST";
#define HUD_NCHARS ((int)(sizeof(kTitle) - 1))

/* "ADN 2026 EDITION" — subtitle, 16 characters.  Kept as a glyph-pointer
 * array (not draw_text/glyph_for): the "0" in "2026" deliberately draws
 * seg_O (the letter, chamfered) rather than seg_0 (the digit, a plain
 * rectangle) to match this font's rounded style — glyph_for's digit mapping
 * would silently swap that glyph back. */
static const Seg * const kSubSegs[] = {
    seg_A, seg_D, seg_N,                             /* A D N       */
    NULL,                                             /* space       */
    seg_2, seg_O, seg_2, seg_6,                      /* 2 0 2 6     */
    NULL,                                             /* space       */
    seg_E, seg_D, seg_I, seg_T, seg_I, seg_O, seg_N /* E D I T I O N */
};
#define HUD_NSUB ((int)(sizeof(kSubSegs) / sizeof(kSubSegs[0])))

/* ── drawing helpers ─────────────────────────────────────────────────── */

/* HUD glyphs reuse draw.c's font code: they are built in the shared line
 * batch, then flushed to the HUD plane.  Safe because every HUD draw runs
 * between frames (or during the intro, after the credits batch has been
 * drawn), and each plane batch starts with its own lines_reset(). */
static void hud_flush(void) {
    uint16_t i;
    for (i = 0; i < lines_count(); i++)
        backend_hud_line(gLines[i].p0.x, gLines[i].p0.y,
                         gLines[i].p1.x, gLines[i].p1.y);
    lines_reset();
}

static void draw_char(const Seg *segs, int16_t ox, int16_t oy, const Font *f) {
    lines_reset();
    font_draw(segs, ox, oy, f);
    hud_flush();
}

/* ── public API ──────────────────────────────────────────────────────── */

/* Title row layout: 11 big glyphs plus one inter-word space, centred.
 * (SPACE_W+CELL_GAP)-CELL_GAP collapses to SPACE_W. */
#define HUD_TITLE_W  (11 * FONT_BIG_STEP + SPACE_W)
#define HUD_TITLE_OX ((SCREEN_WIDTH - HUD_TITLE_W) / 2)

/* Pixel x of the i-th character's left edge. */
static int16_t letter_ox(int8_t idx) {
    int16_t ox = HUD_TITLE_OX;
    int8_t j;
    for (j = 0; j < idx; j++)
        ox += (kTitle[j] == ' ') ? (SPACE_W + CELL_GAP) : FONT_BIG_STEP;
    return ox;
}

/* Pixel x of the i-th subtitle character's left edge (right-aligned to title). */
static int16_t subletter_ox(int8_t idx) {
    const int16_t title_rx = HUD_TITLE_OX + HUD_TITLE_W;
    int16_t sub_w    = 0;
    int8_t  j;
    for (j = 0; j < HUD_NSUB; j++)
        sub_w += (kSubSegs[j] == NULL) ? FONT_SML_SPACE : FONT_SML_STEP;
    sub_w -= SUB_GAP;
    int16_t ox = title_rx - sub_w;
    for (j = 0; j < idx; j++)
        ox += (kSubSegs[j] == NULL) ? FONT_SML_SPACE : FONT_SML_STEP;
    return ox;
}


/* hud_draw_letter — draw title character i at its slot (big font) straight
 * into the HUD plane.  Returns 1 if it drew a glyph, 0 for the space, so the
 * intro reveal can skip its pause on spaces. */
static int hud_draw_letter(int8_t i) {
    if (kTitle[i] != ' ') {
        draw_char(glyph_for(kTitle[i]), letter_ox(i), TITLE_Y0, &kFontBig);
        return 1;
    }
    return 0;
}

/* hud_draw_subletter — the same for subtitle character i (small font); 0 for
 * a space or an index past the subtitle's end. */
static int hud_draw_subletter(int8_t i) {
    if (i >= HUD_NSUB || kSubSegs[i] == NULL) return 0;
    draw_char(kSubSegs[i], subletter_ox(i), SUBTITLE_Y0, &kFontSml);
    return 1;
}

/* Status row, left-aligned under the title's left edge:
 *   "2 PLAYERS F1 [link]   50HZ F2"   ... "ADN 2026 EDITION"
 * The subtitle starts at x=185.  backend_hud_clear_rect needs 16-px aligned
 * x/w, which is why the row starts at x=32 rather than the title's x=46.
 *
 * Mode label + link icon share one box (x 32..128) and redraw together: the
 * icon sits ~13 px after the longest text so it reads as part of "2 PLAYERS",
 * and link transitions are rare enough that redrawing the text is free.
 * The icon is a 2-player thing only: absent in 1 player, and always present
 * in 2 players — bare end caps while no peer is heard, a broken chain for a
 * poor link, a solid one for a good link. */
#define MODE_TEXT_X   32
#define MODE_TEXT_Y   SUBTITLE_Y0
#define MODE_BOX_X    32
#define MODE_BOX_W    96
#define MODE_BOX_H     8
#define LINK_X0      109    /* "2 PLAYERS F1" ends at x~96 */
#define LINK_X1      122
#define LINK_Y        37

/* Small-font HUD text. */
static void draw_small_text(const char *s, int16_t x, int16_t y) {
    lines_reset();
    draw_text(s, x, y, &kFontSml);
    hud_flush();
}

/* hud_draw_mode — redraw the mode box: the label and, in 2-player, the link
 * icon for link_state (LINK_NONE: end caps only; LINK_OK: solid chain;
 * LINK_BAD: broken chain).  Also reports the state to the text backend via
 * backend_hud_note. */
static void hud_draw_mode(bool one_player, uint8_t link_state) {
    backend_hud_clear_rect(MODE_BOX_X, MODE_TEXT_Y, MODE_BOX_W, MODE_BOX_H);
    draw_small_text(one_player ? "1 PLAYER F1" : "2 PLAYERS F1", MODE_TEXT_X, MODE_TEXT_Y);
    if (one_player) return;
    backend_hud_line(LINK_X0, LINK_Y - 2, LINK_X0, LINK_Y + 2);   /* end caps */
    backend_hud_line(LINK_X1, LINK_Y - 2, LINK_X1, LINK_Y + 2);
    if (link_state == LINK_NONE) { backend_hud_note("none"); return; }
    if (link_state == LINK_OK) {
        backend_hud_line(LINK_X0, LINK_Y, LINK_X1, LINK_Y);           /* unbroken chain */
        backend_hud_note("ok");
    } else {
        backend_hud_line(LINK_X0, LINK_Y, LINK_X0 + 4, LINK_Y);       /* broken chain */
        backend_hud_line(LINK_X1 - 4, LINK_Y, LINK_X1, LINK_Y);
        backend_hud_note("bad");
    }
}

/* Race readout, one centred row: "LAP n" left of centre, a mine icon and
 * one tick per mine left right of centre.  It sits in the empty band
 * between the HUD title block (ends y=41) and the eye-level band where
 * aliens and the ghost fly (y~100; the leading-opponent chevron is at
 * y=88), so the player reads it without moving their eyes far from the
 * action.  On the HUD plane because it changes a few times per race: drawn
 * once per change instead of every frame on a cleared plane (measured ~36k
 * cycles per cruise frame — a per-frame readout high on the screen drags the
 * plane 0/1 clear up with it; the HUD plane is never cleared per frame, so
 * its height is free).
 * Drawn as pre-rendered glyphs composed into a box (backend_hud_glyphs), not
 * lines: a change lands on a racing frame — every lap and mine drop — and
 * as lines into both buffers it cost ~65k cycles, a dropped frame each time
 * even at 50 Hz.  The two halves are 48-px boxes of their own, either side
 * of the centre word boundary, so a lap or a mine drop redraws only its
 * half: ~16k as one 96-px box, a frame over budget at 60 Hz on every lap. */
#define RACE_Y        60
#define RACE_GAP       8                  /* each side of screen centre    */
#define RACE_LAP_W    29                  /* "LAP" + space + one digit     */
#define RACE_LAP_X    (SCREEN_WIDTH / 2 - RACE_GAP - RACE_LAP_W)
#define RACE_MINE_X   (SCREEN_WIDTH / 2 + RACE_GAP)
#define RACE_TICKS_X  (RACE_MINE_X + 10)  /* after the 7-px mine icon      */
#define RACE_BOX_W    48                  /* each half                     */
#define RACE_LAP_BOX  (SCREEN_WIDTH / 2 - RACE_BOX_W)
#define RACE_MINE_BOX (SCREEN_WIDTH / 2)
_Static_assert(RACE_BOX_W <= HUD_BOX_MAX_W && RACE_LAP_BOX <= RACE_LAP_X &&
               RACE_LAP_X + RACE_LAP_W <= SCREEN_WIDTH / 2 &&
               RACE_TICKS_X + 5 * (MINES_PER_RACE - 1) < RACE_MINE_BOX + RACE_BOX_W,
               "race readout halves must fit their boxes");

/* Last lap: "LAST LAP" replaces "LAP n", in the alien plane so it pulses
 * red with the aliens (backend_alert_glyphs).  Right-aligned on "LAP n"'s
 * end would push it out of the 48-px box, so it starts at the box's left
 * edge and ends 4 px short of centre. */
#define RACE_LAST_X   RACE_LAP_BOX
#define RACE_LAST_L2  (RACE_LAST_X + 4 * FONT_SML_STEP + FONT_SML_SPACE)
_Static_assert(RACE_LAST_L2 + 2 * FONT_SML_STEP + 5 <= SCREEN_WIDTH / 2,
               "LAST LAP must end left of centre");

static void hud_draw_lap(bool show, uint8_t lap) {
    static bool alert;
    bool last = show && lap == LAPS_PER_RACE;
    if (last) {
        static const HudGlyph gl[7] = {
            { GLYPH_L, RACE_LAST_X },
            { GLYPH_A, RACE_LAST_X + FONT_SML_STEP },
            { GLYPH_S, RACE_LAST_X + 2 * FONT_SML_STEP },
            { GLYPH_T, RACE_LAST_X + 3 * FONT_SML_STEP },
            { GLYPH_L, RACE_LAST_L2 },
            { GLYPH_A, RACE_LAST_L2 + FONT_SML_STEP },
            { GLYPH_P, RACE_LAST_L2 + 2 * FONT_SML_STEP },
        };
        backend_hud_glyphs(RACE_LAP_BOX, RACE_Y, RACE_BOX_W, NULL, 0);
        backend_alert_glyphs(RACE_LAP_BOX, RACE_Y, RACE_BOX_W, gl, 7);
        alert = true;
        return;
    }
    if (alert) {
        backend_alert_glyphs(RACE_LAP_BOX, RACE_Y, RACE_BOX_W, NULL, 0);
        alert = false;
    }
    HudGlyph gl[4] = {
        { GLYPH_L, RACE_LAP_X },
        { GLYPH_A, RACE_LAP_X + FONT_SML_STEP },
        { GLYPH_P, RACE_LAP_X + 2 * FONT_SML_STEP },
        { 0,       RACE_LAP_X + 4 * FONT_SML_STEP },
    };
    _Static_assert(LAPS_PER_RACE < 10, "lap is drawn as a single digit glyph");
    gl[3].g = (uint8_t)lap;
    backend_hud_glyphs(RACE_LAP_BOX, RACE_Y, RACE_BOX_W, gl, show ? 4 : 0);
}

static void hud_draw_mines(bool show, uint8_t mines_left) {
    HudGlyph gl[1 + MINES_PER_RACE] = { { GLYPH_MINE, RACE_MINE_X } };
    uint8_t i;
    for (i = 0; i < mines_left; i++) {
        gl[1 + i].g = GLYPH_TICK;
        gl[1 + i].x = (int16_t)(RACE_TICKS_X + 5 * i);
    }
    backend_hud_glyphs(RACE_MINE_BOX, RACE_Y, RACE_BOX_W, gl,
                       show ? (uint8_t)(1 + mines_left) : 0);
}

/* hud_update_race — per-frame entry point for the race readout: hidden at
 * the gate, each half redrawn only when what it shows changes (the HUD
 * plane persists, so the steady state costs two compares). */
static void hud_update_race(bool show, uint8_t lap, uint8_t mines_left) {
    static uint8_t shown_lap, shown_mines;   /* 0 = hidden, else 0x80 | value */
    uint8_t key_lap   = show ? (uint8_t)(0x80 | lap)        : 0;
    uint8_t key_mines = show ? (uint8_t)(0x80 | mines_left) : 0;
    _Static_assert(LAPS_PER_RACE < 0x80 && MINES_PER_RACE < 0x80,
                   "readout keys pack the value under bit 7");
    if (unlikely(key_lap != shown_lap)) {
        hud_draw_lap(show, lap);
        shown_lap = key_lap;
    }
    if (unlikely(key_mines != shown_mines)) {
        hud_draw_mines(show, mines_left);
        shown_mines = key_mines;
    }
}

/* "50HZ F2" / "60HZ F2" refresh-rate indicator, after the mode box and
 * clear of the subtitle (text ends at x=173).  Redrawn only on the F2 edge
 * (see vquest.c): the toggle fires inside the IKBD interrupt handler, not
 * through gKeyState. */
#define HZ_TEXT_X   136
#define HZ_TEXT_Y   SUBTITLE_Y0
#define HZ_BOX_X    128
#define HZ_BOX_W     48
#define HZ_BOX_H      8

/* hud_draw_hz — redraw the "50HZ F2" / "60HZ F2" box for refresh rate hz. */
static void hud_draw_hz(uint8_t hz) {
    backend_hud_clear_rect(HZ_BOX_X, HZ_TEXT_Y, HZ_BOX_W, HZ_BOX_H);
    char s[8];
    s[0] = (char)('0' + hz / 10);
    s[1] = (char)('0' + hz % 10);
    s[2] = 'H'; s[3] = 'Z'; s[4] = ' '; s[5] = 'F'; s[6] = '2'; s[7] = 0;
    draw_small_text(s, HZ_TEXT_X, HZ_TEXT_Y);
}

