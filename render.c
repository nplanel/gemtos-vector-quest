/* render.c — 3-D rendering pipeline for vquest.
 * Unity-included from vquest.c (not a separate TU).
 * Requires: FP_SHIFT/FP_ONE/mul_fp/fastSin/fastCos from vquest.c preamble,
 *           game constants (#defines) defined before this include.        */

/* Model data is baked pre-scaled into kModelPairs / kModelSingles / kModelEdges by the host
 * generator (gen_tables.c) — no float, no malloc. */
#define NUM_VERTICES MODEL_NUM_VERTICES
#define NUM_EDGES    MODEL_NUM_EDGES
/* The caption glyph segments are the model's last MODEL_CAPTION_EDGES entries
 * (gen_dna_helix.py appends them after strands and rungs): render_logo draws
 * the helix body, render_logo_caption the caption, so vquest.c can place the
 * caption in the yellow tail slice (planes 0+1 -> index 3). */
#define LOGO_HELIX_EDGES (NUM_EDGES - MODEL_CAPTION_EDGES)
static Point2D gProjVerts[NUM_VERTICES];

/* ── Camera / projection ──────────────────────────────────────────────────── */
#define FOCAL        128       /* focal length (2^7); gives ~102° HFOV; power-of-2
                                * so val*FOCAL == val<<7, avoiding muls on m68k   */

/* ── Alien enemies: on-screen size and the reciprocal-safety z floor ────── */
/* Hit tolerance is computed per-collision to match the alien's visual half-width:
 * aim_tol = max(ALIEN_SCALE_W, ALIEN_MIN_PIX * z) / FOCAL  (world units)
 * This equals ALIEN_SCALE_W/FOCAL = 48 for close aliens (z ≤ 2048) and grows
 * proportionally for distant ones where ALIEN_MIN_PIX clamps the pixel size. */
#define ALIEN_SCALE_W  (6 * FP_ONE)              /* screen half-width  at z=FP_ONE   */
#define ALIEN_MIN_PIX  3                          /* min half-size (far away)         */
/* Minimum z for draw_alien reciprocal safety: focal_rcp = FOCAL*FP_ONE/z (int16_t).
 * mul_fp(focal_rcp, max_wx_diff) must fit int16_t: an alien's x is within
 * ±ALIEN_DRIFT_X_LIMIT (4608) and ours within ±CAM_X_LIMIT (6144), so
 * max|(wx-cam_x)| = 10752 and focal_rcp ≤ 32767*1024/10752 = 3120 → z ≥ 42
 * (focal_rcp 3120, mul_fp 32760).
 * Also hw = mul_fp(focal_rcp, ALIEN_SCALE_W)>>7: 3120*6144>>10>>7 = 146, well within range. */
#define ALIEN_ZMIN     ((int16_t)42)
_Static_assert(ALIEN_DRIFT_X_LIMIT + CAM_X_LIMIT == 10752,
               "re-derive ALIEN_ZMIN for the new lateral limits");

/* ── Missiles (MISSILE_COUNT lives in vquest.h with MissileSet) ──────────── */
#define MISSILE_GUN_SEP  20   /* screen-space half-separation of the two cannons */
/* Bolts are drawn from the missile's render-only vis_z (MissileSet), never
 * its physics z: at 3× cam_zspeed the physics z crosses the whole grid in
 * ~2 frames, so anything tied to it is either an invisible blip (windowed
 * segment) or a static full-length laser (gun-anchored beam).  vis_z advances at a fixed rate per frame, so the bolt's
 * flight looks identical at any cam_zspeed. */

/* ── Mines and peer missiles: the reciprocal-safety z floor ─────────────── */
/* 48, NOT ALIEN_ZMIN=42 — a mine's or peer missile's x is the PEER's cam_x,
 * so with both racers clamped to opposite ±CAM_X_LIMIT extremes the lateral
 * mul spans +/-12288, not draw_alien's +/-10752: at z=42,
 * mul_fp(3120, 12288) = 37440 overflows int16_t; at z=48,
 * mul_fp(2730, 12288) = 32760 just fits. */
#define PEER_X_ZMIN    ((int16_t)48)

/* ── Perspective ground grid (world units; FP_ONE = 1.0 unit) ────────────── */
/*
 * Projection:  screen_x = 160 + wx*FOCAL/z_rel
 *              screen_y = 100 + CRUISE_ALT*FOCAL/z_rel   (horizon at y=100)
 *
 * Horizontal lines tile by wrapping their z_rel with z_phase each frame.
 * Vertical lines span GRID_ZNEAR..GRID_ZFAR unchanged (converge to VP).
 */
#define GRID_ZNEAR   ((int16_t)(FP_ONE / 2))   /* 0.5 units — near clip         */
#define GRID_ZFAR    ((int16_t)(8 * FP_ONE))   /* 8.0 units — far edge          */
#define GRID_ZSTEP   ((int16_t)(FP_ONE))        /* 1.0 unit between Z rows       */
#define GRID_ZDIVS   7                           /* 8 horizontal lines            */
#define GRID_XHALF   ((int16_t)(5 * FP_ONE))   /* ±5 units wide                 */
#define GRID_XDIVS   10                          /* 11 vertical lines             */
#define GRID_XSTEP   ((int16_t)(FP_ONE))        /* 1.0 unit column spacing       */


