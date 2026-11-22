# Vector Quest — agent notes

Atari ST (m68k, ST low-res, 4 bitplanes) vector racing game. The ST build is the
product; vq-sdl (SDL2) and vq-ascii (text log) are debug backends. Cost designs in
m68k cycles and bytes first. C, gnu99, `-mshort` (int is 16-bit), `-Os`.

## Layout
- Unity build: `main_gemtos.c` / `main_sdl.c` / `main_ascii.c` / `main_ascii_tos.c`
  each `#include` `backend.h`, `draw.c`, `hud.c`, `stars.c`, `credits.c`, a serial
  file and a backend, then `vquest.c`, which includes `render.c`, `physics.c`,
  `bot.c`, `race.c`. Never add these as separate objects.
- `vquest.c` main loop + per-frame composition; `vquest.h` shared types/constants;
  `tuning.h` gameplay constants.
- `physics.c` state machines (gate/countdown/cruise/crash), aliens, mines,
  missiles; `bot.c` computer opponent; `race.c` remote-player slot, speed modifiers.
- `render.c` projection, grid, ground strips; `draw.c` line batch + vector font
  (`kGlyphSegs`: pre-rendered small glyphs); `hud.c` HUD plane (title, mode, race
  readout).
- `backend.h` backend contract + plane/palette map. `backend_gemtos.c` ST: double
  buffer, dirty-range clears, IKBD ISR, palette glow, YM sound.
  `segmented-line.git/` asm line rasterizer.
- `serial.h` 6-byte race packet format; `atari_serial.c` / `posix_serial.c`.
- `loader.c` + `lz4_normal.s`: AUTO and desktop `.LZ4` launcher that unpacks
  `vquest.lz4`. `atari_common.h`: PSG/YM/screen helpers shared with the loader.
- `glow.h` palette glow tables; `narrow.h` `S16`/`U16W`/`S16W` checked narrowing.
- Generated: `gen_tables.c` → `gen_tables.h` (sine, model), `gen_snd.c` →
  `snd_data.h` (music from `sound/*.ym`). `model_src.h` / `dna_helix.h` (from
  `gen_dna_helix.py`, `make gen-dna`) are the logo source model.

## Build / test / measure
- Toolchain: m68k-atari-mint-gcc and vasm on `PATH`; libcmini at `../libcmini`
  by default (override with `LIBCMINI_DIR`).
- `make all` — everything (-Werror). Others: `run`, `floppy`, `run-loader`,
  `sfxtest SFX=x.ym`, `race-*` / `race-net-*` (`NET_HOST=<host>`), `gen-dna`.
- `make test` (~1 min, ascii + hatari; includes `make test-race`, i.e.
  `test_race.sh`, 2-player serial) must pass.
- `make perf` / `make perf60` — cycles/frame per GameState under hatari
  (`perf_frames.sh`; CRUISE is the figure that matters). For A/B, build the
  base commit in a temporary `git worktree` and run both.
- Size: `m68k-atari-mint-size vquest.tos` (text/data/bss).
- Ascii log: `./vq-ascii <min_frame> <max_frame> - - bot` prints FRAME/LINES/DBG
  records; `VQ_DEBUG_OVERLAY=1` adds DBG internal state. Diff logs against a
  base build to prove a refactor is behaviour-preserving.

## Hatari gotchas
- Automated runs must be headless: `SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy`
  and `--sound off --disable-video on`, as `perf_frames.sh` does.
- Hatari never exits on a crash: pass `--run-vbls N` (exits after N emulated
  VBLs) and grep the `--conout 2` output for EmuTOS's `Crash at text+XXXX`.
- Console output is slow (~1 KB/s): keep ascii windows short; pipe through
  `tr -d '\r\000'` and use `grep -a`.
- Never `pkill hatari` broadly (other instances may be running): kill only
  the PIDs you started.

## Docs
- `README.md` — gameplay, controls, building, 2-player race testing, credits.
