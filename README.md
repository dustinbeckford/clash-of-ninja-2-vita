# Naruto: Clash of Ninja 2 for PS Vita

A PS Vita port by static recompilation: the game's program is translated to C on your PC and compiled for the Vita.

**Nothing from the game is in this repository, and there is no ready-made app to download.** You need the American GameCube disc (GNUEDA), or the Japanese one, Naruto: Gekitou Ninja Taisen! 2 (GNUJDA), or best both, as a plain `.iso`.
Don't share what you build: it contains the game's code.

## State

Early work. In the Vita3K emulator both programs start, go through their menus and play fights, all drawn correctly. The first version of this port ran its fights at about 6 frames a second on a real Vita. This version has not been timed there yet.
Sound has only been checked on the PC, saves have not been checked.

## Build (Windows)

You need Python 3.12 or newer and [VitaSDK](https://vitasdk.org), with `VITASDK` set to its folder. Then drag your disc image onto
**`Drop your ISO here.cmd`**, or run

```
python build.py "My Game.iso" "The Other Disc.iso"
```

It fetches the libraries and small tools it needs, and makes `ClashOfNinja2.vpk` in about ten minutes.

## Install

1. Install the `.vpk` with VitaShell. `libshacccg.suprx` must be installed on the Vita: it compiles the shaders.
2. Copy your disc image, about 1.5 GB, into `ux0:data/clashofninja2/iso/`. The app makes that folder when it is started for the first time.
   Any file name works: the game recognises its disc by what is in it. With both discs, copy both.
3. Start the game. The first run is slower, because the shaders are compiled as they turn up.

| Vita | GameCube |
| --- | --- |
| Cross / Square / Circle / Triangle | A / B / X / Y |
| L / R / Start | L / R / Start |
| Select | Z |
| Left stick or D-pad | Stick |
| Right stick | C-stick |

## Two discs, any mix of languages

With the American and the Japanese disc you choose text and voices separately, for example English text with Japanese voices. Voices, announcer, story sound, music and films follow
the choice of voices. Each language's text is a program of its own, made from its own disc; the game changes over to the other one by itself.
With one disc the game speaks and writes that disc's language, and the settings page says what to add.

## Settings

They are in the game's own menu, *Game Option > Game Setup > Language & Display*, or hold Select and Start: language, graphics (Low, Medium or Best: the lower ones run faster), picture shape, volume and
which button confirms. *Confirm changes* keeps them beside your saves.

If something goes wrong, `log.txt` and `fatal.txt` in `ux0:data/clashofninja2/` say why.

## Credits

- [gcn-recomp](https://github.com/ethannicholas/gcn-recomp) by Ethan Nicholas
- clashofninja-recomp by Jack Musajo
- vitaGL and vitaShaRK by Rinnegatamante

Not affiliated with Nintendo, Tomy, Eighting or the owners of Naruto.