#define SCREEN_WIDTH_HALF  (SCREEN_WIDTH  / 2)
#define SCREEN_HEIGHT_HALF (SCREEN_HEIGHT / 2)

/* gLines / lines_count() / append_line live in draw.c (unity-included by main_*.c). */

/*
 * ALL endpoints must be clamped to [1,319] x [1,199] before calling
 * backend_draw_lines: the Atari SegmentedLine assembly takes unsigned
 * short coordinates — passing negative values causes an address error.
 */
#define SC_X0   1
#define SC_X1 319
#define SC_Y0   1
#define SC_Y1 199

#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

/*
 * divs16 — force the m68k hardware divs.w instruction (32÷16→16).
 * CALLER MUST ENSURE the quotient fits in int16_t.  NOTE: divs.w does NOT
 * trap on quotient overflow — it sets the V flag and leaves a garbage low
 * word (only division by zero traps).  Safety therefore rests entirely on the
 * caller's bound plus the CLAMP at each call site; the assert catches
 * violations in debug builds on all targets.
 *
 * Reciprocal idiom — when multiple quantities share the same z denominator:
 *   int16_t rcp = divs16((int32_t)SCALE << FP_SHIFT, z);  // one div
 *   int16_t a   = mul_fp(rcp, A);   // one muls.w replaces a divs.w
 *   int16_t b   = mul_fp(rcp, B);   // …and another
 * Constraint: SCALE*FP_ONE/z_min must fit in int16_t for the chosen SCALE.
 */
static inline int16_t divs16(int32_t num, int16_t den) {
    assert(num / den >= -32768 && num / den <= 32767);
#ifdef __m68k__
    __asm__("divs.w %1,%0" : "+d"(num) : "dmi"(den));
    return (int16_t)num;   /* quotient in low word after divs */
#else
    return (int16_t)(num / den);
#endif
}

/* Minimum z_rel that keeps the horizontal-line reciprocal computation within
 * int16_t bounds.  focal_rcp = FOCAL*FP_ONE/z_rel (one divs16); then
 * x_off = mul_fp(focal_rcp, GRID_XHALF) = FOCAL*GRID_XHALF/z_rel.
 * At z_rel=20: FOCAL*FP_ONE/20 = 6554 → mul_fp(6554,5120)>>10 = 32770 overflows.
 * At z_rel=21: FOCAL*FP_ONE/21 = 6241 → mul_fp(6241,5120)>>10 = 31202 fits.
 * Visually identical — line already clamps to screen edges at this near. */
#define HLINE_ZMIN ((int16_t)21)

/* render_grid's columns divide by the camera height: a power of two makes
 * it a shift. */
_Static_assert((CRUISE_ALT & (CRUISE_ALT - 1)) == 0, "CRUISE_ALT must be a power of two");

