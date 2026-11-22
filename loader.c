/* loader.c — the launcher, built as loader.tos.  Runs from the AUTO folder at
 * boot or as an ordinary desktop program (also started by double-clicking
 * VQUEST.LZ4 via the file association): shows the star-field and plays the
 * intro tune, unpacks vquest.lz4 (embedded block layout in lz4_vquest.h) into
 * a fresh basepage, relocates it and runs it with Pexec(4).  Shares the
 * PSG/YM/screen helpers in atari_common.h and glow.h with the game. */

#include <stdint.h>
#include <string.h>
#include <mint/osbind.h>
#include <mint/sysvars.h>
#include <mint/basepage.h>

/* lz4-68k's lz4_normal (lz4_normal.s; figures measured 2026-10): 141 ms to unpack VQUEST.LZ4 vs
 * 228 ms for its C depacker at O3, and 180 B vs 540 B — measured on hatari
 * with hz200 stamps around the unpack. */
extern void lz4_block_unpack(uint8_t *dst, const uint8_t *src, uint32_t size);
#include "lz4_vquest.h"
#include "atari_common.h"
#include "glow.h"

screen_t *gScreenBufferA;
screen_t *gScreenBufferB;

static inline void backend_draw_star(uint16_t x, uint16_t y) {
    atari_draw_star(gScreenBufferA, x, y);
}

#include "stars.c"

#include "loader_snd.h"   /* kZikIntro{Idx,Pool,...}, baked by gen_snd.c */
_Static_assert(SND_DATA_REGS == YM_SOUND_REGS, "gen_snd.c and the player disagree");

static const YmBlockTrack zikIntro = { kZikIntroIdx, kZikIntroPool,
                                       kZikIntroFrames, kZikIntroBlocks };
static const uint8_t *zikBlk[YM_SOUND_REGS];   /* each register's current block */
static uint16_t       zikFrame;

static void zik_vbl(void) {
    if ((zikFrame & 15) == 0) ym_block_refresh(&zikIntro, zikFrame, zikBlk);
    ym_block_write(zikBlk, zikFrame);
    if (++zikFrame >= zikIntro.nbFrames) zikFrame = 0;
    PALETTE[8] = glow_star(zikFrame);
}

/* Supexec() callbacks. */
static void zik_install(void) {
    void (**q)(void) = (void(**)(void))*_vblqueue;
    for (short i = 0; i < *nvbls; i++) {
        if (!q[i]) { q[i] = zik_vbl; break; }
    }
}

static void zik_remove(void) {
    void (**q)(void) = (void(**)(void))*_vblqueue;
    for (short i = 0; i < *nvbls; i++) {
        if (q[i] == zik_vbl) { q[i] = NULL; break; }
    }
    write_psg(7, 0b01111111);
}

/* Apply the GEMDOS relocation table that follows text+data: a longword giving
 * the first fixup's offset (0 = no relocation), then bytes — 0 ends the table,
 * 1 advances 254 without fixing up, anything else advances by that many bytes
 * and fixes up the longword there. */
static void relocate(char *text, long tdlen)
{
    uint8_t *p = (uint8_t *)text + tdlen;
    uint32_t first = *(uint32_t *)p;
    uint32_t delta = (uint32_t)text;    /* image is linked at 0 */
    p += 4;
    if (!first) return;
    char *fix = text + first;
    *(uint32_t *)fix += delta;
    for (;;) {
        uint8_t b = *p++;
        if (b == 0) break;
        if (b == 1) { fix += 254; continue; }
        fix += b;
        *(uint32_t *)fix += delta;
    }
}

/* main — set up the screen and music, find and unpack VQUEST.LZ4 (argv[1] if
 * given, else the floppy root), run the game and restore the screen after it
 * exits.  Every failure path jumps to `fail`, which unhooks the music VBL and
 * reports. */
