"""Translates a game's program for the port: python prepare.py <game> <folder of the PC version>
Reads build/main.dol, analysis/symbols.txt and recomp/ there; writes out/<game>/."""
import hashlib, pathlib, shutil, subprocess, sys, zlib
from games import GAMES

game, pc = sys.argv[1], pathlib.Path(sys.argv[2])
G = GAMES[game]
out = pathlib.Path('out') / game
dol = pc / 'build/main.dol'
if hashlib.sha1(dol.read_bytes()).hexdigest() != G['sha1']:
    sys.exit(f'{dol} is not the program of ' + G['name'])
for d in ('gen', 'tables'):
    (out / d).mkdir(parents=True, exist_ok=True)
for f in (pc / 'recomp').iterdir():
    if f.is_file():
        shutil.copy2(f, out / 'tables' / f.name)
if 'ai_init' in G:
  with open(out / 'tables/patches.txt', 'a', encoding='utf8', newline='\n') as f:
    # __AI_SRC_INIT times two bus reads against each other; without a cycle counter that never ends.
    f.write(f"\n{G['ai_init']:08X}  c->cr[0] = (uint8_t)(4 | c->xer_so);\n")
if 'strap' in G:
  with open(out / 'tables/patches.txt', 'a', encoding='utf8', newline='\n') as f:
    # The next command of that one script looks for a pressed button (0x04037200).
    # "Would you like to create game data?" (text 0x3A4 of the save script, whose questions all jump to `ask`) came up with NO
    # chosen, and NO leads back to it: pressing on never got past a first start. It opens with YES; the other questions keep NO.
    at, v, script, n, ask = G['strap']
    s = f'c->r[{script}]'
    word = lambda o: f'LD32(({s} + (uint32_t){o}))'
    f.write(f"\n{at:08X}  {{ uint32_t v = c->r[{v}]; if (v == {n}u && {word(12)} == 0x04037200u) v = 20u; "
            f"if (v == 1u && {word(12)} == 0x013C0000u && {word(16)} == 0x{ask:X}u && {word(-48)} == 0x4A170000u && {word(-36)} == 0x3A4u) v = 0u; "
            f"ST32((c->r[3] + c->r[{4 if game == 'eur' else 0}]), v); }}\n")
for f in G.get('assets', ()):
    if (pc / f).exists():
        shutil.copy2(pc / f, out / f)
h = [f'#define GAME_NAME "{G["name"]}"', f'#define GAME_DATA "ux0:data/{G["folder"]}"']
# The files a game's own sources read: in the package on the Vita, beside the program elsewhere.
h += ['#ifdef __vita__', '#define GAME_ASSET(f) "app0:" f', '#else', '#define GAME_ASSET(f) f', '#endif']
for k, m in (('reverb', 'GAME_REVERB'), ('cross', 'GAME_CROSS'), ('echo', 'GAME_ECHO'), ('axfx', 'GAME_AXFX'), ('thp', 'GAME_THP'), ('shadow', 'GAME_SHADOW')):
    if k in G:
        h.append(f'#define {m} fn_{G[k]:08X}')
if 'axfx_k' in G:
    h.append(f'#define GAME_AXFX_K {G["axfx_k"]}')
if 'reverb_k' in G:
    h.append(f'#define GAME_REVERB_K 0x{G["reverb_k"]:08X}u')
    h.append(f'#define GAME_REVERB_SCALE 0x{G.get("reverb_scale", G["reverb_k"] + 4):08X}u')
if 'loop' in G:
    h.append(f'#define GAME_LOOP 0x{G["loop"]:08X}u')   # the state of the main loop, for runtime/quality.cpp
if 'outline_call' in G:
    h.append(f'#define GAME_OUTLINE_CALL 0x{G["outline_call"]:08X}u')
    if 'outline_pass' in G: h.append(f'#define GAME_OUTLINE_PASS {G["outline_pass"]}')   # Clash of Ninja 1: its own way to draw it, with the pass in this register
if 'saves' in G:
    h.append(f'#define GAME_SAVES "/{G["saves"]}"')   # where another region's program uses the same folder
if 'voices' in G:
    h.append(f'#define GAME_VOICES "{G["voices"]}"')
    if 'other' in G: h.append('#define GAME_MAIN_PROGRAM')   # the app of its own starts with this program and holds the other as other.self
    o=GAMES[G.get('other') or G['main']]
    h.append(f'#define GAME_OTHER_NAME "{o["name"]}"\n#define GAME_OTHER_ADDS "{"Japanese" if o["disc"][3]=="J" else "English"}"')
if 'text' in G:   # the same game with its text in the other language: another disc, another program, another folder
    o = GAMES[G['text']]; en = G.get('english', False)
    h += [f'#define GAME_TEXT_DISC "{o["disc"]}"', f"#define GAME_TEXT_LETTER '{'J' if en else 'E'}'", f'#define GAME_TEXT_DATA "ux0:data/{o["folder"]}"',
          f'#define GAME_TEXT_FIRST {str(G.get("text_first", False)).lower()}',
          '#define GAME_ADD_OTHER "' + ('To choose Japanese as well, copy your disc image of ' + o['name'] + ' to ' if en else 'To choose English as well, copy the english.dat that the PC setup makes from your disc to ') + f'ux0:data/{o["folder"]}/iso/"',
          *(['#define GAME_MAIN_PROGRAM'] if 'other' in G else []), f'#define GAME_OTHER_NAME "{o["name"]}"', f'#define GAME_OTHER_ADDS "{"Japanese" if en else "English"}"']
d = dol.read_bytes(); w = lambda o: int.from_bytes(d[o:o + 4], 'big'); crc = 0   # of the code sections, as boot.cpp counts it
for i in range(7):
    crc = zlib.crc32(d[w(4 * i):w(4 * i) + w(0x90 + 4 * i)], crc) if w(0x90 + 4 * i) else crc
h.append(f'#define GAME_CODE_CRC 0x{crc:08X}u')
if pathlib.Path('games', game, 'menu.h').exists():
    h.append('#include "menu.h"')   # the settings row in the game's Options menu (runtime/menu_row.cpp)
new = '#pragma once\n' + '\n'.join(h) + '\n'
p = out / 'game.h'
if not p.exists() or p.read_text() != new:
    p.write_text(new, newline='\n')
run = lambda *a: subprocess.run([sys.executable, *map(str, a)], check=True)
run('gcn-recomp/recomp/recomp.py', dol, pc / 'analysis/symbols.txt', out / 'gen', out / 'tables')
run('optimize_gen.py', game, out / 'gen', out / 'genopt', pathlib.Path('games') / game / 'order.txt')
run('gen_ninja.py', game)