static void render_grid(bool enabled, int16_t z_phase, int16_t cam_x) {
    if (unlikely(!enabled)) return;
    unsigned int i;
    int16_t z_wrap = (int16_t)((GRID_ZDIVS + 1) * GRID_ZSTEP);
    /* 2-3 of the rows always project below the screen and would each be a
     * line clamped to y = SC_Y1.  Those clamped rows always overlap
     * (brute-forced over every cam_x / z_phase with this exact integer
     * math), so one line over their union is pixel-identical and saves the
     * rasterizer 1-2 lines per frame. */
    int16_t bx0 = SC_X1, bx1 = SC_X0 - 1;

    for (i = 0; i < (unsigned int)(GRID_ZDIVS + 1); i++) {
        /* Row i sits at world z = GRID_ZNEAR + i*GRID_ZSTEP; no stored array. */
        int16_t z_rel = S16((int16_t)(GRID_ZNEAR + i * GRID_ZSTEP) - z_phase);
        if (z_rel <= 0) z_rel += z_wrap;
        if (z_rel < HLINE_ZMIN) z_rel = HLINE_ZMIN;
        /* focal_rcp = FOCAL*FP_ONE/z_rel (max 6241 at z=21, fits int16_t).
         * Two muls replace two divs; see reciprocal idiom note at divs16(). */
        int16_t focal_rcp = divs16((int32_t)FOCAL << FP_SHIFT, z_rel);
        int16_t x_off     = S16(focal_rcp * (GRID_XHALF / FP_ONE));   /* = mul_fp(focal_rcp, GRID_XHALF) */
        /* Both the vanishing-point shift and the endpoint sums leave int16_t
         * range at the near clamp — at z_rel = HLINE_ZMIN, x_off alone is
         * 31205, so 160 - vp_shift - x_off wraps for any |cam_x| > ~283.
         * Under -mshort that wrap flipped the nearest grid row to the opposite
         * screen edge, i.e. the bottom row vanished for a frame (fires within
         * ~90 frames of cruise; see the S16 check in narrow.h).  Kept at 32
         * bits until after the clamp: 8 rows/frame, a few cycles each. */
        int32_t vp_shift  = ((int32_t)focal_rcp * cam_x) >> FP_SHIFT;
        int32_t xc        = (int32_t)SCREEN_WIDTH_HALF - vp_shift;
        int16_t y         = S16(SCREEN_HEIGHT_HALF + mul_fp(focal_rcp, CRUISE_ALT));
        int16_t x0        = S16(CLAMP(xc - x_off, SC_X0, SC_X1));
        int16_t x1        = S16(CLAMP(xc + x_off, SC_X0, SC_X1));
        if (y >= SC_Y1) {
            if (x0 < bx0) bx0 = x0;
            if (x1 > bx1) bx1 = x1;
            continue;
        }
        append_line(x0, y, x1, y);   /* y in [100, SC_Y1): on-screen */
    }
    if (bx0 <= bx1) append_line(bx0, SC_Y1, bx1, SC_Y1);

    {
        /* Columns: world x = -GRID_XHALF + n*GRID_XSTEP, from y_far (z =
         * GRID_ZFAR) down to the screen.  With the camera height fixed, the
         * point where a column leaves the bottom edge has the exact
         * projection x = 160 + dx*(SC_Y1-100)/CRUISE_ALT, dx = wx - cam_x: a
         * running numerator, no divide.  Only a column that leaves through
         * a side edge first needs one (the y where it crosses that edge). */
        int16_t dx    = S16(-GRID_XHALF - cam_x);       /* |dx| <= 11264 */
        int32_t num_b = (int32_t)dx * (SC_Y1 - SCREEN_HEIGHT_HALF);
        int16_t y_far = S16(SCREEN_HEIGHT_HALF + (int32_t)CRUISE_ALT * FOCAL / GRID_ZFAR);
        int16_t x_far = S16(SCREEN_WIDTH_HALF + (dx >> 6));   /* FOCAL/GRID_ZFAR */
        _Static_assert(FOCAL * 64 == GRID_ZFAR && GRID_XSTEP % 64 == 0,
                       "x_far steps exactly GRID_XSTEP/64 per column");
        for (i = 0; i < (unsigned int)(GRID_XDIVS + 1); i++,
             num_b += (int32_t)GRID_XSTEP * (SC_Y1 - SCREEN_HEIGHT_HALF),
             x_far = S16(x_far + GRID_XSTEP / 64), dx = S16(dx + GRID_XSTEP)) {
            int32_t x_b;
            /* x_far off-screen: the whole column is (it only spreads out
             * toward the camera).  SegmentedLine has no clipping. */
            if (x_far < SC_X0 || x_far > SC_X1) continue;
            x_b = SCREEN_WIDTH_HALF + num_b / CRUISE_ALT;
            if (x_b >= SC_X0 && x_b <= SC_X1) {
                append_line(S16(x_b), SC_Y1, x_far, y_far);
            } else {
                int16_t edge = x_b < SC_X0 ? SC_X0 : SC_X1;
                /* y where the column meets x = edge: 100 + CRUISE_ALT*(edge-160)/dx */
                int16_t y_e = S16(SCREEN_HEIGHT_HALF +
                    divs16((int32_t)CRUISE_ALT * (edge - SCREEN_WIDTH_HALF), dx));
                append_line(edge, CLAMP(y_e, y_far, SC_Y1), x_far, y_far);
            }
        }
    }
}

/* Append logo edges [first, last) from the projected vertices.  No clamps:
 * gen_tables.c bounds every vertex norm to MODEL_MAX_NORM, and a rotation
 * keeps each axis under the norm, so the logo stays within
 * MODEL_MAX_NORM/32 px of the screen centre. */
_Static_assert(MODEL_MAX_NORM / 32 < SCREEN_HEIGHT_HALF - SC_Y0,
               "the logo must fit the screen unclamped");
static void append_logo_edges(unsigned first, unsigned last) {
    const uint8_t (*e)[2] = &kModelEdges[first];
    const char *pv = (const char *)gProjVerts;
    Line    *l = gLineEnd;
    int16_t  ymin = gLinesYMin, ymax = gLinesYMax;
    unsigned n = last - first;
    /* Not append_line: an edge is two 4-byte point copies (move.l), and
     * one capacity test covers the run — ~9k cycles a gate frame less.
     * The y range stays per edge: tracked per vertex in render_logo's loops
     * instead, it ran them out of registers (+40k). */
    _Static_assert(sizeof(Point2D) == 4, "the << 2 below is the slot's byte offset");
    assert(lines_count() + n <= MAX_DRAW_LINES);
    if (unlikely(n > (unsigned)(gLines + MAX_DRAW_LINES - l))) return;
    for (; n; n--, e++, l++) {
        int16_t lo, hi;
        l->p0 = *(const Point2D *)(pv + (int16_t)((*e)[0] << 2));
        l->p1 = *(const Point2D *)(pv + (int16_t)((*e)[1] << 2));
        lo = l->p0.y; hi = l->p1.y;
        if (lo > hi) { lo = l->p1.y; hi = l->p0.y; }
        if (lo < ymin) ymin = lo;
        if (hi > ymax) ymax = hi;
    }
    gLineEnd   = l;
    gLinesYMin = ymin;
    gLinesYMax = ymax;
}

