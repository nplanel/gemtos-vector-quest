/* backend_sdl.c — SDL2 debug backend (Linux): the same backend.h contract as
 * backend_gemtos.c, drawn with SDL line calls.  Planes are emulated by
 * painter's order and the glow palette (glow.h); keyboard and an optional
 * joystick supply the keys, and sound is a stub.  Unity-included by main_sdl.c
 * after posix_serial.c. */

#include <SDL2/SDL.h>
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdbool.h>
#include "backend.h"
#include "glow.h"

static SDL_Window   *gWindow;
static SDL_Renderer *gRenderer;

static uint16_t gStarX[NSTARS], gStarY[NSTARS];
static uint8_t  gNStars = 0;
static SDL_Texture *gStarTexture;   /* stars baked once at init — plane 3 semantics */
#define SDL_MAX_HUD_LINES 512   /* every HUD line since backend_hud_begin */
static Line     gHudLines[SDL_MAX_HUD_LINES];
static uint16_t gNHudLines = 0;

static SDL_Joystick *gJoystick;

static bool    gFlash;
static uint8_t gGlowFrame;

void backend_init(void) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) != 0) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        exit(1);
    }
    gWindow = SDL_CreateWindow("GemTOS Vector Quest",
                               SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED,
                               SCREEN_WIDTH * 2, SCREEN_HEIGHT * 2,
                               SDL_WINDOW_SHOWN);
    if (!gWindow) {
        SDL_Log("SDL_CreateWindow failed: %s", SDL_GetError());
        SDL_Quit();
        exit(1);
    }
    /* Linear filtering: bilinear interpolation when scaling up the 320×200
     * logical surface — smoother than nearest-neighbour at non-integer scales. */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    gRenderer = SDL_CreateRenderer(gWindow, -1,
                                   SDL_RENDERER_ACCELERATED |
                                   SDL_RENDERER_PRESENTVSYNC);
    if (!gRenderer) {
        SDL_Log("SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(gWindow);
        SDL_Quit();
        exit(1);
    }
    /* Logical size keeps all rendering in 320×200 coordinates regardless of
     * window size; SDL scales and letterboxes automatically on each present. */
    SDL_RenderSetLogicalSize(gRenderer, SCREEN_WIDTH, SCREEN_HEIGHT);
    stars_init();
    if (SDL_NumJoysticks() > 0)
        gJoystick = SDL_JoystickOpen(0);
    /* Bake stars into a texture once — mirrors Atari plane 3 draw-once semantics. */
    gStarTexture = SDL_CreateTexture(gRenderer, SDL_PIXELFORMAT_RGBA8888,
                                     SDL_TEXTUREACCESS_TARGET,
                                     SCREEN_WIDTH, SCREEN_HEIGHT);
    SDL_SetTextureBlendMode(gStarTexture, SDL_BLENDMODE_BLEND);
    SDL_SetRenderTarget(gRenderer, gStarTexture);
    SDL_SetRenderDrawColor(gRenderer, 0, 0, 0, 0);  /* transparent background */
    SDL_RenderClear(gRenderer);
    /* Draw stars white so SDL_SetTextureColorMod can tint them to any shade. */
    SDL_SetRenderDrawColor(gRenderer, 255, 255, 255, 255);
    {
        uint8_t si;
        for (si = 0; si < gNStars; si++)
            SDL_RenderDrawPoint(gRenderer, gStarX[si], gStarY[si]);
    }
    SDL_SetRenderTarget(gRenderer, NULL);
}

void backend_set_flash(bool on) { gFlash = on; }


void backend_draw_star(uint16_t x, uint16_t y) {
    assert(gNStars < NSTARS);
    gStarX[gNStars] = x;
    gStarY[gNStars] = y;
    gNStars++;
}

void backend_hud_begin(void) { gNHudLines = 0; }

/* Draw immediately (mirrors Atari plane-2 draw-to-both-buffers semantics) and
 * store so backend_clear() can re-composite HUD with the background each frame. */
void backend_hud_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
    assert(gNHudLines < SDL_MAX_HUD_LINES);
    gHudLines[gNHudLines].p0.x = x0;
    gHudLines[gNHudLines].p0.y = y0;
    gHudLines[gNHudLines].p1.x = x1;
    gHudLines[gNHudLines].p1.y = y1;
    gNHudLines++;
    SDL_SetRenderDrawColor(gRenderer, PAL_R(PAL_HUD), PAL_G(PAL_HUD), PAL_B(PAL_HUD), 255);
    SDL_RenderDrawLine(gRenderer, x0, y0, x1, y1);
}

