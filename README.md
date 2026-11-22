```
____   ____             __                 ________                          __   
\   \ /   /____   _____/  |_  ___________  \_____  \  __ __   ____   _______/  |_ 
 \   Y   // __ \_/ ___\   __\/  _ \_  __ \  /  / \  \|  |  \_/ __ \ /  ___/\   __\
  \     /\  ___/\  \___|  | (  <_> )  | \/ /   \_/.  \  |  /\  ___/ \___ \  |  |  
   \___/  \___  >\___  >__|  \____/|__|    \_____\ \_/____/  \___  >____  > |__|  
              \/     \/                           \__>           \/     \/        
```

**A 3D vector-graphics space game for the Atari ST**

---

## About

Vector Quest is a real-time 3D vector-graphics spaceship racing game written in
C for the Atari ST (GemTOS). Pilot your shuttle head-to-head against another
player or the computer, dodge alien fighters, and cross the finish line first.

The game ships as a bootable floppy image with a custom loader, LZ4-compressed
game data, and YM2149 PSG music — fitting entirely within the constraints of a
stock 512 KB Atari ST. Boot the disk, or from the desktop open `AUTO` and run
`VQUEST.PRG`, or double-click `VQUEST.LZ4` (both work identically). The two
files must stay together — the loader lives in `AUTO`, `VQUEST.LZ4` in the
floppy root — since the desktop file association hardcodes
`A:\AUTO\VQUEST.PRG`.

A Linux/SDL2 port and an ASCII-terminal renderer are also included for
development and testing.

---

## Gameplay

Each round is a 5-lap race over a shared course. Press F1 at the gate to
pick 1 PLAYER (the computer opponent) or 2 PLAYERS (a peer over the serial
link; the race won't start until one is connected) — both launch
together after a 3-2-1-GO countdown, and only the fifth crossing ends the
race: whoever gets there first wins. Your opponent's ship, mines and
missiles glow purple over a serial peer, yellow against the bot.

**Cruise** — throttle with Up/Down, steer left/right. Aliens spawn
continuously along the course and get denser every round (up to round 5;
rounds never reset), while the speed ceiling rises with each lap. Aliens
steer laterally toward whichever racer is nearer, so flying a straight line
doesn't dodge them for free; on their final approach they stop steering, so
a late dodge works. Shoot aliens with Fire, or hold Down and press Fire to
drop a mine behind you instead — 3 per race, on a cooldown, shown as tick
marks after a mine icon, right of centre on the same row as the LAP readout
(holding Fire through a Down tap still brakes normally; it takes a fresh
Fire press to drop). "LAP n" (or "LAST LAP") flashes in the middle of the
screen at each lap line. Alien contact, an enemy missile or an enemy mine
doesn't end the race: it stuns you for about 0.6 seconds and takes a chunk
off your speed — lost time, not a lost race.

**Gate screen** — crossing the finish line on the fifth lap shows the
spinning 3D logo and credits with a VICTORY or DEFEAT verdict, plus race time,
alien kills and your best single-lap time. Press Fire to ready up; the next
race launches once both players (or the bot) are ready, so races always start
together.

---

## Controls

### Joystick (primary)

| Input       | Action         |
|-------------|----------------|
| Left        | Steer left     |
| Right       | Steer right    |
| Up          | Throttle up    |
| Down        | Throttle down  |
| Fire        | Launch missile |
| Down + Fire | Drop mine      |

On the ST either mouse button also fires (mouse movement is ignored).

### Keyboard

| Key                 | Action                  |
|---------------------|--------------------------|
| Left arrow          | Steer left               |
| Right arrow         | Steer right              |
| Up arrow            | Throttle up              |
| Down arrow          | Throttle down            |
| Space               | Launch missile           |
| Down arrow + Space  | Drop mine                |
| F1 (gate)           | 1 player / 2 players     |
| F2                  | Toggle 50 Hz / 60 Hz     |
| D                   | Toggle debug overlay     |
| Esc                 | Quit                     |

---

## Building

Requires (on `PATH`):
- `m68k-atari-mint-gcc`, `gst2ascii` (symbol listings) and vasm (m68k
  Motorola syntax; called `vasm`, or pass `VASM=vasmm68k_mot` to make) for
  the Atari ST targets
- [libcmini](https://github.com/freemint/libcmini) built for `-mshort`, checked
  out next to this repo (`../libcmini`), or pass `LIBCMINI_DIR=<path>` to make
- `lz4` and `mtools` (`mformat`, `mcopy`) for the floppy image
- `gcc` + `libsdl2-dev` (`pkg-config`) for the Linux/SDL2 port
- [hatari](https://hatari.tuxfamily.org/) with `hatari-prg-args` for `make run`,
  the tests and `make perf`

```sh
make            # vquest.tos  — Atari TOS executable
make vquest.st  # bootable floppy image (with LZ4 loader)
make vq-sdl     # Linux/SDL2 build
make vq-ascii   # ASCII terminal renderer
```

`make` (the default `all` target) builds all of the above plus `vq-ascii.tos`.
Other targets:

- `make test` — ASCII-backend regression under hatari (includes `test-race`)
- `make test-race` — automated 2-player serial-link regression
- `make perf` / `make perf60` — cycles per frame per game state (hatari)
- `make run` / `make floppy` / `make run-loader` — run `vquest.tos`, the
  floppy image or the loader in hatari
- `make sfxtest SFX=path.ym` — bake one YM6 effect into `SFXTEST.SFX`
- `make race-*` — two-player test instances (see below); `race-net-*` pair
  two machines over UDP and need `NET_HOST=<host>`
- `make gen-dna` — regenerate `dna_helix.h` (needs python3)

### Race mode (2-player) testing

Run one player-A target and one player-B target in two terminals; the
instances are linked through named pipes in `/tmp`, so any pairing of
hatari (`race-hatari-a`/`-b`), SDL (`race-sdl-a`/`-b`) and the autopiloted
text backend — native (`race-ascii-a`/`-b`) or under hatari
(`race-ascii-tos-a`/`-b`) — works:

```sh
make race-sdl-a      # terminal 1
make race-hatari-b   # terminal 2
```

`make test-race` runs an automated regression of the serial link and
remote-player rendering on the text backend, natively (POSIX serial) and
under hatari (TOS serial).

---

## Credits

| Role   | Credit                                          |
|--------|-------------------------------------------------|
| Code   | Benou × Pump                                    |
| Sound  | Cyberic                                         |
| Thanks | Kalmalyzer, Leonard/Oxygene, Anthropic, FreeMint |

### Third-party components

| Component | Author | License | Purpose |
|-----------|--------|---------|---------|
| [segmented-line](https://github.com/Kalmalyzer/segmented-line) | Kalmalyzer | no license declared | Segmented line draw & clip routines |
| [libcmini](https://github.com/freemint/libcmini) | FreeMint project | LGPL-2.1 | Minimal C runtime for Atari TOS |
| [lz4-68k](https://github.com/arnaud-carre/lz4-68k) | Arnaud Carré | MIT | LZ4 block decompressor |

LZ4 technology by Yann Collet.