/* Logo spin at the gate, in fastSin steps per frame (LUT_SIZE = one turn):
 * ~0.16 rad/frame about Y, ~-0.13 about X. */
#define LOGO_SPIN_Y   51
#define LOGO_SPIN_X  (-42)

/* Rotate every vertex about Y then X and project it orthographically along
 * the camera z axis, 32 px per FP_ONE unit (no z term: the rotation is
 * rigid, so one would only shear the model as it turns end-on).  Expanded,
 *   x' = x*cosY + z*sinY
 *   y' = y*cosX + z*(cosY*sinX) - x*(sinY*sinX)
 * is five multiplies with the two products hoisted, summed at 32 bits and
 * shifted once.  The trig terms are pre-doubled so the FP_SHIFT+5 = 15-bit
 * shift is a 16-bit one, a swap: (v*2c) >> 16 == (v*c) >> 15.
 * Most vertices come in pairs sharing x (kModelPairs, see gen_tables.c),
 * so the two x products are made once per pair: 8 multiplies for two
 * vertices, not 10; the rest (kModelSingles) take 5.  Out of line: one call per gate frame, and inlined
 * into main() it reshuffled main's registers at ~0.4k cycles a frame in
 * every other state (measured with make perf). */
typedef struct {
    int16_t cy2, sy2, cx2, cysx2;
} LogoTrig;

static inline void project_logo_vertex(Point2D *p, const LogoTrig *t,
                                       int32_t xc, int32_t xs,
                                       int16_t y, int16_t z)
{
    p->x = S16(SCREEN_WIDTH_HALF  + (int16_t)((xc + (int32_t)z * t->sy2) >> 16));
    p->y = S16(SCREEN_HEIGHT_HALF + (int16_t)
        (((int32_t)y * t->cx2 + (int32_t)z * t->cysx2 - xs) >> 16));
}

static __attribute__((noinline))
void render_logo(bool enabled, int16_t angleY, int16_t angleX) {
    if (likely(!enabled)) return;
    unsigned int i;
    int16_t cosY = fastCos(angleY), sinY = fastSin(angleY);
    int16_t sinX = fastSin(angleX);
    LogoTrig t;
    int16_t cy2   = S16(2 * cosY);
    int16_t sysx2 = S16(((int32_t)sinY * sinX) >> (FP_SHIFT - 1));
    Point2D *p = gProjVerts;
    t.sy2   = S16(2 * sinY);
    t.cx2   = S16(2 * fastCos(angleX));
    t.cysx2 = S16(((int32_t)cosY * sinX) >> (FP_SHIFT - 1));
    _Static_assert(FP_SHIFT + 5 == 15, "the >> 16 below is the projection's >> 15");
#if MODEL_NUM_PAIRS
    const int16_t (*v)[5] = kModelPairs;
    for (i = 0; i < MODEL_NUM_PAIRS; ++i, ++v, p += 2) {
        int32_t xc = (int32_t)(*v)[0] * cy2, xs = (int32_t)(*v)[0] * sysx2;
        project_logo_vertex(&p[0], &t, xc, xs, (*v)[1], (*v)[2]);
        project_logo_vertex(&p[1], &t, xc, xs, (*v)[3], (*v)[4]);
    }
#endif
#if MODEL_NUM_SINGLES
    const int16_t (*s)[3] = kModelSingles;
    for (i = 0; i < MODEL_NUM_SINGLES; ++i, ++s, ++p) {
        int32_t xc = (int32_t)(*s)[0] * cy2, xs = (int32_t)(*s)[0] * sysx2;
        project_logo_vertex(p, &t, xc, xs, (*s)[1], (*s)[2]);
    }
#endif
    append_logo_edges(0, LOGO_HELIX_EDGES);
}

/* The "ADN" caption: same projected vertices as render_logo, appended on its
 * own so draw_alien_plane can place it in the yellow tail slice — drawn into
 * plane 1 with the batch, then re-drawn into plane 0 (index 3, yellow).
 * Reads gProjVerts, so it is only valid in a frame where render_logo ran;
 * both are gated on the same rf->gate flag. */
static void render_logo_caption(bool enabled) {
    if (likely(!enabled)) return;
    append_logo_edges(LOGO_HELIX_EDGES, NUM_EDGES);
}

/*
 * Project and draw a ground-level rectangle: near crossbar at z_near,
 * far crossbar at z_far, lateral half-width x_half.
 * Near endpoints are clipped to y=SC_Y1 if they project below the screen.
 */
