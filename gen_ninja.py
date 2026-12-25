"""Writes out/<game>/build.ninja. Run from this folder: python gen_ninja.py <game>"""
import pathlib,os,sys,shutil
from games import GAMES
game=sys.argv[1]; G=GAMES[game]
root=pathlib.Path('.'); rt=root/'gcn-recomp/runtime'; O=root/'out'/game; B_=f'out/{game}/build'
sdk=pathlib.Path(os.environ.get('VITASDK') or os.path.expanduser('~/vitasdk')).as_posix(); tools=os.environ.get('MINGW_BIN','C:/NarutoRecomp/tools/mingw64/bin')
gen=sorted((O/'gen').glob('recomp_*.c'))
pct=[root/'gcn-recomp/vita'/f for f in('pc_profile.cpp','pc_shaders.cpp','shadergen_vita.cpp')]
core=[f for f in [*rt.glob('*.cpp'),*(rt/'hw').glob('*.cpp'),*(rt/'gx').glob('*.cpp'),*((rt/'wii').glob('*.cpp') if G.get('wii') else ())] if ('reverb' in G or f.name!='reverb_native.cpp') and f.name not in
 ('main.cpp','input_map.cpp','ffb.cpp','audio.cpp','audio_sdl.cpp','png.cpp','record.cpp','render_gl.cpp','gl_load.cpp','shadergen.cpp','host_profile.cpp' if False else '')]
inc='-Igcn-recomp/runtime -Igcn-recomp/vita '+f'-Iout/{game}/gen -Iout/{game} -Igames/{game}'
defs=f'-DGCN_SMALL_MEM -DGCN_GAME_TITLE=\\"{G["vpk"]}\\" -DGCN_DISC_ID=\\"{G["disc"]}\\" -DGCN_GAME_FPS={G.get("fps",60)}'+(' -DGCN_WII' if G.get('wii') else '')

gf='-std=gnu11 -O2 -fno-strict-aliasing -ffp-contract=off -fwrapv -w'; xf='-std=gnu++20 -O2 -Wall -Wno-unused-function'
arm='-mthumb -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard'
o=[]
def tool(n,cc,cxx,fl,iso):
    for r,c,f in(('c',cc,gf),('x',cxx,xf)):
        o.append(f'rule {n}_{r}\n  command = {c} {f} {fl}$extra {defs} -DGCN_DEFAULT_ISO=\\"{iso}\\" {inc} -MMD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n  description = {n} $in\n')
tool('vita',f'{sdk}/bin/arm-vita-eabi-gcc',f'{sdk}/bin/arm-vita-eabi-g++',arm,f'ux0:data/{G["folder"]}/disc')
tool('pc',f'{tools}/gcc',f'{tools}/g++','','disc')
o.append(f'rule vita_link\n  command = {sdk}/bin/arm-vita-eabi-g++ -Wl,-q $in -lSceRtc_stub -lSceLibKernel_stub -lpthread -lm -o $out\n')
o.append(f'rule pc_link\n  command = {tools}/g++ -static $in -ldbghelp -lws2_32 -o $out\n')
# GCC does no float arithmetic in NEON without this flag, not even on vector types: it takes
# them apart into scalars. Reordering and reciprocals stay off, so results stay close.
neon='\n  extra = $ -funsafe-math-optimizations -fno-associative-math -fno-reciprocal-math'
def obj(n,f): return f'{B_}/{n}/{f.relative_to(root).as_posix()}.o'.replace('gcn-recomp/','').replace(f'{n}/out/{game}/',f'{n}/')
def objs(n,files):
    r=[]
    for f in files:
        d=obj(n,f)
        o.append(f'build {d}: {n}_{"c" if f.suffix==".c" else "x"} {f.relative_to(root).as_posix()}'+(neon if n=='vita' and f.name=='xf.cpp' else '')); r.append(d)
    return ' '.join(r)
