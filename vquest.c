#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "backend.h"
#include "serial.h"
#include "vquest.h"        /* FP_*, LUT_SIZE, PhysicsState, World, … */

#include "tuning.h"       /* gameplay/simulation tuning constants */

#include "gen_tables.h"   /* kSinQuarterOff[], kModelPairs[], kModelSingles[], kModelEdges[] (generated) */

/* VQ_PERF builds force the ascii backend's autopilot keys (hold Up+Fire) so
 * hatari cycle-headroom runs are deterministic — see perf_frames.sh.  The
 * shipping build is unaffected (PERF_KEYS folds to 0). */
#ifdef VQ_PERF
#define PERF_KEYS ((uint8_t)(KEY_UP | KEY_FIRE))
#else
#define PERF_KEYS ((uint8_t)0)
#endif

/* Autopilots (ascii backend, VQ_PERF) hold FIRE, but state_gate launches on
 * a fresh press only: main lets go of FIRE every other frame at the gate. */
#if defined(VQ_PERF) || defined(VQ_AUTOPILOT)
#define AUTOPILOT 1
#else
#define AUTOPILOT 0
#endif

/* Quarter sine wave: SIN_CHORD_SLOPE*i + kSinQuarterOff[i] (gen_tables.h),
 * 513 entries.  fastSin folds the rest in:
 *   sin[LUT_SIZE/2 - i] =  sin[i]          (mirror around pi/2)
 *   sin[LUT_SIZE/2 + i] = -sin[i]          (half-wave antisymmetry)
 * render_logo is the only caller (four lookups per frame, gate screen
 * only).  No cosine table: cos(a) = sin(a + LUT_SIZE/4), folded into
 * fastCos. */
static inline int16_t fastSin(int16_t angle) {
    uint16_t a = (uint16_t)angle & (LUT_SIZE - 1);
    uint16_t h = a & (LUT_SIZE / 2 - 1);            /* index within the half wave */
    uint16_t i = h > LUT_SIZE / 4 ? (uint16_t)(LUT_SIZE / 2 - h) : h;
    int16_t  v = S16(SIN_CHORD_SLOPE * i + kSinQuarterOff[i]);
    return (a & (LUT_SIZE / 2)) ? S16(-v) : v;      /* second half is negated */
}

/* cos(angle) = sin(angle + a quarter turn); no table of its own. */
static inline int16_t fastCos(int16_t angle) {
    return fastSin(S16W(angle + LUT_SIZE / 4));
}

/* Fixed-point multiply: (a * b) >> FP_SHIFT.
 * GCC m68k emits muls.w (~70 cycles) + asr.l #10.
 * Exact integer result — no LUT quantization error. */
static inline int16_t mul_fp(int16_t a, int16_t b) {
    /* S16, not a bare cast: every caller is documented as keeping the >>10
     * product inside int16_t, and the debug builds now hold them to it. */
    return S16(((int32_t)a * b) >> FP_SHIFT);
}

#include "render.c"    /* 3-D rendering pipeline (unity include) */
#include "physics.c"   /* game logic and state machine (unity include) */
#include "bot.c"       /* computer opponent (unity include) */
#include "race.c"      /* remote-player slot: peer or bot (unity include) */

/* ── Per-frame composition (world plane, then alien plane) ────────────────── */

/* Per-state render flags — indexed by GameState value.
 * Adding a new visual element: add a field here + one column in the table.
 * `flash` is transient (set per-frame in STATE_CRASH) so it stays in the switch.
 * The flags are read before the state step: a transition frame is still drawn
 * with the flags of the state it began in. */
typedef struct {
    bool grid, gate, finish_line, aliens, credits, remote_player, countdown;
} RenderFlags;

static const RenderFlags kStateFlags[] = {
/*                       grid   gate   finish aliens credits remote countdown */
/* STATE_CRUISE    */  { true,  false, true,  true,  false,  true,  false },
/* STATE_CRASH     */  { true,  false, false, false, false,  false, false },
/* STATE_GATE      */  { false, true,  false, false, true,   false, false },
/* STATE_COUNTDOWN */  { true,  false, true,  true,  false,  true,  true  },
};

