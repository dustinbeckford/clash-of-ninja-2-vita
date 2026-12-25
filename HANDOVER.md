# Handover notes

State on 25 December 2026. Read `README.md` first for building and installing.
This version replaces the first port in this repository; its notes, with what was tried for speed on a real Vita, are in `docs/first-port.md`, its code in the history.

## Where the port is

- In the Vita3K emulator both programs start, go through their menus and play fights, all drawn correctly.
- The first version of this port ran its fights at about 6 frames a second on a real Vita. Emulator speeds say little about it.
- The settings page (`gcn-recomp/runtime/settings.cpp`) opens from the game's own menu: *Game Option > Game Setup > Language & Display*. `menu_row.cpp` beside it adds that entry to the menu script in memory; addresses are in `games/cn2us/menu.h`.
- The app holds two programs, `eboot.bin` and `other.self`, one for each language's text; `right_program()` in `gcn-recomp/vita/main_vita.cpp` picks one by `text.txt` and by the discs that are there.
- `voices.cpp` takes voices, announcer, sound tracks and films from the other region's disc.
- `quality.cpp` has the graphics levels. Best leaves out only what is never seen; Medium also the shadows; Low also the outlines.
- Not checked: sound, saves, other modes than the ones named here.

## How it is made

1. `build.py` takes the program out of the disc, finds its functions (`scripts/`) and calls the rest.
2. `prepare.py` translates the program (`gcn-recomp/recomp`, with `tables/`) and writes `out/cn2us/game.h`. It adds one patch: the SDK's
   `__AI_SRC_INIT` times two bus reads against each other, which never ends on the Vita.
3. `optimize_gen.py` keeps the guest's registers in C locals. The result should match the plain translation exactly.
4. `gen_ninja.py` writes the build; `gcn-recomp/vita/` is the Vita's side: main, threads, renderer, shaders.

`games.py` holds the addresses of the functions that have native versions (reverb, matrices) and of the loops that run the extra fight steps (0x8006A310, 0x8006A4EC, 0x8006A6D0).
They were found by comparing this program with that of Clash of Ninja 2's first port.

## Fixed on the way, worth knowing

- `optimize_gen.py` takes the memory mask from an access's base register. A loop that steps its pointer in the load itself starts one element
  too low, and the card library compares a save's owner with the disc ID at 0x80000000, the first byte of memory: the masked base wrapped, the
  comparison failed and no save could be made. Stepping loads now use the new address as the base.
- `memcard.cpp` writes the card image half a second after the game's last write. Writing 512 KB for every 128 bytes was far too slow for the Vita.

## Tests

- `tools/emu.ps1 cn2us 75 GCN_SHOTS=90 "GCN_INPUT=1000:START:8,1650:A:8"` runs the app in Vita3K with scripted buttons and keeps
  its log and pictures in `out/cn2us/t`. Pictures need a Vita3K configuration with `disable-surface-sync: false`.
- `out/cn2us/build/pc/bench.exe` and `benchopt.exe` (build them with ninja) run the plain and the optimised translation on the PC.
  `GCN_RAM_DUMP_AT` with `GCN_RAM_DUMP_DIR` lets you compare their memory (set `GCN_RTC=1766500000` and
  `GCN_INPUT_SYNC=1`, or two runs differ by themselves); `GCN_REVERB_CHECK=1` compares the native reverb with the game's.
- On the Vita, `ux0:data/clashofninja2/env.txt` takes the same `NAME=value` lines.

## Next steps

1. Run it on a real Vita and read the `[speed]`, `[load]` and `[stalls]` lines of `log.txt`.
2. Record which functions a fight runs and order them in memory (`games/cn2us/order.txt`, see `optimize_gen.py`). This game has no such list yet.
3. Try `GCN_MAX_CATCHUP=0`: it drops the extra, undrawn fight steps, for more pictures in slow motion.

## Rules

- Never commit or publish the disc, the translated code, built `.vpk` files, or text and pictures from the game.
