CC_ATARI  = m68k-atari-mint-gcc
STRIP_ATARI  = m68k-atari-mint-strip
CC_LINUX  = gcc
VASM      = vasm

LIBCMINI_DIR ?= ../libcmini
LIBCMINI     = $(LIBCMINI_DIR)/build/mshort/mfastcall
CRT0         = $(LIBCMINI)/objs/crt0.o

VASMFLAGS = -Faout -quiet -x -m68000 -spaces -showopt

# ── Optimisation level — comment/uncomment to switch ───────────────────────────
# Every binary (Atari and Linux alike) is a single unity TU (see main_*.c),
# so the same three flags apply everywhere: -Os keeps the Atari target small
# (-7.3 kB vs plain -Ofast; no source file overrides it — the per-file O3
# pragma islands were measured with the VBL-exact perf_frames.sh and bought
# nothing, the frame time is in the asm rasterizer and clear); -DNDEBUG disables
# assert() (main_sdl.c `#undef NDEBUG`s it back on for the Linux ASan/UBSan
# build); -fwhole-program lets GCC treat every symbol but main as static, so
# e.g. it drops the extra constprop clone of backend_present /
# backend_draw_* that backend.h's externs would otherwise force (measured:
# -412 B).  NB: hot/cold attributes are NOT a substitute for -O3 on the
# per-frame regions — `hot` does not raise the opt level (byte-identical
# binary), and `cold` on main's unconditional init calls marks main's whole
# spine unlikely and size-optimizes the entire game loop (measured: -5.8k
# cycles/frame).  A symbol that must stay visible to another object file
# needs __attribute__((externally_visible)).
OPT = -Os -DNDEBUG -fwhole-program
#OPT = -Og

# ── Flags common to all targets ────────────────────────────────────────────────
CFLAGS_COMMON   = -Wall -Wextra -Werror -g -std=gnu99
# -mfastcall: arguments in d0-d2 (integers) / a0-a1 (pointers), rest on the
# stack; d2 becomes call-clobbered.  It is an ABI change: libcmini, crt0 and
# libgcc must come from the matching mshort/mfastcall multilib, and the asm
# C entry points (segline.s, lz4_normal.s) take their arguments in registers.
ABI_ATARI       = -mshort -mfastcall
CFLAGS_NOSTDLIB = $(ABI_ATARI) -nostdlib -I$(LIBCMINI_DIR)/include -MMD -MP

CFLAGS_ATARI  = $(OPT) $(CFLAGS_COMMON) $(CFLAGS_NOSTDLIB)
CFLAGS_LINUX  = $(OPT) $(CFLAGS_COMMON) -fsanitize=address,undefined -MMD -MP

LDFLAGS_ATARI = -L$(LIBCMINI) -lcmini -lgcc -lcmini
LDFLAGS_LINUX = -fsanitize=address,undefined

SDL_CFLAGS = $(shell pkg-config --cflags sdl2)
SDL_LIBS   = $(shell pkg-config --libs sdl2)

# segmented-line.git/clipline.s and usage.s are upstream reference only: ClipLine
# has no caller (≈1KB dead code), so there is no rule to assemble it.
OBJS_ASM = segline.o

# ── Shared compile/link recipes ────────────────────────────────────────────────
# vquest.tos (Atari ST) is the main target. Every other .tos (perf/ascii/
# loader) and the two Linux builds (vq-sdl, vq-ascii) reuse these same
# canned recipes so they all follow the main target's flags and options;
# per-target extras (e.g. -DVQ_PERF, SDL flags) are added via target-specific
# variables rather than one-off recipes.
define CC_ATARI_COMPILE
	$(CC_ATARI) $(CFLAGS_ATARI) -c $< -o $@
endef

define CC_LINUX_COMPILE
	$(CC_LINUX) $(CFLAGS_LINUX) -c $< -o $@
endef