/* Gate prompt, picked once per frame by draw_alien_plane. */
#define PROMPT_NONE  0   /* dwell not over yet, or armed and about to launch */
#define PROMPT_FIRE  1
#define PROMPT_PEER  2   /* 2 players: no live peer, or armed and the peer isn't ready */

/* draw_gate_prompt — the centred bottom prompt.  No "GET READY" step: once
 * both sides are ready the 3-2-1-GO countdown takes over immediately.
 * ("LOOKING", not "WAITING": the font has no W.) */
static void draw_gate_prompt(uint8_t prompt, bool first) {
    if (prompt == PROMPT_PEER)
        draw_text("LOOKING FOR PEER", 77, 180, &kFontMed);
    else if (prompt == PROMPT_FIRE) {
        if (first)
            draw_text("PRESS FIRE TO START", 77, 180, &kFontMed);
        else
            draw_text("PRESS FIRE", 107, 180, &kFontMed);
    }
}

/* Hand the group of gate text just appended to the backend (see
 * backend_draw_gate_text) and start the next one. */
static void gate_text_group_end(void) {
    lines_seal();
    backend_draw_gate_text(gLines, lines_count());
    lines_reset();
}

/* draw_gate_text — verdict, stats and prompt for the between-races gate
 * screen, straight into the alien plane: on the Atari, a blit of the
 * raster cached for `key` after the first frame (~110k cycles a frame
 * less).  `key` must change whenever the text does.  Runs before
 * draw_alien_plane's batch, which it leaves reset. */
static void draw_gate_text(uint16_t key, int8_t race_result, uint8_t prompt,
                           uint16_t alien_kills, uint16_t race_ticks,
                           uint16_t best_lap_ticks) {
    if (backend_gate_text_blit(key)) return;
    backend_gate_text_begin(key);
    lines_reset();
    draw_gate_prompt(prompt, race_result == RACE_NONE);
    gate_text_group_end();
    if (race_result == RACE_NONE) return;

    if (race_result == RACE_WON)
        draw_text("VICTORY", 122, 60, &kFontMed);
    else
        draw_text("DEFEAT", 127, 60, &kFontMed);
    gate_text_group_end();

    /* Race stats: race time (seconds), race kills, best lap.
     * Labels are 4-5 chars at FONT_SML_STEP=6px → 30px column, then a 6px gap,
     * then the number column.  Bottom-right corner: the only band clear of
     * the persistent HUD title (top 40 rows), the credits (x 68-256, y
     * 83-171), and the centred gate prompt (ends ~x=242).
     * Worst case row is the "TIME" fallback when no lap has completed yet,
     * ending at x=315 — the rasterizer has no clipping, so keep everything
     * under x=319. */
    {
        int16_t lbl_x = 256, num_x = 292;  /* 256 + 5 chars * 6px + 6px gap */
        int16_t row1_y = 160, row2_y = 172, row3_y = 184;
        const Font *f = &kFontSml;
        int16_t secs = S16(race_ticks / TICK_HZ);

        draw_text("TIME",  lbl_x, row1_y, f);
        draw_number(secs, num_x, row1_y, f);

        draw_text("KILLS", lbl_x, row2_y, f);
        draw_number((int16_t)alien_kills, num_x, row2_y, f);

        draw_text("BEST",  lbl_x, row3_y, f);
        if (best_lap_ticks > 0)
            draw_number(S16(best_lap_ticks / TICK_HZ), num_x, row3_y, f);
        else
            draw_text("TIME", num_x, row3_y, f);  /* no lap completed: "BEST TIME" */
    }
    gate_text_group_end();
}

/* draw_countdown_text — 3/2/1/GO overlaid on the frozen track before
 * launch (STATE_COUNTDOWN).  Four fixed phases, plain compares
 * (COUNTDOWN_FRAMES is only ever 4 steps, no divide needed).  FONT_BIG
 * glyph width 16px at x4 scale: single digit centred on x=160 at ~152, "GO"
 * (2 glyphs, span 36) at ~142. */
