import pathlib,os
root=pathlib.Path('.'); rt=root/'gcn-recomp/runtime'
# Run by build.py. VITASDK: the SDK. PC_GXX_DIR: a MinGW-w64 bin folder, for the PC test builds only.
sdk=pathlib.Path(os.environ['VITASDK']).as_posix(); tools=os.environ.get('PC_GXX_DIR','')
tools=pathlib.Path(tools).as_posix()+'/' if tools else ''
gen=sorted((root/'game/gen').glob('recomp_*.c'))
pct=[root/'gcn-recomp/vita'/f for f in('pc_profile.cpp','pc_shaders.cpp','shadergen_vita.cpp')]
core=[f for f in [*rt.glob('*.cpp'),*(rt/'hw').glob('*.cpp'),*(rt/'gx').glob('*.cpp')] if f.name not in
 ('main.cpp','input_map.cpp','ffb.cpp','audio.cpp','audio_sdl.cpp','png.cpp','record.cpp','render_gl.cpp','gl_load.cpp','shadergen.cpp','host_profile.cpp' if False else '')]
inc='-Igcn-recomp/runtime -Igcn-recomp/vita -Igame/gen'
defs='-DGCN_SMALL_MEM -DGCN_GAME_TITLE=\\"ClashOfNinja2\\" -DGCN_DISC_ID=\\"GNUEDA\\" -DGCN_GAME_FPS=60'
gf='-std=gnu11 -O2 -fno-strict-aliasing -ffp-contract=off -fwrapv -w'; xf='-std=gnu++20 -O2 -Wall -Wno-unused-function'
arm='-mthumb -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard'
o=[]
def tool(n,cc,cxx,fl,iso):
    for r,c,f in(('c',cc,gf),('x',cxx,xf)):
        o.append(f'rule {n}_{r}\n  command = {c} {f} {fl}$extra {defs} -DGCN_DEFAULT_ISO=\\"{iso}\\" {inc} -MMD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n  description = {n} $in\n')
tool('vita',f'{sdk}/bin/arm-vita-eabi-gcc',f'{sdk}/bin/arm-vita-eabi-g++',arm,'ux0:data/clashofninja2/disc')
tool('pc',f'{tools}gcc',f'{tools}g++','','disc')
o.append(f'rule vita_link\n  command = {sdk}/bin/arm-vita-eabi-g++ -Wl,-q $in -lSceRtc_stub -lSceLibKernel_stub -lpthread -lm -o $out\n')
o.append(f'rule pc_link\n  command = {tools}g++ -static $in -ldbghelp -lws2_32 -o $out\n')
# GCC does no float arithmetic in NEON without this flag, not even on vector types: it takes
# them apart into scalars. Reordering and reciprocals stay off, so results stay close.
neon='\n  extra = $ -funsafe-math-optimizations -fno-associative-math -fno-reciprocal-math'
def objs(n,files):
    r=[]
    for f in files:
        d=f'build/{n}/{f.relative_to(root).as_posix()}.o'.replace('gcn-recomp/','').replace('game/','')
        o.append(f'build {d}: {n}_{"c" if f.suffix==".c" else "x"} {f.relative_to(root).as_posix()}'+(neon if n=='vita' and f.name=='xf.cpp' else '')); r.append(d)
    return ' '.join(r)
vc=[f for f in core if f.name!='platform.cpp']+[root/'gcn-recomp/vita/platform_vita.cpp']
o.append('build build/vita/bench.elf: vita_link '+objs('vita',gen+vc)); o.append('build build/pc/bench.exe: pc_link '+objs('pc',gen+core+pct))
B=f'{sdk}/bin'; dep=' '.join(f'-Ideps/{d}/include' for d in('vitaGL','vitaShaRK'))
o.append(f'rule app_x\n  command = {B}/arm-vita-eabi-g++ {xf} {arm} {defs} {inc} -Igcn-recomp/vita {dep} -MMD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n')
libs='-Ldeps/vitaGL/lib -Ldeps/vitaShaRK/lib -Ldeps/SceShaccCgExt/lib -Ldeps/libmathneon/lib -lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -ltaihen_stub -lScePerf_stub_weak '+' '.join(f'-lSce{n}_stub' for n in('ShaccCg','Gxm','Display','Ctrl','Audio','AppMgr','AppUtil','CommonDialog','Power','KernelDmacMgr','AppMgr','Rtc','Sysmodule','LibKernel'))+' -lpthread -lm'
o.append(f'rule app_link\n  command = {B}/arm-vita-eabi-g++ -Wl,-q -Wl,-z,nocopyreloc -Wl,--undefined=pthread_cancel -Wl,--undefined=pthread_once -Wl,--wrap=fprintf,--wrap=vfprintf,--wrap=printf,--wrap=vprintf,--wrap=fputs,--wrap=puts,--wrap=fputc,--wrap=putc,--wrap=putchar,--wrap=fwrite,--wrap=fflush,--wrap=__malloc_lock,--wrap=__malloc_unlock,--wrap=pthread_mutex_init,--wrap=pthread_mutex_destroy,--wrap=pthread_mutex_lock,--wrap=pthread_mutex_trylock,--wrap=pthread_mutex_unlock,--wrap=pthread_cond_init,--wrap=pthread_cond_destroy,--wrap=pthread_cond_wait,--wrap=pthread_cond_timedwait,--wrap=pthread_cond_signal,--wrap=pthread_cond_broadcast -Wl,-Map,build/vita/app.map $in -Wl,--start-group {libs} -Wl,--end-group -o $out\n')
o.append(f'rule velf\n  command = {B}/vita-elf-create $in $out\nrule self\n  command = {B}/vita-make-fself -c $in $out\nrule sfo\n  command = {B}/vita-mksfoex -s TITLE_ID=NCON00002 -s APP_VER=00.32 -d ATTRIBUTE2=12 "Clash of Ninja 2 Recomp" $out\nrule vpk\n  command = {B}/vita-pack-vpk -s build/vita/param.sfo -b build/vita/eboot.bin -a sce_sys/icon0.png=sce_sys/icon0.png $out\n')
app=[]
for f in [rt/'audio.cpp',*(rt.parent/'vita').glob('*_vita.cpp')]:
    if f.name=='platform_vita.cpp': continue
    d=f'build/vita/app/{f.name}.o'; o.append(f'build {d}: app_x {f.as_posix()}'); app.append(d)
skip=('bench_main','audio_stub','render_stub')
vgen=sorted((root/'game/genopt').glob('recomp_*.c')); objs('vita',vgen)
shared=[f'build/vita/{f.relative_to(root).as_posix()}.o'.replace('gcn-recomp/','').replace('game/','') for f in vgen+vc if f.stem not in skip]
o.append('build build/vita/app.elf: app_link '+' '.join(app+shared))
o.append('build build/vita/app.velf: velf build/vita/app.elf\nbuild build/vita/eboot.bin: self build/vita/app.velf\nbuild build/vita/param.sfo: sfo\nbuild ClashOfNinja2.vpk: vpk build/vita/eboot.bin build/vita/param.sfo sce_sys/icon0.png')
genopt=sorted((root/'game/genopt').glob('recomp_*.c'))
pcrt=[f'build/pc/{f.relative_to(root).as_posix()}.o'.replace('gcn-recomp/','') for f in core+pct]
o.append('build build/pc/benchopt.exe: pc_link '+objs('pc',genopt)+' '+' '.join(pcrt))
(root/'build.ninja').write_text('ninja_required_version = 1.8\n'+'\n'.join(o)+'\n',newline='\n')