define LINK_ATARI
	$(CC_ATARI) $(ABI_ATARI) -nostdlib $(CRT0) $^ -o $@ $(LDFLAGS_ATARI)
endef

# loader.tos compiles-and-links straight from its source file (plus any
# prerequisite objects) rather than from a pre-built .o.
define LINK_ATARI_STANDALONE
	$(CC_ATARI) $(CFLAGS_ATARI) -s $(CRT0) $< $(filter %.o,$^) -o $@ $(LDFLAGS_ATARI)
endef

define LINK_LINUX
	$(CC_LINUX) $^ -o $@ $(LDFLAGS_LINUX)
endef

define GEN_SYM
	gst2ascii $@ > $(@:.tos=.sym)
endef

all: vquest.tos vq-sdl vq-ascii vq-ascii.tos vquest.st

.PHONY: all clean
clean:
	rm -f vquest.st.zip tags *.tmp vquest.img *.o *.d *.tos *.st *.lz4 lz4_vquest.h *.sym vq-sdl vq-ascii snd_data.h loader_snd.h gen_snd gen_tables gen_tables.h SFXTEST.SFX

vquest.st: loader.tos vquest.lz4 disk/DESKTOP.INF disk/EMUDESK.INF
	dd if=/dev/zero of=$@ bs=1k count=720
	mformat -a -f 720 -i $@ ::
	MTOOLS_NO_VFAT=1 mmd -i $@ ::AUTO
	MTOOLS_NO_VFAT=1 mcopy -i $@ -spmv loader.tos ::AUTO/VQUEST.PRG
	MTOOLS_NO_VFAT=1 mcopy -i $@ -spmv vquest.lz4 ::VQUEST.LZ4
	MTOOLS_NO_VFAT=1 mcopy -i $@ -spmv disk/DESKTOP.INF ::DESKTOP.INF
	MTOOLS_NO_VFAT=1 mcopy -i $@ -spmv disk/EMUDESK.INF ::EMUDESK.INF
	# Hidden so they don't clutter the desktop's file window next to VQUEST.LZ4 —
	# TOS/EmuTOS still read them by name at desktop startup regardless of the bit.
	MTOOLS_NO_VFAT=1 mattrib -i $@ +h ::DESKTOP.INF ::EMUDESK.INF

.PHONY: run
run: vquest.tos
	hatari-prg-args -q --conout 2 --fast-boot true -- $<

# Non-AUTO launch proxy: runs loader.tos as an ordinary GEM program from
# whatever TPA the desktop left free, with vquest.lz4 in the GEMDOS drive
# (this directory) — exercises relocation/Pexec(5)/Pexec(4)/cleanup without
# a floppy image or a mouse.
.PHONY: run-loader
run-loader: loader.tos vquest.lz4
	hatari-prg-args -q --conout 2 --fast-boot true -- $<

.PHONY: floppy
floppy: vquest.st
	hatari --conout 2 --fast-boot true $<

# ── Tests ──────────────────────────────────────────────────────────────────────
# Ascii soak = full game logic under ASan/UBSan; test_race.sh = serial
# pairing, bot, PvP kill, and (when hatari is available) the TOS serial path
# end-to-end (~1 min total).  Run before merging anything.
.PHONY: test
test: vq-ascii vq-ascii.tos test-race
	./vq-ascii 1 20000 > /dev/null

# ── 2-player race-mode testing ─────────────────────────────────────────────────
# Two FIFOs form a null-modem link between player slots A and B.
# Run any one A target and any one B target in two terminals; all pairings
# work: race-hatari-a + race-sdl-b, race-hatari-a + race-hatari-b, etc.
RACE_A2B = /tmp/vq-race-a2b
RACE_B2A = /tmp/vq-race-b2a

.PHONY: race-fifos
race-fifos:
	test -p $(RACE_A2B) || mkfifo $(RACE_A2B)
	test -p $(RACE_B2A) || mkfifo $(RACE_B2A)

