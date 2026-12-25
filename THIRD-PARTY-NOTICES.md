# Third-party notices

This repository holds no game data. The licences of the code that is here:

- The game's tables and the way of building come from clashofninja-recomp by Jack Musajo (MIT, `LICENSE`).
- The build downloads vitaGL (LGPL-3.0) and vitaShaRK (LGPL-3.0) by Rinnegatamante, SceShaccCgExt, libmathneon, ninja, decomp-toolkit and (for Wii discs) nodtool from their own
  release pages. None of them is in this repository; each keeps its own licence.

## gcn-recomp — MIT (Ethan Nicholas)

`gcn-recomp/` is [gcn-recomp](https://github.com/ethannicholas/gcn-recomp)'s
PowerPC-to-C recompiler and GameCube runtime. The whole thing is MIT licensed, and the
verbatim text lives at [gcn-recomp/LICENSE](gcn-recomp/LICENSE). It is
reproduced here because a built `naruto` binary contains a substantial portion of it and
MIT asks for the notice in the distribution, not just the source tree:

```
MIT License

Copyright (c) 2026 Ethan Nicholas

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## glad — (WTFPL OR CC0-1.0) AND Apache-2.0

`gcn-recomp/runtime/gx/glad/` and `.../glad_es/` are GL and GLES loaders generated
by glad 2.0.8 from the Khronos specifications. Each generated file carries its own SPDX
line; the Khronos `khrplatform.h` is MIT, with the text in the file. The Apache-2.0 half
wants a copy of its licence for anyone who receives the sources, which is
[licenses/Apache-2.0.txt](licenses/Apache-2.0.txt).

## font8x8 — public domain — the game's IPL font stand-in

`gcn-recomp/runtime/ipl_font.cpp` embeds an 8x8 bitmap set for `0x20`-`0x7E` from
Daniel Hepper's [font8x8](https://github.com/dhepper/font8x8), after Marcel Sondaar's and
the IBM VGA fonts' 8x8 sets, which are public domain. It stands in for the Windows-1252
font the console's IPL ROM holds at `0x1FCF00`, which the runtime has no ROM to read; none
of Nintendo's IPL is included. The glyph data is compiled into every `naruto` binary.


## Letters of the settings page

`gcn-recomp/runtime/settings_font.h` is made from Lato Bold, Copyright (c) Lukasz Dziedzic, and the Japanese console font from Noto Sans JP, Copyright (c) Adobe.
Both are licensed under the SIL Open Font License, Version 1.1: https://openfontlicense.org