static void draw_ground_strip(int16_t x_half, int16_t z_near, int16_t z_far,
                               int16_t cam_x)
{
    assert(z_far >= HLINE_ZMIN && z_near < z_far);
    /* Exact truncating division per endpoint — deliberately NOT the reciprocal
     * idiom: the near endpoints must land on the same pixels as render_grid's
     * exactly-divided verticals (strip edges sit on grid lines), and a
     * truncated reciprocal drifts up to ~4px at finish-line z.  Quotient fit
     * relies on the caller's z bounds (render_finish_line: z_near ≥
     * GRID_ZNEAR, z_far = z_near + GRID_ZSTEP), not the assert above;
     * divs16's debug assert catches a caller that violates them.  6 divs,
     * per-frame, one strip at most — cheap. */
    int16_t sxl_f = S16(SCREEN_WIDTH_HALF + divs16((-x_half - (int32_t)cam_x) * FOCAL, z_far));
    int16_t sxr_f = S16(SCREEN_WIDTH_HALF + divs16(( x_half - (int32_t)cam_x) * FOCAL, z_far));
    int16_t sy_f  = S16(SCREEN_HEIGHT_HALF + divs16((int32_t)CRUISE_ALT * FOCAL, z_far));
    /* Near endpoint projections (int32 to allow off-screen values before clip) */
    int32_t sxl_n = SCREEN_WIDTH_HALF + divs16((-x_half - (int32_t)cam_x) * FOCAL, z_near);
    int32_t sxr_n = SCREEN_WIDTH_HALF + divs16(( x_half - (int32_t)cam_x) * FOCAL, z_near);
    int32_t sy_n  = SCREEN_HEIGHT_HALF + divs16((int32_t)CRUISE_ALT * FOCAL, z_near);
    /* Slide near endpoints up to y=SC_Y1 if below screen */
    if (sy_n > SC_Y1) {
        int16_t dy = S16((int32_t)sy_f - sy_n);
        if (dy != 0) {
            int16_t dt = S16(SC_Y1 - sy_n);
            /* S16: the caller's z bounds keep every endpoint within ±2816
             * of centre, so the differences fit int16 — and a 16x16 product
             * is one muls.w, where an int32 operand calls __mulsi3. */
            sxl_n += divs16((int32_t)S16(sxl_f - sxl_n) * dt, dy);
            sxr_n += divs16((int32_t)S16(sxr_f - sxr_n) * dt, dy);
        }
        sy_n = SC_Y1;
    }
    int16_t sy_nc  = (int16_t)sy_n;
    int16_t sy_fc  = CLAMP(sy_f,           SC_Y0, SC_Y1);
    int16_t sxl_nc = CLAMP((int16_t)sxl_n, SC_X0, SC_X1);
    int16_t sxr_nc = CLAMP((int16_t)sxr_n, SC_X0, SC_X1);
    int16_t sxl_fc = CLAMP(sxl_f,          SC_X0, SC_X1);
    int16_t sxr_fc = CLAMP(sxr_f,          SC_X0, SC_X1);
    append_line(sxl_nc, sy_nc, sxr_nc, sy_nc);      /* Near crossbar */
    append_line(sxl_fc, sy_fc, sxr_fc, sy_fc);      /* Far crossbar  */
    append_line(sxl_nc, sy_nc, sxl_fc, sy_fc);      /* Left guide    */
    append_line(sxr_nc, sy_nc, sxr_fc, sy_fc);      /* Right guide   */
}

/* draw_triangle — shared projector for the alien and remote-player triangles.
 * sy is the screen-space vertical centre (eye level for aliens; altitude-
 * projected for the remote player); apex_up flips the orientation so the two
 * read as visually distinct.  Caller guarantees z is in the valid range.
 * focal_rcp = FOCAL*FP_ONE/z (one div); sx uses it directly, hw needs
 * ALIEN_SCALE_W/z = FOCAL*ALIEN_SCALE_W/z / FOCAL, and FOCAL=2^7 so >>7 is exact.
 * All coords are clamped before append_line (SegLine does no clipping). */
static void draw_triangle(int16_t wx, int16_t z, int16_t cam_x,
                          int16_t sy, bool apex_up)
{
    int16_t focal_rcp = divs16((int32_t)FOCAL << FP_SHIFT, z);
    /* 32-bit until the off-screen test: at the mine/remote-missile z floor the
     * lateral term already reaches 32760 (both racers clamped to opposite
     * ±CAM_X_LIMIT extremes), so adding SCREEN_WIDTH_HALF leaves int16_t range. */
    int32_t sx32 = SCREEN_WIDTH_HALF + mul_fp(focal_rcp, S16(wx - cam_x));
    int16_t hw = S16(mul_fp(focal_rcp, ALIEN_SCALE_W) >> 7); /* >>7 divides out FOCAL=2^7 */
    if (hw < ALIEN_MIN_PIX) hw = ALIEN_MIN_PIX;
    /* equilateral: hh = hw*sqrt(3)/2; approx 111/128 = 1-1/8-1/128 = 0.8672 (err<0.14%) */
    int16_t hh = S16(hw - (hw >> 3) - (hw >> 7));
    if (unlikely(sx32 - hw > SC_X1 || sx32 + hw < SC_X0)) return;  /* fully off-screen */
    if (unlikely(sy - hh > SC_Y1 || sy + hh < SC_Y0)) return;
    int16_t sx = S16(sx32);
    int16_t d      = apex_up ? S16(-hh) : hh;  /* one select for both */
    int16_t apex_y = S16(sy + d);
    int16_t base_y = S16(sy - d);
    int16_t tx = CLAMP(sx,                 SC_X0, SC_X1);   /* apex   */
    int16_t ty = CLAMP(apex_y,             SC_Y0, SC_Y1);
    int16_t lx = S16(CLAMP(sx - hw, SC_X0, SC_X1));   /* base   */
    int16_t ly = CLAMP(base_y,             SC_Y0, SC_Y1);
    int16_t rx = S16(CLAMP(sx + hw, SC_X0, SC_X1));
    append_line(tx, ty, lx, ly);
    append_line(lx, ly, rx, ly);
    append_line(rx, ly, tx, ty);
}

