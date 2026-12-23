# Clash of Ninja 2 for PS Vita

An early PS Vita port of the static recompilation of *Naruto: Clash of Ninja 2* (GameCube, USA).

**Status: experimental.** It starts and runs on a real Vita. Title screens reach about 50 fps. Fights run at
about 4 to 7 fps, depending on how much is on screen, so they are not really playable yet.

What was tried, what is slow and what to do next is in [HANDOVER.md](HANDOVER.md).

There is no VPK to download: it would contain the game's code. You build your own from your own
disc, and the game then reads its data from your own disc image.

## Build

You need:

- Python 3.12 or newer, and [VitaSDK](https://vitasdk.org) with `VITASDK` set
- the PC recompilation (clashofninja-recomp), with Clash of Ninja 2 already set up in its
  launcher from your own USA disc image (GNUEDA)

```
python build.py "path/to/clashofninja-recomp"
```

The result is `ClashOfNinja2.vpk`. Don't share it.

## Install

1. Install the VPK with VitaShell. `libshacccg.suprx` must be installed on the Vita.
2. Open the game once. It makes `ux0:data/clashofninja2/iso/` and closes.
3. Copy your disc image there, about 1.5 GB. Any name ending in `.iso`, `.gcm` or `.ciso` works;
   convert other formats to a plain `.iso` first.
4. Open the game again.

| Vita | GameCube |
| --- | --- |
| Cross / Square / Circle / Triangle | A / B / X / Y |
| L / R / Start | L / R / Start |
| Select | Z |
| Left stick or D-pad | Stick |
| Right stick | C-stick |

## Reporting a problem

Attach `log.txt` and, if there is one, `fatal.txt` from `ux0:data/clashofninja2/`.

## Known gaps

Not done yet: depth-buffer copies, Z textures, Z freeze, logic ops, some destination-alpha
blends, and writing screen copies back to memory. The log names each one the game uses.

## Credits

- [gcn-recomp](https://github.com/ethannicholas/gcn-recomp) by Ethan Nicholas
- clashofninja-recomp by Jack Musajo
- vitaGL and vitaShaRK by Rinnegatamante

Not affiliated with Nintendo, Tomy, Eighting or the owners of Naruto.