void backend_hud_clear_rect(int16_t x, int16_t y, int16_t w, int16_t h) {
    uint16_t i, k = 0;
    for (i = 0; i < gNHudLines; i++) {
        const Line *l = &gHudLines[i];
        bool inside = l->p0.x >= x && l->p0.x < x + w &&
                      l->p0.y >= y && l->p0.y < y + h &&
                      l->p1.x >= x && l->p1.x < x + w &&
                      l->p1.y >= y && l->p1.y < y + h;
        if (!inside) gHudLines[k++] = gHudLines[i];
    }
    gNHudLines = k;
}

void backend_hud_glyphs(int16_t x, int16_t y, int16_t w, const HudGlyph *gl, uint8_t n) {
    const Seg *s;
    backend_hud_clear_rect(x, y, w, 8);
    for (; n; n--, gl++)
        for (s = kGlyphSegs[gl->g]; s->x0 >= 0; s++)
            backend_hud_line(S16(gl->x + s->x0), S16(y + s->y0),
                             S16(gl->x + s->x1), S16(y + s->y1));
}

/* Last-lap alert: kept as segments, drawn by backend_clear() each frame in
 * the alien glow (plane 1 on the Atari). */
#define SDL_MAX_ALERT_GLYPHS 8
static HudGlyph gAlert[SDL_MAX_ALERT_GLYPHS];
static uint8_t  gNAlert;
static int16_t  gAlertY;
void backend_alert_glyphs(int16_t x __attribute__((unused)), int16_t y,
                          int16_t w __attribute__((unused)), const HudGlyph *gl, uint8_t n) {
    assert(n <= SDL_MAX_ALERT_GLYPHS);
    for (gNAlert = 0; gNAlert < n; gNAlert++) gAlert[gNAlert] = gl[gNAlert];
    gAlertY = y;
}

void backend_hud_note(const char *tag __attribute__((unused))) {}
void backend_debug_item(char label __attribute__((unused)), int16_t val __attribute__((unused))) {}

uint8_t backend_get_hz(void) { return 50; }
uint16_t backend_ticks(void) { return (uint16_t)(SDL_GetTicks() / (1000 / TICK_HZ)); }
bool    backend_hz_changed(void) { return false; }

void backend_clear(void) {
    uint16_t i;
    /* Plane bg: clear to background (or crash flash red) */
    {
        int bg = gFlash ? PAL_FLASH : PAL_BG;
        SDL_SetRenderDrawColor(gRenderer, PAL_R(bg), PAL_G(bg), PAL_B(bg), 255);
        SDL_RenderClear(gRenderer);
    }
    /* Plane 3: stars — blit pre-baked texture with current glow tint */
    {
        uint16_t sc = glow_star(gGlowFrame);
        SDL_SetTextureColorMod(gStarTexture, PAL_R(sc), PAL_G(sc), PAL_B(sc));
    }
    SDL_RenderCopy(gRenderer, gStarTexture, NULL, NULL);
    /* Plane 2: HUD lines (redrawn only on transitions) */
    SDL_SetRenderDrawColor(gRenderer, PAL_R(PAL_HUD), PAL_G(PAL_HUD), PAL_B(PAL_HUD), 255);
    for (i = 0; i < gNHudLines; i++)
        SDL_RenderDrawLine(gRenderer,
                           gHudLines[i].p0.x, gHudLines[i].p0.y,
                           gHudLines[i].p1.x, gHudLines[i].p1.y);
    /* Plane 1: the last-lap alert, in the alien glow */
    if (gNAlert) {
        uint16_t ac = glow_alien(gGlowFrame);
        const Seg *s;
        SDL_SetRenderDrawColor(gRenderer, PAL_R(ac), PAL_G(ac), PAL_B(ac), 255);
        for (i = 0; i < gNAlert; i++)
            for (s = kGlyphSegs[gAlert[i].g]; s->x0 >= 0; s++)
                SDL_RenderDrawLine(gRenderer, gAlert[i].x + s->x0, gAlertY + s->y0,
                                   gAlert[i].x + s->x1, gAlertY + s->y1);
    }
    /* Plane 0: set colour for backend_draw_lines() that follows */
    SDL_SetRenderDrawColor(gRenderer, PAL_R(PAL_LINE), PAL_G(PAL_LINE), PAL_B(PAL_LINE), 255);
}

