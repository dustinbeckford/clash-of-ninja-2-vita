"""Builds the Vita app from your own disc image:  python build.py "My Game.iso"
A game that has its text in two languages on two discs takes both:  python build.py "One.iso" "Other.iso"

VITASDK must name a VitaSDK installation (https://vitasdk.org). Everything made from the disc stays in out/ (never share it, nor the .vpk).
On Windows ninja and the disc tools are fetched into deps/ if they are missing; elsewhere put `ninja` and `dtk` in PATH."""
import argparse, hashlib, os, pathlib, shutil, subprocess, sys, tarfile, urllib.request, zipfile
from games import GAMES

ROOT = pathlib.Path(__file__).resolve().parent
NAME, GAME = next(iter(GAMES.items()))   # changed by main() to the one that is being built
# A game whose other language is a published patch for the same disc: which patch. The player brings only the original disc.
PATCHES = {'scon4': ('https://github.com/NicholasMoser/SCON4-Releases/releases/download/2.1.0/patches.zip', '84ad041a0fe221961b3ea8a7c2c5236e601009d22ef16471d8f898ccd0690918')}
PACKAGES = 'https://github.com/vitasdk/packages/releases/download/master/'
LIBS = ('vitaGL', 'vitaShaRK', 'SceShaccCgExt', 'libmathneon')
TOOLS = {'ninja': ('https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip', '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65'),
         'dtk': ('https://github.com/encounter/decomp-toolkit/releases/download/v1.8.4/dtk-windows-x86_64.exe', '6a693e95aa4d30acccc673343302a4abdfa3146bd0fb15cb1a2bce924cbc782a'),
         'nodtool': ('https://github.com/encounter/nod/releases/download/v2.0.0-alpha.12/nodtool-windows-x86_64.exe', 'f65de62c44f0ad5d179eff85bd1e92099713ffacbf717f651fb761129a25c7bc')}


def tool(name):
    exe = ROOT / 'deps' / (name + '.exe')
    found = shutil.which(name) or (str(exe) if exe.exists() else None)
    if found or os.name != 'nt':
        return found or sys.exit(f'{name} was not found in PATH.')
    print('downloading', name)
    url, sha = TOOLS[name]
    got = exe.with_suffix('.new')
    urllib.request.urlretrieve(url, got)
    if hashlib.sha256(got.read_bytes()).hexdigest() != sha:
        sys.exit(f'{name} did not arrive as expected. Run this again.')
    if url.endswith('.zip'):
        with zipfile.ZipFile(got) as z:
            exe.write_bytes(z.read(name + '.exe'))
        got.unlink()
    else:
        got.replace(exe)
    return str(exe)


def run(*cmd):
    subprocess.run([str(c) for c in cmd], cwd=ROOT, check=True)


def unpack_wii(disc, work):
    """A Wii disc is encrypted. nodtool unpacks its game partition, and wii_disc.py makes one image of that, which the Vita can read."""
    tree, image = ROOT / 'out/disc', ROOT / 'out/game.iso'
    if not image.exists():
        print('unpacking the disc (several minutes)')
        shutil.rmtree(tree, ignore_errors=True)
        run(tool('nodtool'), 'extract', '-q', disc, tree)
        with open(tree / 'sys/boot.bin', 'rb') as f:
            found = f.read(6).decode('ascii', 'replace')
        if found != GAME['disc']:
            sys.exit(f'This disc is {found}; {GAME["name"]} is {GAME["disc"]}.')
        shutil.copy2(tree / 'sys/main.dol', work / 'build/main.dol')
        print('making game.iso for the Vita (several minutes)')
        run(sys.executable, 'wii_disc.py', tree, image)
        shutil.rmtree(tree, ignore_errors=True)
    if hashlib.sha1((work / 'build/main.dol').read_bytes()).hexdigest() != GAME['sha1']:
        sys.exit(f'The program on this disc is a different version of {GAME["name"]}. If you changed discs, delete the out folder first.')
    return image


