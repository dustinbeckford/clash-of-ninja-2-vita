"""functions.py <main.dol> <dtk.exe> <symbols.txt out> <work folder> [game]: where the functions of a GameCube program start and end, by
decomp-toolkit. scripts/functions_fix.<game>.json, for a modded program, says what the mod added: dtk is shown a copy without it."""
import hashlib,json,os,re,struct,subprocess,sys
dol,dtk,out,work=sys.argv[1:5]; d=bytearray(open(dol,'rb').read()); os.makedirs(work+'/out',exist_ok=True)
fix=os.path.join(os.path.dirname(os.path.abspath(__file__)),f'functions_fix.{(sys.argv[5:]+[str()])[0]}.json'); fix=json.load(open(fix)) if os.path.exists(fix) else None
if fix:
    u=struct.unpack('>54I',d[:216]); ca,cb=(int(x,16) for x in fix['added'])
    a,o,z=next((u[18+i],u[i],u[36+i]) for i in range(7) if u[18+i]<=ca<u[18+i]+u[36+i])
    for p in range(a,a+z,4):
        k=o+p-a; w=struct.unpack('>I',d[k:k+4])[0]
        if ca<=p<cb: d[k:k+4]=b'\x4e\x80\x00\x20'                    # the added code: returns
        elif w>>26==18 and ca<=p+((w&0x3FFFFFC)^0x2000000)-0x2000000<cb: d[k:k+4]=b'\x60\0\0\0'   # the jumps to it: nothing
open(work+'/main.dol','wb').write(d)
open(work+'/config.yml','w').write(f'object: main.dol\nhash: {hashlib.sha1(d).hexdigest()}\nsymbols: symbols.txt\nsplits: splits.txt\n')
for n in('symbols','splits'): open(f'{work}/{n}.txt','w').close()
r=subprocess.run([os.path.abspath(dtk),'dol','split','config.yml','out'],cwd=work,capture_output=True,text=True,errors='replace')
if r.returncode: sys.exit('dtk could not analyse the program:\n'+r.stdout[-1500:]+r.stderr[-1500:])
L=open(work+'/symbols.txt').read().splitlines()
if fix:
    F=[(int(x,16),int(z,16)) for x,z in fix['functions']]; keep=[]
    for l in L:
        m=re.search(r':0x([0-9A-F]+); // type:function',l)
        if not m or not any(x<=int(m[1],16)<x+z for x,z in F): keep.append(l)
    L=keep+[f'fn_{x:08X} = .text:0x{x:08X}; // type:function size:0x{z:X}' for x,z in F]
    L.sort(key=lambda l:int(re.search(r':0x([0-9A-F]+);',l)[1],16) if re.search(r':0x([0-9A-F]+);',l) else 0)
open(out,'w',newline='\n').write('\n'.join(L)+'\n')
print(sum('type:function' in l for l in L),'functions')