#define COUNTDOWN_X_DIGIT 152
#define COUNTDOWN_X_GO    142
#define COUNTDOWN_Y         80
static uint8_t countdown_phase(int16_t remaining) {
    return remaining > 3 * COUNTDOWN_STEP_FRAMES ? 0
         : remaining > 2 * COUNTDOWN_STEP_FRAMES ? 1
         : remaining > 1 * COUNTDOWN_STEP_FRAMES ? 2 : 3;
}
static void draw_countdown_text(uint8_t phase) {
    static const char kDigits[3][2] = { "3", "2", "1" };
    if (phase < 3)
        draw_text(kDigits[phase], COUNTDOWN_X_DIGIT, COUNTDOWN_Y, &kFontBig);
    else
        draw_text("GO", COUNTDOWN_X_GO, COUNTDOWN_Y, &kFontBig);
}

/* draw_lap_text — "LAP n" (or "LAST LAP" on the last lap, as on the HUD) flashed for
 * one countdown step after each lap line, same font and row as 3/2/1/GO.
 * Spans centred on x=160: "LAP n" 3*20 + 6 + 16 = 82 px at 119,
 * "LAST LAP" 6*20 + 6 + 16 = 142 px at 89.  The countdown is frozen during
 * STATE_CRASH (not drawn then), so a crash never eats the flash. */
#define LAP_TEXT_X   119
#define LAST_TEXT_X   89
static void draw_lap_text(uint8_t lap) {
    if (lap == LAPS_PER_RACE)
        draw_text("LAST LAP", LAST_TEXT_X, COUNTDOWN_Y, &kFontBig);
    else
        draw_number(lap, draw_text("LAP ", LAP_TEXT_X, COUNTDOWN_Y, &kFontBig),
                    COUNTDOWN_Y, &kFontBig);
}

/* The 3/2/1/GO or lap text, from the gate text's raster cache (see
 * draw_gate_text) under its own key: bit 15 set, so it cannot meet a gate
 * key.  Runs before the alien batch, into the cleared plane, so the cache
 * holds the text alone.  The first two frames of a key are not captured:
 * the plane still holds the gate logo's last two frames (one per buffer),
 * so it returns false and the caller draws the lines in the batch as
 * before; the third frame captures, later ones blit. */
static uint16_t gFlashPrev;   /* last frame's flash key, 0 when none */
static uint8_t  gFlashAge;    /* frames of gFlashPrev already shown, to 2 */
static bool draw_flash_text(uint16_t key, uint8_t arg) {
    bool lap = key & 0x10;
    if (key != gFlashPrev) { gFlashPrev = key; gFlashAge = 0; }
    if (gFlashAge < 2) { gFlashAge++; return false; }
    if (backend_gate_text_blit(key)) return true;
    backend_gate_text_begin(key);
    lines_reset();
    if (lap) draw_lap_text(arg);
    else     draw_countdown_text(arg);
    gate_text_group_end();
    return true;
}

/* Debug overlay (D key): toggled in main, drawn in draw_world_plane (grid
 * plane, blue) so it reads distinctly from the alien-plane HUD readouts. */
static bool     gDebugOverlay;
static uint16_t gDebugLines;   /* lines of the batches drawn after the overlay
                                 * (finish line, alien plane) in the PREVIOUS
                                 * frame: draw_world_plane, where the overlay
                                 * lives, runs first and each batch resets the
                                 * shared buffer.  Added to the current frame's
                                 * own line count for the 'N' readout so it
                                 * reports a whole-frame total (minus the gate
                                 * credits, a batch of their own) */

/* Debug overlay (D key): label + signed value pairs.  draw_number renders
 * nothing for negative input, so the sign is a one-seg glyph here; values
 * shown must already be < 32768 in magnitude.  Also forwarded verbatim to
 * backend_debug_item(), a no-op everywhere except the ascii backend, which
 * prints it as a "DBG label val" line so tests can read internal state
 * without parsing rendered glyph coordinates. */