def main():
    ap = argparse.ArgumentParser(description=f'Builds {GAME["vpk"]}.vpk from your own disc image of {GAME["name"]}.')
    ap.add_argument('disc', type=pathlib.Path, nargs='+', help='your disc image: ' + ('.iso, .wbfs, .rvz or .ciso' if GAME.get('wii') else 'a plain .iso, .gcm or .ciso'))
    ap.add_argument('-j', type=int, default=max(1, (os.cpu_count() or 4) * 2 // 3), help='jobs at once')
    a = ap.parse_args()
    if ' ' in str(ROOT) and os.name != 'nt':
        sys.exit('Move this folder to a path without spaces.')
    home = pathlib.Path(os.environ.get('VITASDK') or pathlib.Path.home() / 'vitasdk')
    if not any((home / 'bin').glob('arm-vita-eabi-g++*')):
        sys.exit('Set VITASDK to your VitaSDK folder first: https://vitasdk.org')
    os.environ['VITASDK'] = home.as_posix()
    (ROOT / 'deps').mkdir(exist_ok=True)
    for d in LIBS:
        if not (ROOT / 'deps' / d / 'lib').is_dir():
            print('downloading', d)
            f = ROOT / 'deps' / (d + '.tar.xz')
            urllib.request.urlretrieve(PACKAGES + f.name, f)
            with tarfile.open(f) as t:
                t.extractall(ROOT / 'deps' / d, filter='data')
    ninja = tool('ninja')

    # The programs to build, the first game's last: its app takes the others in.
    todo = {}
    for d in a.disc:
        found = disc_id(d)
        name = next((n for n, g in GAMES.items() if g['disc'] == found), None) if len(GAMES) > 1 else NAME
        if name in PATCHES:
            sys.exit(f'{d} is already patched. Use your original disc ({next(iter(GAMES.values()))["disc"]}): the English version is made from it.')
        if not name:
            sys.exit(f'{d} is disc {found}. This project builds ' + ' and '.join(f'{g["name"]} ({g["disc"]})' for n, g in GAMES.items() if n not in PATCHES) + '.')
        todo[name] = d
    patched = [n for n in GAMES if n in PATCHES]
    for n in patched:
        todo[n] = english_part(n, next(iter(todo.values())))
    done = []
    for name in sorted(todo, key=lambda n: -list(GAMES).index(n)):
        done.append(build(name, todo[name], ninja, a.j))
    vpk, disc, folder = done[-1]
    print(f'\nDone: {ROOT / vpk}.vpk\nInstall it with VitaShell, and put {"your disc image and out/english.dat" if patched else "your disc images" if len(done) > 1 else disc} into ux0:data/{folder}/iso/')


def english_part(name, image):
    """out/english.dat: what the patch adds to the disc. The game reads it together with the disc."""
    url, sha = PATCHES[name]
    patch, dat = ROOT / 'deps' / f'patch-{name}.zip', ROOT / 'out/english.dat'
    if not (patch.exists() and hashlib.sha256(patch.read_bytes()).hexdigest() == sha):
        print('downloading the English patch from the SCON4 team (121 MB)')
        urllib.request.urlretrieve(url, patch)
        if hashlib.sha256(patch.read_bytes()).hexdigest() != sha:
            sys.exit('The English patch did not arrive as expected. Run this again.')
    print('adding the English version to your disc')
    dat.parent.mkdir(exist_ok=True)
    run(sys.executable, 'gcn-recomp/recomp/english_disc.py', image.resolve(), patch, dat)
    return dat


def disc_id(path):
    with open(path, 'rb') as f:
        head = f.read(4)
        f.seek(0x8000 if head == b'CISO' else 0)
        return f.read(6).decode('ascii', 'replace')


def build(name, image, ninja, jobs):
    global NAME, GAME
    NAME, GAME = name, GAMES[name]
    work = ROOT / 'out/work' / name
    for d in ('build', 'analysis', 'recomp', 'dtk'):
        (work / d).mkdir(parents=True, exist_ok=True)
    disc = 'your disc image'
    if GAME.get('wii'):
        disc = unpack_wii(image.resolve(), work)
    else:
        run(sys.executable, 'gcn-recomp/recomp/extract_dol.py', image.resolve(), work / 'build/main.dol', GAME['disc'], GAME['sha1'])
    print("finding the program's functions")
    if (ROOT / 'scripts/findfuncs.py').exists():
        run(sys.executable, 'scripts/findfuncs.py', work / 'build/main.dol', work / 'analysis/symbols.txt')
    else:
        run(sys.executable, 'scripts/functions.py', work / 'build/main.dol', tool('dtk'), work / 'analysis/symbols.txt', work / 'dtk', NAME)
    tables = ROOT / 'tables' / NAME
    for f in (tables if tables.is_dir() else ROOT / 'tables').iterdir():
        shutil.copy2(f, work / 'recomp' / f.name)
    for f in GAME.get('assets', ()):
        if (ROOT / f).exists():
            shutil.copy2(ROOT / f, work / f)
    print("translating the game's code (a minute or two)")
    if not (ROOT / 'out' / NAME / 'sce_sys/icon0.png').exists():
        art = ROOT / 'sce_sys' / NAME
        shutil.copytree(art if art.is_dir() else ROOT / 'sce_sys', ROOT / 'out' / NAME / 'sce_sys', dirs_exist_ok=True)
    run(sys.executable, 'prepare.py', NAME, work)
    print('compiling (several minutes)')
    run(ninja, '-j', jobs, '-f', f'out/{NAME}/build.ninja', GAME['vpk'] + '.vpk')
    return GAME['vpk'], disc, GAME['folder']


main()