int main(int argc, char *argv[])
{
    const char *errmsg;
    int16_t   f      = -1;
    uint8_t  *packed = NULL;
    BASEPAGE *bp     = NULL;
    long      rc;

    /* Snapshot screen state before wrecking it: rez first, because a rez
     * change resets the palette (restore order below mirrors this). */
    int16_t  savedRez = Getrez();
    uint16_t savedPal[16];
    for (int i = 0; i < 16; i++) savedPal[i] = (uint16_t)Setcolor(i, -1);

    // splash screen
    for (int i = 0; i < 16; i++) {
        if (i == 8)
            (void)Setcolor(i, 0x222); // stars
        else
            (void)Setcolor(i, 0x000);
    }
    screen_t *phy = Physbase();
    gScreenBufferA = phy;
    gScreenBufferB = phy;
    Setscreen(Logbase(), phy, 0);

    Supexec(snd_disable_key_click);

    Supexec(zik_install);

    stars_init();

    /* Locate VQUEST.LZ4: argv[1] (desktop document-click via the .LZ4
     * association), else the floppy root relative to CWD (AUTO-folder boot,
     * or a document click under TOS 1.x), else the floppy root by absolute
     * path (double-clicking AUTO\VQUEST.PRG, CWD = \AUTO). Read-only open:
     * mode 1 fails on a write-protected disk. */
    if (argc > 1)  f = Fopen(argv[1], 0);
    if (f < 0)     f = Fopen("VQUEST.LZ4", 0);
    if (f < 0)     f = Fopen("\\VQUEST.LZ4", 0);
    if (f < 0) { errmsg = "Cannot open VQUEST.LZ4\r\n"; goto fail; }

    /* Read the compressed image before Pexec(5): mode 5 hands the child ALL
     * remaining free memory, so nothing can be Malloc'd afterwards. */
    packed = (uint8_t *)Malloc(VQUEST_LZ4_SIZE);
    if (!packed) { errmsg = "Out of memory\r\n"; goto fail; }
    if (Fread(f, VQUEST_LZ4_SIZE, packed) != VQUEST_LZ4_SIZE) {
        errmsg = "Cannot read VQUEST.LZ4\r\n"; goto fail;
    }
    (void)Fclose(f);
    f = -1;

    /* Pexec(5): create a basepage owning all free memory, nothing loaded.
     * The tail is a Pascal string and MUST stay empty: the game parses its
     * own argv (main() in vquest.c — frame limits, serial ports, "nobot"), and
     * our argv[1] is the .LZ4 path, which would otherwise land in argv[1]
     * there. */
    bp = (BASEPAGE *)Pexec(5, NULL, "", NULL);
    if ((long)bp <= 0) { errmsg = "Pexec(5) failed\r\n"; bp = NULL; goto fail; }

    if (bp->p_hitpa - bp->p_lowtpa < 256L + VQUEST_TEXT_SIZE + VQUEST_DATA_SIZE + VQUEST_BSS_SIZE) {
        errmsg = "Not enough memory\r\n"; goto fail;
    }

    bp->p_tbase = (char *)bp + 256;
    bp->p_tlen  = VQUEST_TEXT_SIZE;
    bp->p_dbase = bp->p_tbase + VQUEST_TEXT_SIZE;
    bp->p_dlen  = VQUEST_DATA_SIZE;
    bp->p_bbase = bp->p_dbase + VQUEST_DATA_SIZE;
    bp->p_blen  = VQUEST_BSS_SIZE;

    lz4_block_unpack((uint8_t *)bp->p_tbase, packed + VQUEST_LZ4_BLOCK_OFFSET,
                     VQUEST_LZ4_BLOCK_SIZE);
    relocate(bp->p_tbase, VQUEST_TEXT_SIZE + VQUEST_DATA_SIZE);
    bzero(bp->p_bbase, bp->p_blen);   /* AFTER relocate: the fixup table lands
                                       * at the start of the BSS area (and is
                                       * far smaller than it, so the clear
                                       * covers all of it) */
    Mfree(packed);
    packed = NULL;

    Supexec(zik_remove);

    rc = Pexec(4, NULL, (void *)bp, NULL);   /* returns when the game exits */
    Mfree(bp->p_env);
    Mfree(bp);

    Setscreen((void *)-1L, (void *)-1L, savedRez);
    for (int i = 0; i < 16; i++) (void)Setcolor(i, savedPal[i]);
    return (int)rc;

fail:
    /* Unhook the music VBL FIRST — the OS would keep calling zik_vbl after
     * this program's memory is released otherwise — then free whatever was
     * allocated, restore the screen, and report. */
    Supexec(zik_remove);
    if (bp)     { Mfree(bp->p_env); Mfree(bp); }
    if (packed) Mfree(packed);
    if (f >= 0) Fclose(f);
    Setscreen((void *)-1L, (void *)-1L, savedRez);
    for (int i = 0; i < 16; i++) (void)Setcolor(i, savedPal[i]);
    (void)Setcolor(15, 0xFFF);   /* console text colour was blacked out above */
    (void)Cconws(errmsg);
    (void)Cconin();              /* let the user read it before the desktop repaints */
    return 1;
}
