# Third-party notices

This repository contains nothing from the game: no program code, translated or not, no symbol
map and no data. Keep it that way.

- **gcn-recomp**, MIT, Copyright (c) 2026 Ethan Nicholas: the recompiler and GameCube runtime in
  `gcn-recomp/`, from <https://github.com/ethannicholas/gcn-recomp>, with changes for the Vita.
  Licence: `gcn-recomp/LICENSE`.
- **clashofninja-recomp**, MIT, Copyright (c) 2026 Jack Musajo: the PC recompilation this port
  starts from. Licence: `licenses/clashofninja-recomp.txt`. Its own notices, including those for
  code inside `gcn-recomp/` (glad, font8x8), are in `licenses/clashofninja-recomp-notices.md`;
  some of what that file lists is only in that project.
- **glad**, (WTFPL OR CC0-1.0) AND Apache-2.0: `gcn-recomp/runtime/gx/glad*`. Licence:
  `licenses/Apache-2.0.txt`.

Downloaded by `build.py` and linked into the VPK, not stored here: vitaGL, vitaShaRK,
SceShaccCgExt and libmathneon, as packaged by <https://github.com/vitasdk/packages>.