static const Seg kSegMinus[] = { { 0,4, 3,4 }, { -1,0, 0,0 } };

static int16_t dbg_item(char label, int16_t val, int16_t x, int16_t y)
{
    char s[2] = { label, 0 };
    backend_debug_item(label, val);
    draw_text(s, x, y, &kFontSml);
    x = S16(x + FONT_SML_STEP);
    if (val < 0) {
        font_draw(kSegMinus, x, y, &kFontSml);
        x = S16(x + FONT_SML_STEP);
        val = S16(-val);
    }
    return S16(draw_number(val, x, y, &kFontSml) + FONT_SML_STEP);
}

/* draw_credits — the gate credits, into the plane backend_clear() just
 * wiped (see backend_credits_blit): after the first gate frame, a blit. */
static void draw_credits(void)
{
    if (backend_credits_blit()) return;
    lines_reset();
    credits_render();
    lines_seal();
    backend_draw_credits(gLines, lines_count());
}

/* draw_world_plane — plane 0 for this frame: the gate credits, the grid, the
 * debug overlay, then the finish line and arch as their own alien-coloured
 * batch (backend_draw_axis_lines).  gDebugLines carries the axis batch's line
 * count over to the overlay's 'N' readout on the next frame. */
static inline void draw_world_plane(const RenderFlags *rf, const World *w,
                                    const RaceState *rs, GameState state)
{
    if (unlikely(rf->credits)) draw_credits();
    lines_reset();
    render_grid(rf->grid, w->z_phase, w->ps.cam_x);
    if (gDebugOverlay) {
        /* Labels are unique so the ascii DBG lines are unambiguous.  'X'
         * has no glyph (draw.c never draws J/W/X) — 'C' (cam-x) stands in
         * for it; the peer's sector and speed are 'A' and 'V' since ours own
         * 'L' and 'Z' ('S' is our state).  A '\n' starts the next row.  'N' is read as it is
         * drawn: the line count so far, overlay glyphs included.
         * Wire health, real-hardware triage (see serial.h): P climbing with
         * B and E at zero is a clean link; B climbing means received bytes
         * are being lost (MFP overrun / iorec full), E climbing means they
         * arrive corrupted (cable, ground, length).  V is the dead-reckoned
         * peer speed, non-zero whenever the ghost is being extrapolated.
         * One table, one dbg_item call: 14 calls cost ~110 B more. */
        static const char kDbgLabels[] = "SLZCF\nRADIPN\nBEV";
        const int16_t v[] = {
            (int16_t)state, (int16_t)w->sector, w->cam_zspeed, w->ps.cam_x,
            w->finish_dist,
            (int16_t)rs->remote.state, (int16_t)rs->remote.sector, rs->peer_rel_z,
            rs->remote_idle, S16(rs->rx_count % 10000), 0 /* N */,
            S16(gSerialShort % 10000), S16(gSerialBadSum % 10000), rs->peer_speed,
        };
        _Static_assert(sizeof(v) / sizeof(v[0]) == sizeof(kDbgLabels) - 1 - 2,
                       "one value per label");
        const char    *c   = kDbgLabels;
        const int16_t *val = v;
        int16_t x = 8, y = 44;
        for (; *c; c++) {
            if (*c == '\n') { x = 8; y = S16(y + 10); continue; }
            x = dbg_item(*c, *c == 'N' ? S16(lines_count() + gDebugLines) : *val, x, y);
            val++;
        }
    }
    lines_seal();
    backend_draw_lines(gLines, lines_count());

    /* The finish line and its gates: alien-coloured, but a batch of their
     * own (see backend_draw_axis_lines). */
    lines_reset();
    {
        bool lap_line = rf->finish_line && sector_ends_lap(w->sector);
        render_finish_line(lap_line, w->finish_dist, w->ps.cam_x);
        render_finish_arch(lap_line, w->finish_dist, w->ps.cam_x);
    }
    uint16_t n = lines_count();
    gDebugLines = n;
    if (n) {
        lines_seal();
        backend_draw_axis_lines(gLines, n);
    }
}