own=[root/'games'/game/f for f in G.get('sources',())]; core+=own
vc=[f for f in core if f.name!='platform.cpp']+[root/'gcn-recomp/vita/platform_vita.cpp']
o.append(f'build {B_}/vita/bench.elf: vita_link '+objs('vita',gen+vc)); o.append(f'build {B_}/pc/bench.exe: pc_link '+objs('pc',gen+core+pct))
B=f'{sdk}/bin'; dep=' '.join(f'-Ideps/{d}/include' for d in('vitaGL','vitaShaRK'))
o.append(f'rule app_x\n  command = {B}/arm-vita-eabi-g++ {xf} {arm} {defs} {inc} -Igcn-recomp/vita {dep} -MMD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n')
libs='-Ldeps/vitaGL/lib -Ldeps/vitaShaRK/lib -Ldeps/SceShaccCgExt/lib -Ldeps/libmathneon/lib -lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -ltaihen_stub -lScePerf_stub_weak '+' '.join(f'-lSce{n}_stub' for n in('ShaccCg','Gxm','Display','Ctrl','Audio','AppMgr','AppUtil','CommonDialog','Power','KernelDmacMgr','AppMgr','Rtc','Sysmodule','LibKernel'))+' -lpthread -lm'
o.append(f'rule app_link\n  command = {B}/arm-vita-eabi-g++ -Wl,-q -Wl,--defsym=__sce_headroom=0x4000 -Wl,-z,nocopyreloc -Wl,--undefined=pthread_cancel -Wl,--undefined=pthread_once -Wl,--wrap=fprintf,--wrap=vfprintf,--wrap=printf,--wrap=vprintf,--wrap=fputs,--wrap=puts,--wrap=fputc,--wrap=putc,--wrap=putchar,--wrap=fwrite,--wrap=fflush,--wrap=__malloc_lock,--wrap=__malloc_unlock,--wrap=pthread_mutex_init,--wrap=pthread_mutex_destroy,--wrap=pthread_mutex_lock,--wrap=pthread_mutex_trylock,--wrap=pthread_mutex_unlock,--wrap=pthread_cond_init,--wrap=pthread_cond_destroy,--wrap=pthread_cond_wait,--wrap=pthread_cond_timedwait,--wrap=pthread_cond_signal,--wrap=pthread_cond_broadcast -Wl,-Map,{B_}/vita/app.map $in -Wl,--start-group {libs} -Wl,--end-group -o $out\n')
sce=[f'sce_sys/{f}' for f in('icon0.png','pic0.png','livearea/contents/bg0.png','livearea/contents/startup.png','livearea/contents/template.xml')]
pack=[(f'out/{game}/{f}',f) for f in [*sce,*(a for a in G.get('assets',()) if (O/a).exists())]]
if (other:=G.get('other')) and pathlib.Path(f'out/{other}/build/vita/eboot.bin').exists(): pack.append((f'out/{other}/build/vita/eboot.bin','other.self'))   # the program of the game's other language; build that game first
o.append(f'rule velf\n  command = {B}/vita-elf-create $in $out\nrule self\n  command = {B}/vita-make-fself -c $in $out\nrule sfo\n  command = {B}/vita-mksfoex -s TITLE_ID={G["title_id"]} -s APP_VER=00.10 -d ATTRIBUTE2=12 "{G["short"]} Recomp" $out\nrule vpk\n  command = {B}/vita-pack-vpk -s {B_}/vita/param.sfo -b {B_}/vita/eboot.bin '+' '.join(f'-a {a}={b}' for a,b in pack)+' $out\n')
app=[]
for f in [rt/'audio.cpp',*(rt.parent/'vita').glob('*_vita.cpp')]:
    if f.name=='platform_vita.cpp': continue
    d=f'{B_}/vita/app/{f.name}.o'; o.append(f'build {d}: app_x {f.as_posix()}'); app.append(d)
skip=('bench_main','audio_stub','render_stub')
vgen=sorted((O/'genopt').glob('recomp_*.c')); objs('vita',vgen)
shared=[obj('vita',f) for f in vgen+vc if f.stem not in skip]
o.append(f'build {B_}/vita/app.elf: app_link '+' '.join(app+shared))
V=f'{B_}/vita'
o.append(f'build {V}/app.velf: velf {V}/app.elf\nbuild {V}/eboot.bin: self {V}/app.velf\nbuild {V}/param.sfo: sfo\nbuild {G["vpk"]}.vpk: vpk {V}/eboot.bin {V}/param.sfo '+' '.join(a for a,_ in pack))
# counts.exe: the plain translation with a counter in each function (GCN_CALLS, for order_gen.py). Built only when asked for.
o.append(f'rule pcn_c\n  command = {tools}/gcc {gf} -O1 -DGCN_CALLS {defs} -DGCN_DEFAULT_ISO=\\"disc\\" {inc} -c $in -o $out\n  description = counts $in\nrule pcn_x\n  command = {tools}/g++ {xf} -DGCN_CALLS {defs} -DGCN_DEFAULT_ISO=\\"disc\\" {inc} -c $in -o $out\n')
cn=[]
for f in gen: cn.append(f'{B_}/pcn/{f.name}.o'); o.append(f'build {cn[-1]}: pcn_c {f.as_posix()}')
cn.append(f'{B_}/pcn/vi.o'); o.append(f'build {cn[-1]}: pcn_x {(rt/"hw/vi.cpp").as_posix()}')
o.append(f'build {B_}/pc/counts.exe: pc_link '+' '.join(cn+[obj('pc',f) for f in core+pct if f.name!='vi.cpp']))
genopt=sorted((O/'genopt').glob('recomp_*.c'))
pcrt=[obj('pc',f) for f in core+pct]
o.append(f'build {B_}/pc/benchopt.exe: pc_link '+objs('pc',genopt)+' '+' '.join(pcrt))
# cost.exe: benchopt with the cost of every call through a pointer (GCN_COST, runtime/cpu.cpp). Built only when asked for.
o.append(f'rule pcost_x\n  command = {tools}/g++ {xf} -DGCN_CALL_COST {defs} -DGCN_DEFAULT_ISO=\\"disc\\" {inc} -c $in -o $out\nbuild {B_}/pcost/cpu.o: pcost_x {(rt/"cpu.cpp").as_posix()}')
o.append(f'build {B_}/pc/cost.exe: pc_link '+' '.join(f'{B_}/pc/genopt/{f.name}.o' for f in genopt)+f' {B_}/pcost/cpu.o '+' '.join(obj('pc',f) for f in core+pct if f.name!='cpu.cpp'))
(O/'build.ninja').write_text(f'ninja_required_version = 1.8\nbuilddir = {B_}\n'+'\n'.join(o)+'\n',newline='\n')