# 3<>/4<> hold both FIFOs open read-write so hatari's blocking fopen()s
# succeed immediately regardless of which side starts first.
.PHONY: race-hatari-a race-hatari-b race-sdl-a race-sdl-b
race-hatari-a: vquest.tos race-fifos
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_B2A) --rs232-out $(RACE_A2B) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

race-hatari-b: vquest.tos race-fifos
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_A2B) --rs232-out $(RACE_B2A) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

race-sdl-a: vq-sdl race-fifos
	./vq-sdl 0 0 $(RACE_A2B) $(RACE_B2A)

race-sdl-b: vq-sdl race-fifos
	./vq-sdl 0 0 $(RACE_B2A) $(RACE_A2B)

# Text-backend race instances: autopiloted, frames stream to the terminal.
# VQ_FRAME_MS paces the free-running Linux build at ~50 Hz.
.PHONY: race-ascii-a race-ascii-b race-ascii-tos-a race-ascii-tos-b
race-ascii-a: vq-ascii race-fifos
	VQ_FRAME_MS=20 ./vq-ascii 0 0 $(RACE_A2B) $(RACE_B2A)

race-ascii-b: vq-ascii race-fifos
	VQ_FRAME_MS=20 ./vq-ascii 0 0 $(RACE_B2A) $(RACE_A2B)

race-ascii-tos-a: vq-ascii.tos race-fifos
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_B2A) --rs232-out $(RACE_A2B) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

race-ascii-tos-b: vq-ascii.tos race-fifos
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_A2B) --rs232-out $(RACE_B2A) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

# ── Network play over UDP (real internet peer) ─────────────────────────────────
# Splices the null-modem FIFOs onto a UDP socket via socat, so a remote peer
# (another host, or a bare `nc -u`) stands in for the other side of the link.
# socat's "addr1!!addr2" dual address reads from addr1 and writes to addr2;
# the 3<>/4<>/5<> trick is the same as above, applied to socat's and dd's own
# fopen()s this time so they never block on FIFO open order relative to the
# local hatari.
#
# The dd stage is not cosmetic.  hatari (like a real MFP) shifts the outbound
# FIFO one byte at a time at the baud rate, so socat's read() never returns
# more than one byte and it sends ONE UDP DATAGRAM PER BYTE — six datagrams
# per 6-byte game packet, ~300/s, each carrying one payload byte behind a
# 28-byte IP/UDP header.  serial_unframe() resyncs on the next marker byte
# (bit 7 set), so losing any one of the six discards the whole packet:
# game-packet loss is ~6x the datagram loss rate, and the six sit only one
# byte-time apart (521us at 19200, 1042us at 9600) so a queue that drops or
# re-times a burst tends to take several at once.  That is why raising the
# baud rate made a 30ms-ping link feel *worse* despite halving the
# serialisation delay: it halves the spacing that keeps the six datagrams
# independent.
#
# `dd bs=$(NET_PKT) iflag=fullblock` blocks for a whole packet and writes it
# with a single write(), which socat turns into a single datagram — one
# datagram per game packet, 50/s.  It costs no latency (the packet is unusable
# until its last byte arrives anyway) and takes the loss amplification back to
# 1x.  NET_PKT must track SERIAL_PKT_LEN in serial.h.  The 6-byte grouping is
# fixed at stream start, so a stray pre-first-marker byte would offset it
# permanently — harmless (the framer resyncs, order is preserved), it would
# just mean a lost datagram damages two packets instead of one.
#
# Aggregation is outbound-only: socat already writes each inbound datagram to
# the RX FIFO in one write.  NET_TX is the local side's aggregated outbound
# stream, so a single name serves both roles (host and guest run on different
# machines — they already could not share /tmp FIFOs).
#
# The host/guest split is a network-layer fact, not a game one: only the side
# with an open inbound port (NAT/port-forward) can listen, so that side is
# always "host" regardless of which race-mode player slot (a/b) it plays —
# host happens to wire up as slot a and guest as slot b, but that's just this
# Makefile's convention, not something inherent to who owns the port.
#
#   Host side (you opened NET_PORT for a friend to reach you):  make race-net-host
#   Guest side, if they also have this repo:  make race-net-guest NET_HOST=<your-host>
#   (else the guest just `nc -u host port`, but then they get no game logic)
#
# race-net-host-bridge/-guest-bridge are the bare bridge (no hatari) for
# pairing with a non-vquest.tos backend (vq-sdl, vq-ascii.tos); race-net-host/
# -guest also launch hatari and tear down socat and dd when it exits.
NET_PORT ?= 5713
NET_HOST ?=
NET_TX   = /tmp/vq-race-net-tx
NET_PKT  = 6