/* draw_alien_plane — plane 1 for this frame: the gate text or 3/2/1/GO or
 * lap flash text (cached rasters), then one batch: the logo, aliens and
 * missiles, mines, then the remote player (ghost, its missiles, opponent
 * marker) in the yellow/purple tail slice (backend_draw_remote_lines). */
static inline void draw_alien_plane(const RenderFlags *rf, const World *w,
                                    const RaceState *rs)
{
    int16_t cam_x = w->ps.cam_x;
    int i;
    uint16_t remote_start;
    uint16_t fkey = 0;   /* flash text key, if it is to be drawn in the batch */
    uint8_t  farg = 0;
    if (unlikely(rf->gate)) {
        uint8_t prompt =
            w->gate_timer > 0                                   ? PROMPT_NONE
          : !rs->bot_enabled && (!rs->remote_live || w->gate_ready) ? PROMPT_PEER
          : w->gate_ready                                       ? PROMPT_NONE
          :                                                       PROMPT_FIRE;
        /* round counts races, so it names this gate's verdict and stats;
         * the prompt is the one part that changes during a gate. */
        _Static_assert(RACE_LOST < 4 && PROMPT_PEER < 4, "gate text key packs 2+2 bits");
        uint16_t key = U16W(((uint16_t)w->round << 4) | ((uint16_t)w->race_result << 2) | prompt);
        draw_gate_text(key, w->race_result, prompt, w->alien_kills,
                       w->race_ticks, w->best_lap_ticks);
    }
    if (unlikely(rf->countdown)) {
        farg = countdown_phase(w->countdown_timer);
        fkey = U16W(0x8000 | farg);
    } else if (unlikely(w->lap_flash) && rf->aliens) {
        farg = sector_lap(w->sector);
        fkey = U16W(0x8010 | farg);
    }
    if (likely(!fkey)) gFlashPrev = 0;
    else if (draw_flash_text(fkey, farg)) fkey = 0;   /* else: inline below */
    lines_reset();
    if (unlikely(rf->gate)) render_logo(w->angleY, w->angleX);
    if (likely(rf->aliens)) {
        for (i = 0; i < ALIEN_COUNT; i++)
            if (w->aliens.alive[i]) draw_alien(w->aliens.x[i], w->aliens.z[i], cam_x);
        for (i = 0; i < MISSILE_COUNT; i++)
            if (w->missiles.alive[i]) draw_missile(w->missiles.vis_z[i]);
    }
    /* 3/2/1/GO or lap text not (yet) cached, see draw_flash_text.  The
     * lap/mine readout is not drawn here: it lives on the HUD plane
     * (hud_draw_race, redrawn by main() only when it changes). */
    if (unlikely(fkey)) {
        if (fkey & 0x10) draw_lap_text(farg);
        else             draw_countdown_text(farg);
    }

    /* Opponent-coloured tail slice: logo caption, mines, ghost triangle,
     * peer missiles and the opponent alignment/range gauge must stay last in
     * the batch.  The slice is re-drawn into plane 0 below so its pixels
     * read as index 3 (planes 0+1, the opponent's glow — yellow vs the bot,
     * purple over serial) instead of the alien colour.  The shared
     * x0 == 0 sentinel terminates both the full batch and the slice.  mymines
     * are never drawn (always behind the camera); only incoming mines are a
     * hazard to render. */
    remote_start = lines_count();
    render_logo_caption(rf->gate);
    /* Opponent alignment/range gauge — a chevron that slides to show the
     * opponent's lateral offset, above the horizon (leader) or bottom (chaser),
     * with the range in world units.  Coloured like the opponent (this slice) so the gauge matches
     * who you're racing.  Shown only while the opponent is racing (not
     * during the 3/2/1/GO countdown, where its lap/progress are last race's
     * and rel_depth saturates to a bogus 30), and hidden while the ghost
     * itself is on screen: the gauge stands in for an opponent you cannot
     * see. */
    if (rf->remote_player && rs->remote_live && rs->peer_rel_z != 0 &&
        (rs->remote.state == RS_CRUISE || rs->remote.state == RS_DEAD) &&
        !rs->ghost_show) {
        bool ahead = (rs->peer_rel_z > 0);
        int16_t dist = S16((ahead ? rs->peer_rel_z : S16(-rs->peer_rel_z)) / FP_ONE);
        draw_opponent_marker(S16(rs->remote.cam_x - cam_x), dist, ahead);
    }
    if (likely(rf->aliens))
        for (i = 0; i < MINE_COUNT; i++)
            if (w->mines.alive[i]) draw_mine(w->mines.x[i], w->mines.z[i], cam_x);
    if (rs->ghost_show)
        draw_remote_player(rs->remote.cam_x, rs->ghost_z, cam_x);
    if (likely(rf->remote_player))
        for (i = 0; i < MISSILE_COUNT; i++)
            if (rs->rmissiles.alive[i])
                draw_remote_missile(rs->rmissiles.x[i], rs->rmissiles.z[i], cam_x);
    gDebugLines = U16W(gDebugLines + lines_count());
    lines_seal();
    backend_draw_alien_lines(gLines, lines_count());
    /* Even with an empty slice: it also sets the opponent colour, which the
     * marker's Atari glyph blits need. */
    backend_draw_remote_lines(gLines + remote_start,
                              (int)(lines_count() - remote_start),
                              rs->bot_enabled);
}

