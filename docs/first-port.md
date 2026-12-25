> Notes of the first version of this port (until 24 December 2026), kept for what was tried and measured. The present state is in ../HANDOVER.md.

# Handover notes

State on 23 December 2026, after speed round 9. Read `README.md` first for building and installing.

## Where the port is

Measured on a real Vita:

- Title screens run at about 50 fps.
- Fights run at about 6 fps with around 240 to 260 draws per picture. Game time still runs at full speed, so the picture is choppy, not slow.
- In fights the thread that runs the game's own code is 97 to 99 % busy. The graphics side has time left (render thread about 18 %,
  GX front end about 46 %, transform about 22 %). **The limit is the translated game code, not the drawing.**
- Linking a shader went from 16 ms to 0.1 ms in round 9.

## Open problems

- **Pause of about 1.2 seconds before a fight.** It is on the game-code side. Texture decoding was suspected, but making it faster did
  not remove the pause.
- **Fight speed.** In fights the game runs one extra undrawn step for every field it missed, and those steps cost time too.
- The drawing features under "Known gaps" in the README.

## Next steps

1. Play one fight with `GCN_MAX_CATCHUP=0` as the only line in `ux0:data/clashofninja2/env.txt`. That turns the extra steps off.
   It should give more fps, but the fight will run in slow motion. Not measured yet. If it helps, make it a setting.
2. Compare the `[speed]`, `[load]` and `[stalls]` lines in `log.txt` with the numbers above.
3. Find what the game code does during the pause before a fight.

`GCN_REVERB_CHECK=1` compares the native reverb with the original. `GCN_BATCHHASH` compares what is drawn between two builds.
Use both after any change to the generated code.

## Other GameCube Clash of Ninja games

No Vita version of any other game exists yet. The code in `gcn-recomp/runtime` should carry over, because the PC versions use the same
runtime. This has not been tried. For each game:

1. The addresses in `REVERB` and `NATIVE` in `optimize_gen.py` belong to this game only. To find the reverb function, look for the words `83DC01AC 83BC01B8`, followed within 64 bytes by `93BE01B8`. Set `REVERB` and `NATIVE` in
   that file for the new game, and change the two constants that `reverb_native.cpp` reads (0x801FC398 and 0x801FC39C here).
2. Find the loop that runs the extra fight steps and set `FIGHT_LOOPS` in `optimize_gen.py`.
3. Record a new function order for that game. The one for this game does not fit another.
4. Give it its own title id, data folder and disc check.

Wii games also need the Wii hardware layer on the Vita, so do the GameCube games first.

## Rules

- Never commit or publish the disc, the translated game code, built `.vpk` files or box art. Each player builds from their own disc.
