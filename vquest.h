#ifndef VQUEST_H
#define VQUEST_H

#include <stdint.h>
#include <stdbool.h>

/* Fixed-point format, trig table size and model scale — shared with the
 * host-side generator (gen_tables.c) that bakes the sine quarter-table and
 * the pre-scaled model into gen_tables.h in exactly this format. */
#define FP_SHIFT 10
#define FP_ONE (1 << FP_SHIFT)
#define LUT_SIZE 2048
/* The sine's quarter-wave chord, FP_ONE over LUT_SIZE/4 steps: gen_tables.c
 * bakes the sine less this line, which fits a byte. */
#define SIN_CHORD_SLOPE (FP_ONE / (LUT_SIZE / 4))
_Static_assert(FP_ONE % (LUT_SIZE / 4) == 0, "the chord must step by an integer");
/* A lap is SECTORS_PER_LAP sectors of SECTOR_LENGTH each.  Progress is int16
 * and the wire carries progress>>2 in 13 bits, so one sector is the longest
 * stretch a progress value can span (also the cap for the wire `progress`
 * field, see serial.h); a lap is longer, tracked as a sector counter. */
#define SECTOR_LENGTH   (30 * FP_ONE)
#define SECTOR_SHIFT    2
#define SECTORS_PER_LAP (1 << SECTOR_SHIFT)

/* Cap a race progress value at the course length, so (int16_t)progress stays
 * non-negative and relative-depth subtractions can't flip sign.  The single
 * source of truth for the cap — used by the wire decode (serial.h), the
 * peer dead reckoning and race_update (race.c); the bot keeps its own
 * progress below it.  They must agree or peers disagree on ghost depth. */
static inline uint16_t progress_clamp(uint16_t p) {
    return p > SECTOR_LENGTH ? (uint16_t)SECTOR_LENGTH : p;
}

#define LAPS_PER_RACE 5
#define RACE_SECTORS  (LAPS_PER_RACE * SECTORS_PER_LAP)
/* The wire carries (sector-1) & 7; race.c unwraps it against our own sector,
 * which needs the peers to stay within +/-3 sectors of each other. */
_Static_assert(RACE_SECTORS < 256, "sector counters are uint8_t");

/* Sectors are 1-based: sector_lap is the real lap, sector_ends_lap says the
 * line at the end of this sector is a lap line (finish line, lap timing). */
static inline uint8_t sector_lap(uint8_t sector) {
    return (uint8_t)(((sector - 1) >> SECTOR_SHIFT) + 1);
}
static inline bool sector_ends_lap(uint8_t sector) {
    return (sector & (SECTORS_PER_LAP - 1)) == 0;
}

/* rel_depth — camera-relative depth of a racer at (their_sector, their_progress)
 * seen from (my_sector, my_progress).  progress is per-sector, so a plain subtraction
 * is garbage exactly at a sector boundary; the sector delta restores it.
 *
 * Clamped to +/-SECTOR_LENGTH, NOT +/-GRID_ZFAR: the opponent-distance
 * HUD reads the full range, and an incoming mine materializes at this depth
 * from an arbitrarily far leader.  +/-30720 fits int16 with 2047 to spare.
 *
 * Compiles to one muls.w #30720 (~70 cycles, verified): the sector delta is
 * provably int16 and the multiplier is a compile-time constant.  Do NOT
 * "optimize" this into a narrow multiply plus a shift — it is not faster, and
 * see mul_fp (vquest.c) before touching it. */
static inline int16_t rel_depth(uint8_t their_sector, uint16_t their_progress,
                                 uint8_t my_sector,    uint16_t my_progress)
{
    int32_t r = (int32_t)((int16_t)their_sector - (int16_t)my_sector) * SECTOR_LENGTH
              + (int32_t)(int16_t)(their_progress - my_progress);   /* uint16 sub */
    if (r >  (int32_t)SECTOR_LENGTH) return  (int16_t)SECTOR_LENGTH;
    if (r < -(int32_t)SECTOR_LENGTH) return -(int16_t)SECTOR_LENGTH;
    return (int16_t)r;
}