/* draw_alien — eye-level triangle, apex down.
 * ALIEN_ZMIN=42 bounds focal_rcp to 3120; mul_fp(3120, 10752)=32760 fits int16. */
static void draw_alien(int16_t wx, int16_t z, int16_t cam_x)
{
    if (z < ALIEN_ZMIN || z > GRID_ZFAR) return;
    draw_triangle(wx, z, cam_x, SCREEN_HEIGHT_HALF, false);
}

/* draw_mine — apex-up triangle, same size as an alien.  Appended to the
 * alien batch's yellow tail slice (after draw_alien_plane's remote_start
 * capture, alongside the ghost) so it gets recoloured yellow by the same
 * plane-0 re-draw — see vquest.c.  Orientation (apex-up) distinguishes it
 * from the alien (apex-down).
 * MUST range-check against PEER_X_ZMIN, NOT ALIEN_ZMIN: a mine's x is the
 * PEER's cam_x, not a course-fixed spawn position (see PEER_X_ZMIN). */
static void draw_mine(int16_t wx, int16_t z, int16_t cam_x)
{
    if (z < PEER_X_ZMIN || z > GRID_ZFAR) return;
    draw_triangle(wx, z, cam_x, SCREEN_HEIGHT_HALF, true);
}

/* draw_remote_player — apex-up triangle, eye level.  z is pre-clamped by the
 * caller to [REMOTE_Z_NEAR, GRID_ZFAR]. */
#define REMOTE_Z_NEAR  ((int16_t)(FP_ONE / 2))
static void draw_remote_player(int16_t wx, int16_t z, int16_t cam_x)
{
    draw_triangle(wx, z, cam_x, SCREEN_HEIGHT_HALF, true);
}

/* draw_opponent_marker — the sole opponent gauge: a small fixed-size chevron
 * (the seg_up/seg_dn glyph) plus the range in world units, sliding
 * horizontally to show lateral alignment.  It sits just above
 * the horizon when the opponent leads (apex up) and near the bottom edge when
 * it trails (apex down) — so a chaser we can only mine, or a leader past the far
 * clip where the in-world ghost stops drawing, still has a cue.  Both the guns
 * (straight ahead) and dropped mines (our own cam_x) act at screen-centre x,
 * so a chevron centred on screen means "lined up — fire / drop now".
 * dx = opponent_x - our_x, scaled so ±GRID_XHALF spans the half-screen.
 * The caller draws it inside the opponent-coloured tail slice (as glyphs:
 * on the Atari they are blits, ~7k cycles a frame cheaper than its ~24
 * lines drawn twice), so it draws in the opponent's glow (yellow vs the bot, purple over serial) like the
 * ghost triangle, not the alien-plane colour of the LAP readout. */
#define OPP_MARK_XMARGIN  4
#define OPP_MARK_TOP_Y   88     /* just above the horizon: anything higher drags
                                 * the per-frame plane 0/1 clear up with it
                                 * (y=44 measured ~12k cycles/frame dearer) */
#define OPP_MARK_BOT_Y  190
#define OPP_MARK_W       (FONT_SML_STEP + 3 * FONT_SML_STEP)  /* glyph + up to 2 digits */
static void draw_opponent_marker(int16_t dx, int16_t dist, bool ahead)
{
    int16_t sx = S16(SCREEN_WIDTH_HALF + dx / 32);   /* ±GRID_XHALF → screen edge */
    int16_t y  = ahead ? OPP_MARK_TOP_Y : OPP_MARK_BOT_Y;
    int16_t ax;
    /* Keep the whole chevron+2-digit unit on-screen; the chevron centres on sx. */
    if (sx < OPP_MARK_XMARGIN + 2)                    sx = OPP_MARK_XMARGIN + 2;
    if (sx > SCREEN_WIDTH - OPP_MARK_XMARGIN - OPP_MARK_W)
        sx = S16(SCREEN_WIDTH - OPP_MARK_XMARGIN - OPP_MARK_W);
    if (dist > 99) dist = 99;
    ax = S16(sx - 2);                                 /* centre the 5px glyph on sx */
    backend_draw_marker_glyph(ahead ? GLYPH_UP : GLYPH_DOWN, ax, y);
    ax = S16(ax + FONT_SML_STEP);
    if (dist >= 10) {
        backend_draw_marker_glyph((uint8_t)(dist / 10), ax, y);
        ax = S16(ax + FONT_SML_STEP);
    }
    backend_draw_marker_glyph((uint8_t)(dist % 10), ax, y);
}