/* intro_run — reveal title + subtitle one letter at a time; any key skips.
 *
 * Credits live on the grid plane (plane 0, blue).  On Atari the display is
 * double-buffered: we draw credits to the current drawing buffer, present
 * (swap), then draw again so both physical buffers carry the credits.
 * After that the intro loop just calls backend_present() — no backend_clear()
 * — so plane 0 is never wiped and the credits persist without any redraw.
 * HUD letters (plane 2, green) use backend_hud_line() which draws directly
 * into both buffers on Atari and draws immediately on SDL, so they too
 * accumulate without a clear cycle.
 * The game then opens on the gate, which keeps the credits (draw_credits)
 * until the first launch. */
#define INTRO_LETTER_FRAMES 6
#define INTRO_NSTEPS (HUD_NCHARS > HUD_NSUB ? HUD_NCHARS : HUD_NSUB)
static void intro_run(const RaceState *rs)
{
    int8_t k = 0;
    bool skip = false;

    /* Draw credits into plane 0 of both buffers. */
    lines_reset();
    credits_render();
    lines_seal();
    backend_clear();
    backend_draw_lines(gLines, lines_count());
    backend_present();                           /* swap: other buffer is now drawing */
    backend_draw_lines(gLines, lines_count());         /* same credits into the other buffer */

    backend_hud_begin();
    hud_draw_mode(rs->bot_enabled, rs->link_state);
    hud_draw_hz(backend_get_hz());
    while (k < INTRO_NSTEPS) {
        int8_t j;
        int drew = 0;
        if (k < HUD_NCHARS)     drew |= hud_draw_letter(k);
        if (k < HUD_NSUB)       drew |= hud_draw_subletter(k);
        k++;
        if (!drew || skip) continue;    /* both are spaces, or already skipping: no pause */
        for (j = 0; j < INTRO_LETTER_FRAMES; j++) {
            backend_present();
            /* Any key (including ESC) stops the pauses; remaining
             * letters still draw, just without the per-letter dwell. */
            if (backend_get_keys() != 0) { skip = true; break; }
        }
    }
}

/* on_state_edges — the per-transition work (stun timer, sounds, the peer
 * FINISHED latch), run once all of this frame's state changes are in. */
