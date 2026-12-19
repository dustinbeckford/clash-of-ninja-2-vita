import sys,pathlib
d,out=pathlib.Path(sys.argv[1]),sys.argv[2]
L=(d/'disc.manifest').read_text(encoding='utf8').splitlines()
size=next(int(l.split()[1],16) for l in L if l.startswith('image_size'))
with open(out,'wb') as o:
    for l in L:
        if l.startswith('extent '):
            _,a,n,off,p=l.split(' ',4)
            with open(d/p,'rb') as f: f.seek(int(off,16)); b=f.read(int(n,16))
            assert len(b)==int(n,16),p
            o.seek(int(a,16)); o.write(b)
    o.truncate(size)
print('test image',size,'bytes')