.PHONY: race-net-fifos
race-net-fifos: race-fifos
	test -p $(NET_TX) || mkfifo $(NET_TX)

# Packs the local side's outbound byte stream into whole packets; each use
# adds if=<the FIFO the local game writes> (a2b for host, b2a for guest).
AGG = dd bs=$(NET_PKT) iflag=fullblock of=$(NET_TX) 2>/dev/null

.PHONY: race-net-host-bridge race-net-guest-bridge race-net-host race-net-guest
race-net-host-bridge: race-net-fifos
	$(AGG) if=$(RACE_A2B) 3<>$(RACE_A2B) 5<>$(NET_TX) & \
	trap "kill $$! 2>/dev/null" EXIT; \
	socat -d -d UDP-LISTEN:$(NET_PORT),reuseaddr $(NET_TX)!!$(RACE_B2A) 4<>$(RACE_B2A) 5<>$(NET_TX)

race-net-guest-bridge: race-net-fifos
	@test -n "$(NET_HOST)" || { echo "set NET_HOST=<host>"; exit 1; }
	$(AGG) if=$(RACE_B2A) 4<>$(RACE_B2A) 5<>$(NET_TX) & \
	trap "kill $$! 2>/dev/null" EXIT; \
	socat -d -d UDP:$(NET_HOST):$(NET_PORT) $(NET_TX)!!$(RACE_A2B) 3<>$(RACE_A2B) 5<>$(NET_TX)

race-net-host: vquest.tos race-net-fifos
	$(AGG) if=$(RACE_A2B) 3<>$(RACE_A2B) 5<>$(NET_TX) & AGGPID=$$!; \
	socat -d -d UDP-LISTEN:$(NET_PORT),reuseaddr $(NET_TX)!!$(RACE_B2A) 4<>$(RACE_B2A) 5<>$(NET_TX) & SOCPID=$$!; \
	trap "kill $$AGGPID $$SOCPID 2>/dev/null" EXIT; \
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_B2A) --rs232-out $(RACE_A2B) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

race-net-guest: vquest.tos race-net-fifos
	@test -n "$(NET_HOST)" || { echo "set NET_HOST=<host>"; exit 1; }
	$(AGG) if=$(RACE_B2A) 4<>$(RACE_B2A) 5<>$(NET_TX) & AGGPID=$$!; \
	socat -d -d UDP:$(NET_HOST):$(NET_PORT) $(NET_TX)!!$(RACE_A2B) 3<>$(RACE_A2B) 5<>$(NET_TX) & SOCPID=$$!; \
	trap "kill $$AGGPID $$SOCPID 2>/dev/null" EXIT; \
	hatari-prg-args -q --conout 2 --fast-boot true --rs232-in $(RACE_A2B) --rs232-out $(RACE_B2A) -- $< 3<>$(RACE_A2B) 4<>$(RACE_B2A)

.PHONY: test-race
test-race: vq-ascii vq-ascii.tos
	./test_race.sh

# ── Per-binary unity compilation ───────────────────────────────────────────────