static void on_state_edges(World *w, RaceState *rs, GameState prev, GameState state)
{
    static int snd_slot = -1;   /* last slot passed to backend_snd_switch;
                                 * -1 = none yet (SND_INTRO still playing) */
    /* crash_timer <= 0 with state CRASH: state_crash ended the stun this
     * frame and a bot missile or peer KILL set CRASH again — a fresh hit
     * even though prev is CRASH too. */
    if (unlikely(state == STATE_CRASH &&
                 (prev != STATE_CRASH || w->crash_timer <= 0))) {
        w->crash_timer = STUN_FRAMES;     /* stun: fixed length, music keeps
                                           * playing — hit sfx only */
        backend_snd_sfx(SND_ENMYHIT);
    }
    if (unlikely(state == STATE_GATE && prev == STATE_CRUISE)) {
        /* Race over: DEFEAT jingle (plays once, then the backend chains to
         * the intro theme), or straight to the intro theme on a win. */
        snd_slot = w->race_result == RACE_LOST ? SND_GAMEOVER : SND_INTRO;
        backend_snd_switch(snd_slot);
    }
    if (unlikely(state == STATE_COUNTDOWN && prev == STATE_GATE)) {
        /* The launch edge (race_start() just ran).  GATE always goes through
         * COUNTDOWN, never straight to CRUISE, so this is the edge that must
         * clear the peer FINISHED latch — or every race after the first is
         * lost on the spot. */
        race_finish_reset(rs);
        /* backend_snd_switch always restarts its track from frame 0, so
         * gating on the last-switched slot avoids an audible restart of
         * the main theme when it is already playing. */
        if (snd_slot != SND_MAIN) { backend_snd_switch(SND_MAIN); snd_slot = SND_MAIN; }
        backend_snd_sfx(SND_FIRE);
    }
}

/* main — argv: [min_frame max_frame send_path recv_path nobot [hz]].  The
 * frame limits (0 = none) bound a run for the ascii log and tests, which only
 * print frames in [min, max]; the paths name the serial send/receive pipes
 * or files (unused on TOS); "nobot" boots in 2 players with the peerless
 * test escape; hz (VQ_PERF builds only) forces 50 or 60. */
