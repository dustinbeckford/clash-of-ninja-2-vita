"""Builds ClashOfNinja2.vpk from your own copy of the game.

    python build.py <clashofninja-recomp folder>

That folder is the PC recompilation's, after its launcher has set up Clash of Ninja 2 from
your disc: the game's program and symbol map are read from it, and nothing in it is changed.
VITASDK must name a VitaSDK installation (https://vitasdk.org). Ninja is taken from that
folder's tools, or from PATH.
"""
import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent
DOL_SHA1 = '2440b77fad91e1892d1769ff8650852244e64415'
PACKAGES = 'https://github.com/vitasdk/packages/releases/download/master/'
DEPS = ('vitaGL', 'vitaShaRK', 'SceShaccCgExt', 'libmathneon')


def run(*cmd, env=None):
    subprocess.run([str(c) for c in cmd], cwd=ROOT, env=env, check=True)


def main():
    ap = argparse.ArgumentParser(description='Builds ClashOfNinja2.vpk from your own copy of the game.')
    ap.add_argument('recomp', type=pathlib.Path, help='the clashofninja-recomp folder')
    ap.add_argument('-j', type=int, default=max(1, (os.cpu_count() or 4) * 2 // 3), help='jobs at once')
    a = ap.parse_args()
    game = a.recomp.resolve() / 'naruto2'

    if not os.environ.get('VITASDK') or not any(pathlib.Path(os.environ['VITASDK'], 'bin').glob('arm-vita-eabi-g++*')):
        sys.exit('Set VITASDK to your VitaSDK folder first: https://vitasdk.org')
    ninja = shutil.which('ninja', path=str(a.recomp.resolve() / 'tools/ninja')) or shutil.which('ninja')
    if not ninja:
        sys.exit('Ninja was not found.')
    dol = next((p for p in (game / 'rom/disc/sys/main.dol', game / 'build/main.dol') if p.exists()), None)
    symbols, tables = game / 'analysis/symbols.txt', game / 'recomp'
    if not dol or not symbols.exists() or not tables.is_dir():
        sys.exit(f'{game} is not set up: start the PC launcher, choose Clash of Ninja 2 and give it your disc image.')
    if hashlib.sha1(dol.read_bytes()).hexdigest() != DOL_SHA1:
        sys.exit('This is not the USA release (GNUEDA), the only one this port is for.')

    for d in DEPS:
        if not (ROOT / 'deps' / d / 'lib').is_dir():
            print('downloading', d)
            (ROOT / 'deps').mkdir(exist_ok=True)
            f = ROOT / 'deps' / (d + '.tar.xz')
            urllib.request.urlretrieve(PACKAGES + f.name, f)
            with tarfile.open(f) as t:
                t.extractall(ROOT / 'deps' / d, filter='data')

    # The recompiler's tables, copied from yours, with the port's own patches after them.
    port_tables = ROOT / 'game/recomp'
    shutil.rmtree(port_tables, ignore_errors=True)
    shutil.copytree(tables, port_tables)
    with open(port_tables / 'patches.txt', 'a', encoding='utf-8', newline='\n') as f:
        f.write('\n' + (ROOT / 'patches/vita.txt').read_text(encoding='utf-8'))

    gen = ROOT / 'game/gen'
    gen.mkdir(parents=True, exist_ok=True)
    print('translating the game\'s code')
    run(sys.executable, 'gcn-recomp/recomp/recomp.py', dol, symbols, gen, port_tables)
    run(sys.executable, 'optimize_gen.py', 'game/gen', 'game/genopt')
    run(sys.executable, 'gen_ninja.py')
    run(ninja, '-j', a.j, 'ClashOfNinja2.vpk')
    print('\nDone:', ROOT / 'ClashOfNinja2.vpk')


main()