/* Camera and velocity state grouped together; passed as a single pointer to
 * state-machine functions so adding a new physics variable needs only one
 * struct change rather than a signature change in every function.
 *
 * No cam_y: cruise is the only altitude state left, so camera height is the
 * compile-time constant CRUISE_ALT (tuning.h).  Keeping it as a field cost a
 * runtime multiply per grid row and four divides per frame that GCC now folds
 * away, plus an altitude clamp in main() that could never fire.  Restoring
 * vertical control means putting the field AND that clamp back — the grid
 * projections divide cam_y*FOCAL by z as small as HLINE_ZMIN, which overflows
 * divs16 past ~5.2*FP_ONE, and the rasterizer does not clip. */
typedef struct {
    int16_t cam_x, vel_x;
    int8_t  fire_cooldown;
} PhysicsState;

/* Entity array sizes (shared by World below and the tuning constants in
 * render.c). */
#define ALIEN_COUNT      10  /* maximum aliens / array size            */
#define MISSILE_COUNT    3   /* max simultaneous missiles in flight    */
#define MINE_COUNT       4   /* max simultaneous mines (incoming or ours) */

/* Parallel-array entity sets.  MissileSet/MineField are their own types (not
 * AlienField with a smaller count) so one entity set can never be passed
 * where another is expected. */
typedef struct {
    int16_t x[ALIEN_COUNT];
    int16_t z[ALIEN_COUNT];
    int16_t vx[ALIEN_COUNT];   /* lateral drift velocity, FP units/frame */
    bool    alive[ALIEN_COUNT];
} AlienField;

typedef struct {
    int16_t x[MISSILE_COUNT];
    int16_t z[MISSILE_COUNT];
    int16_t vis_z[MISSILE_COUNT];  /* render-only depth, fixed rate per frame:
                                    * physics z crosses the grid in ~2 frames
                                    * at race speeds, so drawing it reads as an
                                    * instant laser and scales with cam_zspeed */
    bool    alive[MISSILE_COUNT];
} MissileSet;

/* World carries two: `mines` (incoming — peer/bot drops, camera frame,
 * drawn so we can dodge) and `mymines` (outgoing — our drops, camera frame,
 * never drawn since they're always behind the camera). */
typedef struct {
    int16_t x[MINE_COUNT];
    int16_t z[MINE_COUNT];
    bool    alive[MINE_COUNT];
} MineField;

/* Everything the game simulates per frame, passed as one pointer (same
 * rationale as PhysicsState above — signatures stay put when state grows).
 * The remote-player slot (RaceState in race.c) stays outside: it is the
 * other player, not this world, and carries its own wire/bot machinery. */
typedef struct {
    PhysicsState ps;
    AlienField   aliens;
    MissileSet   missiles;
    MineField    mines;           /* incoming: peer/bot drops, camera frame, drawn */
    MineField    mymines;         /* outgoing: our drops, camera frame, never drawn */
    uint8_t      mines_left;      /* drops remaining this race                   */
    int8_t       mine_cooldown;   /* frames until the next drop is allowed       */
    uint8_t      prev_keys;      /* last frame's keys: mine drop, gate are FIRE-edge */
    int16_t      angleY, angleX;        /* logo rotation (spins at the gate) */
    int16_t      z_phase;               /* grid scroll phase               */
    int16_t      cam_zspeed;
    int16_t      finish_dist;           /* distance to the end of this sector, world units */
    int16_t      crash_timer;
    int16_t      round;          /* RACE number, 1-based                       */
    uint8_t      sector;         /* sector within the race, 1..RACE_SECTORS    */
    uint16_t     frame;
    uint16_t     next_alien_pos;  /* course pos of the next alien to materialize */
    uint16_t     alien_seq;       /* index in the lap of the next alien (LCG seed)*/
    int16_t      alien_gap;       /* fixed for the race                          */
    uint16_t     aliens_per_lap;  /* aliens in a whole lap: one divide per
                                   * race, the wrap amount for alien_seq        */
    int16_t      gate_timer;      /* victory-screen dwell before FIRE is armed   */
    int16_t      countdown_timer; /* frames left showing 3/2/1/GO; 0 = not counting down */
    uint8_t      lap_flash;       /* frames left showing "LAP n" after a lap line */
    int8_t       race_result;      /* RACE_NONE / RACE_WON / RACE_LOST (gate text)   */
    uint8_t      race_parity;    /* flips at every RACE launch                 */
    bool         race_finished;  /* crossed the FINAL line                     */
    bool         gate_ready;      /* fire pressed at the gate, after the dwell    */
    uint16_t     alien_kills;     /* aliens destroyed this race (gate stats)     */
    /* Race/lap times in backend_ticks() (TICK_HZ), not frames: a frame may
     * span several VBLs, and the display may run at 60 Hz. */
    uint16_t     race_start_tick; /* backend_ticks() at this race's GO          */
    uint16_t     race_ticks;      /* duration of the just-finished race          */
    uint16_t     lap_start_tick;  /* backend_ticks() when this lap started      */
    uint16_t     best_lap_ticks;  /* shortest lap so far, 0 = no best yet        */
} World;