int main(int argc, char *argv[]) {
    uint16_t min_frame = 0;
    uint16_t max_frame = 0;   /* 0 = no limit (replaces a -1 marker) */
    World w = {
        .ps         = { CAM_X_INIT, 0, 0 },
        .cam_zspeed = CAM_ZSPEED_BASE,
        .round      = 1,
        .sector     = 1,   /* race_update's rel_depth() runs even at the gate,
                             * before the first race_start(); every other field
                             * not named here starts at zero/dead: RACE_NONE,
                             * parity 0, not ready */
    };
    RaceState rs;                  /* remote (peer/bot) slot — see race.c */
    GameState state = STATE_GATE;

    if (argc >= 2) min_frame = (uint16_t)atoi(argv[1]);
    if (argc >= 3) max_frame = (uint16_t)atoi(argv[2]);
    /* Boots in 1 player (bot).  "nobot" boots in 2 players with the
     * test-only peerless gate escape — used by the deterministic race-mode
     * tests (env vars don't survive hatari). */
    race_init(&rs, !(argc >= 6 && strcmp(argv[5], "nobot") == 0));
#ifdef VQ_PERF
    if (argc >= 7) gPerfHz = (uint8_t)atoi(argv[6]);   /* 50 or 60 */
#endif

    backend_init();
    serial_init(argc >= 4 ? argv[3] : NULL, argc >= 5 ? argv[4] : NULL);

    intro_run(&rs);

    for (;;) {
        uint8_t keys = backend_get_keys() | PERF_KEYS;
        if (AUTOPILOT && state == STATE_GATE && (w.prev_keys & KEY_FIRE))
            keys = (uint8_t)(keys & ~KEY_FIRE);
        if ((keys & KEY_DEBUG) && !(w.prev_keys & KEY_DEBUG))
            gDebugOverlay = !gDebugOverlay;
        /* F1 picks 1 or 2 players at the gate; the race then sticks to it.
         * A switch disarms FIRE: a press made while LOOKING FOR PEER must not
         * carry over and launch the other mode behind the player's back. */
        if (unlikely((keys & KEY_MODE) && !(w.prev_keys & KEY_MODE) &&
                     state == STATE_GATE)) {
            race_set_mode(&rs, !rs.bot_enabled);
            w.gate_ready = false;
            hud_draw_mode(rs.bot_enabled, rs.link_state);
        }
        if (keys & KEY_QUIT) break;
        if (unlikely(max_frame != 0 && w.frame > max_frame)) break;

        if (unlikely(backend_hz_changed())) hud_draw_hz(backend_get_hz());

        /* Grid always scrolls */
        w.z_phase = S16(w.z_phase + w.cam_zspeed);
        if (w.z_phase >= GRID_ZSTEP) w.z_phase = S16(w.z_phase - GRID_ZSTEP);

        bool flash   = false;
        bool fired   = false;
        bool dropped = false;
        /* Taken before the state step: a transition frame is still drawn
         * with the flags of the state it began in, the new state's apply
         * from the next frame. */
        const RenderFlags *rf = &kStateFlags[state];

        GameState prev_state = state;
        switch (state) {
        case STATE_CRUISE: {
            Opponent opp = { rs.remote.cam_x, rs.peer_rel_z, rs.remote_live,
                             rs.peer_finished };
            state = state_cruise(&w, &fired, &dropped, keys, &opp);
            break;
        }
        case STATE_CRASH:     state = state_crash(&w, &flash);                          break;
        case STATE_GATE:      state = state_gate(&w, keys, rs.peer_gate_ok);            break;
        case STATE_COUNTDOWN: state = state_countdown(&w);                              break;
        }
        /* rs's fields above are last frame's — one frame of handshake skew is
         * fine and already absorbed by the RS_CRUISE clause of peer_gate_ok. */

        /* Alien contact: live alien crossing z=0 within PLAYER_HIT_TOL → crash */
        if (unlikely(state == STATE_CRUISE && alien_hit_player(&w))) {
            state = STATE_CRASH;
        }

        /* The race is over: missiles still in flight would go on killing
         * the frozen aliens behind the result screen — a kill the gate
         * stats may already show without, and a hit sfx over the verdict. */
        if (unlikely(state == STATE_GATE && prev_state == STATE_CRUISE)) {
            missiles_clear(&w.missiles);
            missiles_clear(&rs.rmissiles);
        }

        /* Safety clamp (see CAM_X_LIMIT).  Clamped before the wire too: the
         * 14-bit packet field relies on it. */
        w.ps.cam_x = clamp16(w.ps.cam_x, CAM_X_LIMIT);

        /* Advance the player's own missiles (alien collisions) every frame. */
        update_missiles(w.cam_zspeed, &w.missiles, &w.aliens, &w.alien_kills);

        /* Remote (peer/bot) slot: state, peer missiles, kills, beacon, ghost.
         * player_won is true only on the CRUISE->GATE edge where we just
         * crossed the line first — it forces the bot to lose its lap
         * immediately instead of racing on to its own finish line (a real
         * peer applies the mirror-image peer_finished check on their own
         * machine and needs no such push). */
        bool player_won = state == STATE_GATE && prev_state == STATE_CRUISE &&
                           w.race_result == RACE_WON;
        race_update(&rs, &state, rf->remote_player, &w, fired, dropped, player_won);
        if (unlikely(rs.link_changed)) hud_draw_mode(rs.bot_enabled, rs.link_state);

        apply_speed_modifiers(&w, &rs, state);

        /* Last: a crash can come from the state machine, an alien, or the
         * peer's KILL — all of the above. */
        on_state_edges(&w, &rs, prev_state, state);

        if (unlikely(w.lap_flash) && state != STATE_CRASH) w.lap_flash--;
        hud_update_race(state != STATE_GATE, sector_lap(w.sector), w.mines_left);

        backend_set_flash(flash);
        w.prev_keys = keys;
        w.frame++;
        if (unlikely(w.frame < min_frame)) continue;
        backend_clear();
        draw_world_plane(rf, &w, &rs, state);
        draw_alien_plane(rf, &w, &rs);
#ifdef VQ_PERF
        gPerfBucket = (uint8_t)state;   /* cost this frame under its GameState */
#endif
        backend_present();
    }

    serial_cleanup();
    backend_cleanup();
    return 0;
}