void backend_draw_lines(const Line *lines, int count) {
    uint16_t i;
    for (i = 0; i < count; ++i) {
        SDL_RenderDrawLine(gRenderer,
                           lines[i].p0.x, lines[i].p0.y,
                           lines[i].p1.x, lines[i].p1.y);
    }
}

bool backend_credits_blit(void) { return false; }
void backend_draw_credits(const Line *lines, int count) { backend_draw_lines(lines, count); }
bool backend_gate_text_blit(uint16_t key __attribute__((unused))) { return false; }
void backend_gate_text_begin(uint16_t key __attribute__((unused))) {}
void backend_draw_gate_text(const Line *lines, int count) { backend_draw_alien_lines(lines, count); }
void backend_draw_axis_lines(const Line *lines, int count) { backend_draw_alien_lines(lines, count); }

/* Plane 1: alien/missile lines drawn after grid (plane 0) so they appear on top. */
void backend_draw_alien_lines(const Line *lines, int count) {
    uint16_t i;
    {
        uint16_t ac = glow_alien(gGlowFrame);
        SDL_SetRenderDrawColor(gRenderer, PAL_R(ac), PAL_G(ac), PAL_B(ac), 255);
    }
    for (i = 0; i < (uint16_t)count; i++)
        SDL_RenderDrawLine(gRenderer,
                           lines[i].p0.x, lines[i].p0.y,
                           lines[i].p1.x, lines[i].p1.y);
}

void backend_draw_marker_glyph(uint8_t g, int16_t x, int16_t y) {
    font_draw(kGlyphSegs[g], x, y, &kFontSml);
}

/* Remote-player lines: drawn after the alien batch, so the opponent-coloured
 * copy exactly overdraws the alien-coloured copy of the same triangle
 * (planes are emulated by painter's order here — index 3 on Atari). */
void backend_draw_remote_lines(const Line *lines, int count, bool bot) {
    uint16_t i;
    {
        uint16_t rc = glow_remote(gGlowFrame, bot);
        SDL_SetRenderDrawColor(gRenderer, PAL_R(rc), PAL_G(rc), PAL_B(rc), 255);
    }
    for (i = 0; i < (uint16_t)count; i++)
        SDL_RenderDrawLine(gRenderer,
                           lines[i].p0.x, lines[i].p0.y,
                           lines[i].p1.x, lines[i].p1.y);
}

void backend_present(void) {
    gGlowFrame++;
    SDL_RenderPresent(gRenderer);
}

void backend_cleanup(void) {
    if (gJoystick)    { SDL_JoystickClose(gJoystick); gJoystick = NULL; }
    if (gStarTexture) SDL_DestroyTexture(gStarTexture);
    if (gRenderer)    SDL_DestroyRenderer(gRenderer);
    if (gWindow)      SDL_DestroyWindow(gWindow);
    SDL_Quit();
}

uint8_t backend_get_keys(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_QUIT) return KEY_QUIT;
    const Uint8 *ks = SDL_GetKeyboardState(NULL);
    uint8_t m = 0;
    if (ks[SDL_SCANCODE_ESCAPE]) m |= KEY_QUIT;
    if (ks[SDL_SCANCODE_SPACE])  m |= KEY_FIRE;
    if (ks[SDL_SCANCODE_UP])    m |= KEY_UP;
    if (ks[SDL_SCANCODE_DOWN])  m |= KEY_DOWN;
    if (ks[SDL_SCANCODE_LEFT])  m |= KEY_LEFT;
    if (ks[SDL_SCANCODE_RIGHT]) m |= KEY_RIGHT;
    if (ks[SDL_SCANCODE_D])     m |= KEY_DEBUG;
    if (ks[SDL_SCANCODE_F1])    m |= KEY_MODE;
    if (gJoystick) {
        const int DEAD = 8192;  /* 25% of ±32767 */
        Sint16 ax = SDL_JoystickGetAxis(gJoystick, 0);
        Sint16 ay = SDL_JoystickGetAxis(gJoystick, 1);
        if (ax < -DEAD) m |= KEY_LEFT;
        if (ax >  DEAD) m |= KEY_RIGHT;
        if (ay < -DEAD) m |= KEY_UP;    /* push fwd  → throttle up   */
        if (ay >  DEAD) m |= KEY_DOWN;  /* pull back → brake         */
        if (SDL_JoystickGetButton(gJoystick, 0)) m |= KEY_FIRE;
    }
    return m;
}


void backend_snd_switch(int slot) { (void)slot; }
void backend_snd_sfx(int slot)    { (void)slot; }