/* draw_remote_missile — short vertical tick at the peer missile's projected
 * position, eye level (missiles fly at cruise altitude like aliens).
 * PEER_X_ZMIN keeps the lateral mul in range: x is the peer's cam_x. */
#define RMISSILE_H     ((int16_t)(3 * FP_ONE))   /* world half-height of the tick */
static void draw_remote_missile(int16_t wx, int16_t z, int16_t cam_x)
{
    int16_t focal_rcp, sx, hh;
    int32_t sx32;
    if (z < PEER_X_ZMIN || z > GRID_ZFAR) return;
    focal_rcp = divs16((int32_t)FOCAL << FP_SHIFT, z);
    /* 32-bit until the range test, as in draw_triangle: at PEER_X_ZMIN the
     * lateral term reaches 32760, and + SCREEN_WIDTH_HALF leaves int16_t. */
    sx32 = SCREEN_WIDTH_HALF + mul_fp(focal_rcp, S16(wx - cam_x));
    if (sx32 < SC_X0 || sx32 > SC_X1) return;
    sx = S16(sx32);
    hh = S16(mul_fp(focal_rcp, RMISSILE_H) >> 7);
    if (hh < 2) hh = 2;
    append_line(sx, S16(CLAMP(SCREEN_HEIGHT_HALF - hh, SC_Y0, SC_Y1)),
                sx, S16(CLAMP(SCREEN_HEIGHT_HALF + hh, SC_Y0, SC_Y1)));
}

/* draw_missile — two tracer bolts flying their cannon→vanishing-point
 * trajectories, drawn at the missile's render-only vis_z (see MissileSet).
 * Head at t = vis_z, tail at t = vis_z/4: the bolt extends out of the
 * cannons (tail gun-pinned until vis_z/4 clears HLINE_ZMIN, ~4 frames),
 * then detaches and recedes, shrinking by natural 1/t perspective until
 * the missile dies.
 *
 * Endpoint at parameter t: pos = horizon_pos + (gun_pos - horizon_pos) * HLINE_ZMIN / t
 *   • t = HLINE_ZMIN → pos = gun_pos     (bolt at the cannon)
 *   • t → ∞          → pos = horizon_pos (bolt at vanishing point)
 *
 * Left  cannon: screen x = 160-SEP, y = SC_Y1
 * Right cannon: screen x = 160+SEP, y = SC_Y1
 * Horizon target: screen centre — deliberately NOT the projection of the
 * missile's world x.  Projecting it at the bolt's depth amplifies lateral
 * drift by FOCAL/t (≈6×/unit at the tail), slamming the target to the
 * screen edge while firing on the move and swinging back as t grows —
 * bolts visibly "started sideways then turned to the horizon".  The guns
 * point straight ahead, so the visual flies straight ahead; the missile's
 * real x stays authoritative in physics for hits. */
static void draw_missile(int16_t vz)
{
    int16_t t0, y0, y1, sep0, sep1;
    if (vz < HLINE_ZMIN || vz > GRID_ZFAR) return;

    /* hzmin_rcp = HLINE_ZMIN*FP_ONE/t (one div each); two muls replace two
     * divs per endpoint.  Max at t=HLINE_ZMIN=21: hzmin_rcp=FP_ONE=1024;
     * mul_fp(1024,179)=179 (fits int16_t).  t0 < HLINE_ZMIN (first ~4 frames)
     * keeps the tail at the cannon rather than feeding divs16 a t below the
     * range hzmin_rcp is sized for. */
    t0 = S16(vz >> 2);
    if (t0 >= HLINE_ZMIN) {
        int16_t hzmin_rcp_t0 = divs16((int32_t)HLINE_ZMIN << FP_SHIFT, t0);
        y0   = S16(SCREEN_HEIGHT_HALF + mul_fp(hzmin_rcp_t0, (int16_t)(SC_Y1 - SCREEN_HEIGHT_HALF)));
        sep0 = mul_fp(hzmin_rcp_t0, MISSILE_GUN_SEP);
    } else {
        y0 = SC_Y1; sep0 = MISSILE_GUN_SEP;
    }
    {
        int16_t hzmin_rcp_t1 = divs16((int32_t)HLINE_ZMIN << FP_SHIFT, vz);
        y1   = S16(SCREEN_HEIGHT_HALF + mul_fp(hzmin_rcp_t1, (int16_t)(SC_Y1 - SCREEN_HEIGHT_HALF)));
        sep1 = mul_fp(hzmin_rcp_t1, MISSILE_GUN_SEP);
    }

    /* Both endpoints stay inside centre±SEP × [horizon, SC_Y1] — no clamps. */
    append_line(S16(SCREEN_WIDTH_HALF - sep0), y0,
                S16(SCREEN_WIDTH_HALF - sep1), y1);
    append_line(S16(SCREEN_WIDTH_HALF + sep0), y0,
                S16(SCREEN_WIDTH_HALF + sep1), y1);
}

/* ── Per-element render helpers (each owns its enabled guard) ────────────── */