# Music: gen_snd.c validates each YM6 track and bakes its R0-R13 register
# columns into a C array (header, R14/R15 and trailer stripped, R7's Port A
# bit pre-set).  Not LZ4-packed: the game image is LZ4-packed as a whole for the
# loader, which compresses these columns as well as packing them separately
# did.  Tracks after --theme are stored as deduplicated blocks, tracks after
# --sfx are sound effects (see gen_snd.c).  Written via a temp file so a
# failed run leaves no truncated header.
SND_TRACKS = --theme Intro=sound/intro.ym Main=sound/main.ym Gameover=sound/gameover.ym \
             --sfx Fire=sound/fire.ym Enmyhit=sound/enmyhit.ym

gen_snd: gen_snd.c
	$(CC_LINUX) $(CFLAGS_COMMON) gen_snd.c -o $@

SND_YM = $(foreach t,$(filter %.ym,$(SND_TRACKS)),$(word 2,$(subst =, ,$(t))))

snd_data.h: gen_snd $(SND_YM)
	./gen_snd $(SND_TRACKS) > $@.tmp && mv $@.tmp $@

# Sound-effect test: `make sfxtest SFX=path.ym` bakes one YM6 effect into
# SFXTEST.SFX (gen_snd --bin); put it at the root of the game's drive and
# press T in game to play it over the music (backend_gemtos.c).  Phony, so
# a different SFX= always rebuilds it.
SFX ?= sound/fire.ym
.PHONY: sfxtest
sfxtest: gen_snd
	./gen_snd --bin $(SFX) > SFXTEST.SFX.tmp && mv SFXTEST.SFX.tmp SFXTEST.SFX

loader_snd.h: gen_snd sound/loader.ym
	./gen_snd --theme Intro=sound/loader.ym > $@.tmp && mv $@.tmp $@

# Host-side table generator: bakes the sine quarter-table and the pre-scaled
# 3-D model into gen_tables.h (see gen_tables.c) so the game needs no float.
gen_tables: gen_tables.c vquest.h dna_helix.h model_src.h
	$(CC_LINUX) $(CFLAGS_COMMON) gen_tables.c -o $@ -lm

# Regenerate dna_helix.h (manual step; the header is checked in so python3 is
# not a build dependency).  Uses doublehelix6.stl if present, else the cached
# measurement in the script (the STL is not a make dependency, so changing it
# does not trigger this).  Written via a temp file so a failed run cannot
# truncate the checked-in header.
.PHONY: gen-dna
gen-dna:
	python3 gen_dna_helix.py > dna_helix.h.tmp && mv dna_helix.h.tmp dna_helix.h

gen_tables.h: gen_tables
	./gen_tables > $@

# Generated deps (snd_data.h, gen_tables.h) are listed explicitly for bootstrap
# on a clean build before any .d files exist; source deps are tracked by -MMD
# thereafter.
main_gemtos.o: main_gemtos.c snd_data.h gen_tables.h
	$(CC_ATARI_COMPILE)

# CPU-cost perf build: 50 Hz pinned, Vsync() replaced by a counted spin on
# _frclock with per-frame VBL accounting, autopilot forced (VQ_PERF in
# backend_gemtos.c / vquest.c).  The shipping vquest.tos is untouched;
# measure with `make perf` (cycles/frame per game state, see perf_frames.sh).
# `make perf60` runs it pinned to 60 Hz instead.
main_gemtos_perf.o: CFLAGS_ATARI += -DVQ_PERF
main_gemtos_perf.o: main_gemtos.c snd_data.h gen_tables.h
	$(CC_ATARI_COMPILE)

main_sdl.o: CFLAGS_LINUX += $(SDL_CFLAGS)
main_sdl.o: main_sdl.c gen_tables.h
	$(CC_LINUX_COMPILE)

main_ascii.o: main_ascii.c gen_tables.h
	$(CC_LINUX_COMPILE)

main_ascii_tos.o: main_ascii_tos.c gen_tables.h
	$(CC_ATARI_COMPILE)