#define RACE_NONE 0
#define RACE_WON  1
#define RACE_LOST 2

typedef enum { STATE_CRUISE, STATE_CRASH, STATE_GATE, STATE_COUNTDOWN } GameState;

/* Remote-player wire states (2-bit field in the serial status byte).
 * Values do NOT mirror GameState — this is the lap-gate handshake protocol
 * (see race_update/state_gate): RS_WAIT (at the gate, not ready yet),
 * RS_CRUISE (racing), RS_READY (at the gate, ready — FIRE pressed and dwell
 * elapsed), RS_DEAD (stunned after a hit). */
#define RS_WAIT   0
#define RS_CRUISE 1
#define RS_READY  2
#define RS_DEAD   3

/* Peer link-health indicator (HUD).  LINK_NONE must stay 0: race_init()
 * memset()s RaceState, so zero-init is what gives a fresh session "no peer
 * yet" without an explicit assignment. */
#define LINK_NONE 0    /* no serial peer (single-player or bot)       */
#define LINK_OK   1
#define LINK_BAD  2

/* The thresholds are deliberately far below "one packet per frame": the peer
 * sends on THEIR frames, and two real STs never render at the same rate, so a
 * perfectly healthy link from a machine drawing a heavy scene at 25 Hz
 * delivers ~32 packets per window and one at 16 Hz delivers ~20.  Thresholds
 * calibrated for a 50 Hz stream would report BAD whenever the peer's frame
 * rate dipped, which the player cannot act on.  These say "the peer is talking to me at a usable
 * rate", which is what the indicator is for. */
#define LINK_WINDOW_FRAMES 64   /* ~1.28 s at 50 Hz; power of two      */
#define LINK_OK_PKTS       24   /* peer sustaining >= ~19 Hz           */
#define LINK_BAD_PKTS      12   /* <= ~9 Hz; between the two = no change */

/* One update's worth of remote-player data.  Filled by serial_recv() (wire
 * peer) or bot_update() (computer opponent); consumers never see the source.
 * progress is the per-sector race coordinate SECTOR_LENGTH - finish_dist
 * (0 while not racing); combined with sector it feeds rel_depth() for the
 * camera-relative depth (ghost placement, drafting, missile/mine hit tests).
 * finished/race_parity carry the race-end verdict:
 * finished is a held level (set once the peer crosses their final line,
 * cleared at their next race launch), race_parity is a 1-bit counter
 * flipped at every RACE launch so a stale finished packet from a previous
 * race can't be latched onto the new one. */
typedef struct {
    uint8_t  state;        /* RS_*                                          */
    bool     fire;         /* fired a missile this update                   */
    bool     kill;         /* their missile hit us (shooter-authoritative)  */
    bool     finished;     /* crossed their final line this race (held)     */
    bool     mine;         /* dropped a mine this update (event, like fire) */
    uint8_t  race_parity;  /* 1-bit, flips at every race launch             */
    uint8_t  sector;       /* sector in race, 1..RACE_SECTORS (wire: low 3 bits, race.c unwraps) */
    int16_t  cam_x;
    uint16_t progress;     /* per-sector                                     */
} RemoteState;

#endif /* VQUEST_H */