/* render_finish_line — full-track-width ground band at the lap line.
 * Same grid-snap trick as the grid lines above.  z floor is GRID_ZNEAR
 * (not HLINE_ZMIN): with x_half = GRID_XHALF and |cam_x| ≤ CAM_X_LIMIT the
 * divs16 quotient (5120+6144)*128/512 = 2816 stays int16; at HLINE_ZMIN
 * it would overflow.  The band vanishes ~0.5 units before the camera
 * crosses it, which reads as passing under the ship. */
/* GRID_ZSTEP is a power of two and the operand is provably positive here
 * (finish_dist >= 1, z_phase >= 0, so the sum is >= 1 - GRID_ZNEAR +
 * GRID_ZSTEP = 513), so the wrap is a mask.  Written as % on a signed value,
 * GCC has to emit the sign-correcting sequence a C modulo requires. */
static inline void render_finish_line(bool enabled, int16_t finish_dist,
                                      int16_t cam_x,
                                      int16_t z_phase) {
    int16_t sz, rem;
    if (!enabled || finish_dist <= 0 || finish_dist > GRID_ZFAR) return;
    sz  = finish_dist;
    rem = S16((sz + z_phase - GRID_ZNEAR + GRID_ZSTEP) & (GRID_ZSTEP - 1));
    sz  = S16(sz - rem);
    if (sz < GRID_ZNEAR) return;
    draw_ground_strip(GRID_XHALF, sz, S16(sz + GRID_ZSTEP), cam_x);
}

/* render_finish_arch — a gate over the track at the lap line, so the line
 * can be seen from afar (the ground band is only a few pixels tall at range).
 * Two poles at x = +/-GRID_XHALF and a beam across their tops, each 1/4 unit
 * thick and drawn as two lines: the poles' outer edges rise from the ground
 * to the beam's top, half the camera altitude above the eye line
 * (CRUISE_ALT/2 = 1 unit), their inner edges to the beam's underside.  Drawn
 * at the line's exact z while it is on the grid: from GRID_ZFAR, where it
 * appears with the grid's far edge (any further it would stand on nothing),
 * down to ARCH_ZMIN, where the poles leave the screen and the ground band
 * takes over (z >= ARCH_ZMIN keeps every divs16 quotient int16:
 * (GRID_XHALF + CAM_X_LIMIT) * FOCAL / ARCH_ZMIN = 352).  The heights and the
 * thickness are shifts of the ground's drop below the eye line.
 * No clipper: append_line needs on-screen coordinates, so a beam line is
 * clamped in x (exact) and skipped when its y is off screen, a pole line is
 * clamped in y (exact) and skipped when its x is off screen.  The loops keep
 * it to two call sites of an out-of-line append_line (the inlined one is
 * ~100 B). */
#define ARCH_ZMIN  ((int16_t)(4 * FP_ONE))
#define ARCH_ON_X(x) ((x) >= SC_X0 && (x) <= SC_X1)
_Static_assert(((int32_t)GRID_XHALF + CAM_X_LIMIT) * FOCAL / ARCH_ZMIN < 2048,
               "arch x must stay in segline's coordinate range");
static __attribute__((noinline)) void arch_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
    append_line(x0, y0, x1, y1);
}
static inline void render_finish_arch(bool enabled, int16_t finish_dist,
                                      int16_t cam_x) {
    int16_t sx[4], sy[2], drop, yg, i;
    if (!enabled || finish_dist < ARCH_ZMIN || finish_dist > GRID_ZFAR) return;
    sx[0] = S16(SCREEN_WIDTH_HALF + divs16((-GRID_XHALF - (int32_t)cam_x) * FOCAL, finish_dist));
    sx[1] = S16(SCREEN_WIDTH_HALF + divs16(( GRID_XHALF - (int32_t)cam_x) * FOCAL, finish_dist));
    drop  = divs16((int32_t)CRUISE_ALT * FOCAL, finish_dist);   /* ground, below the eye */
    yg    = S16(SCREEN_HEIGHT_HALF + drop);
    sx[2] = S16(sx[0] + (drop >> 3));                           /* inner edges: 1/4 unit */
    sx[3] = S16(sx[1] - (drop >> 3));
    sy[0] = S16(SCREEN_HEIGHT_HALF - (drop >> 1));              /* beam top          */
    sy[1] = S16(sy[0] + (drop >> 3));                           /* beam underside    */
    if (yg > SC_Y1) yg = SC_Y1;
    for (i = 0; i < 2; i++)                                     /* beam */
        if (sy[i] >= SC_Y0 && sy[i] <= SC_Y1)
            arch_line(CLAMP(sx[0], SC_X0, SC_X1), sy[i], CLAMP(sx[1], SC_X0, SC_X1), sy[i]);
    for (i = 0; i < 4; i++) {                                   /* poles: outer, then inner */
        int16_t yt = sy[i >> 1] < SC_Y0 ? SC_Y0 : sy[i >> 1];   /* they run off the top */
        if (yt <= yg && ARCH_ON_X(sx[i])) arch_line(sx[i], yt, sx[i], yg);
    }
}

/* draw_world_plane / draw_alien_plane (the per-frame composition layer) live
 * in vquest.c: they consume World and RaceState, which physics.c and race.c define
 * after this file is included. */