# Atari objects follow the Makefile: an ABI flag change (e.g. -mfastcall)
# links stale objects against the new libcmini multilib otherwise.
main_gemtos.o main_gemtos_perf.o main_ascii_tos.o loader.tos segline.o lz4_normal.o: Makefile

# ── Assembly rules ─────────────────────────────────────────────────────────────

segline.o: segmented-line.git/segline.s
	$(VASM) $(VASMFLAGS) $< -o $@

lz4_normal.o: lz4_normal.s
	$(VASM) $(VASMFLAGS) $< -o $@

# ── Link targets ───────────────────────────────────────────────────────────────
# vquest.tos is the main target; vquest-perf.tos/vq-ascii.tos are
# the same Atari link (LINK_ATARI) over different objects, and vq-sdl/vq-ascii
# are the matching Linux link (LINK_LINUX).

# lz4_vquest.h and loader_snd.h are listed explicitly: they are generated, so
# loader.d does not exist on a clean build to pull them in via -include.
loader.tos: loader.c lz4_normal.o lz4_vquest.h loader_snd.h
	$(LINK_ATARI_STANDALONE)

# vquest.img: the shipped PRG minus its 28-byte GEMDOS header — text, data and
# the relocation table.  loader.tos unpacks this straight to its child's TPA
# and applies the fixups itself, so the image is position-independent: the
# same loader works from AUTO at boot and from the desktop.
vquest.img: vquest.strip.tos
	dd if=$< of=$@ bs=1 skip=28 status=none

# The loader depacks the frame's single block directly: lz4 -9
# --no-frame-crc writes a 7-byte header, the block's LE32 size, the block and
# a 4-byte end mark — checked here so the loader needn't parse the frame.
lz4_vquest.h: vquest.strip.tos vquest.lz4
	@block=$$(od -An -j7 -N4 -tu4 --endian=little vquest.lz4 | tr -d ' '); \
	if [ "$$block" -ne $$(( $$(stat -c%s vquest.lz4) - 15 )) ]; then \
	  echo "vquest.lz4: not a single compressed LZ4 block" >&2; exit 1; \
	fi; \
	{ \
	  echo "#ifndef LZ4_VQUEST_H"; \
	  echo "#define LZ4_VQUEST_H"; \
	  echo "#define VQUEST_TEXT_SIZE $$(od -An -j2  -N4 -tu4 --endian=big $< | tr -d ' ')L"; \
	  echo "#define VQUEST_DATA_SIZE $$(od -An -j6  -N4 -tu4 --endian=big $< | tr -d ' ')L"; \
	  echo "#define VQUEST_BSS_SIZE  $$(od -An -j10 -N4 -tu4 --endian=big $< | tr -d ' ')L"; \
	  echo "#define VQUEST_LZ4_SIZE  $$(stat -c%s vquest.lz4)L"; \
	  echo "#define VQUEST_LZ4_BLOCK_OFFSET 11"; \
	  echo "#define VQUEST_LZ4_BLOCK_SIZE $${block}L"; \
	  echo "#endif"; \
	} > $@

vquest.lz4: vquest.img
	lz4 -f -9 --no-frame-crc $< $@
	touch $@

vquest.strip.tos: vquest.tos
	$(STRIP_ATARI) -o $@ $<

vquest.tos: main_gemtos.o $(OBJS_ASM)
	$(LINK_ATARI)
	$(GEN_SYM)

vquest-perf.tos: main_gemtos_perf.o $(OBJS_ASM)
	$(LINK_ATARI)

.PHONY: perf perf60
perf: vquest-perf.tos
	./perf_frames.sh

perf60: vquest-perf.tos
	PERF_HZ=60 ./perf_frames.sh

vq-sdl: LDFLAGS_LINUX += $(SDL_LIBS)
vq-sdl: main_sdl.o
	$(LINK_LINUX)

vq-ascii: main_ascii.o
	$(LINK_LINUX)

vq-ascii.tos: main_ascii_tos.o
	$(LINK_ATARI)
	$(GEN_SYM)

-include $(wildcard *.d)
