import math,struct,zlib
N=128; S=3
pal=[(24,28,44),(242,120,24),(255,196,84),(250,246,236),(133,74,34),(60,66,92)]
def at(x,y):
    dx,dy=x-64,y-64; r=math.hypot(dx,dy)
    if r>58: return 0
    if r>52: return 2
    a=math.atan2(dy,dx); k=(r/9.0-a/(2*math.pi))%1.0
    return 3 if r<50 and k<0.42 else 1
rows=b''
for y in range(N):
    rows+=b'\0'+bytes(max(set(c),key=c.count) for x in range(N) for c in [[at(x+(i+.5)/S,y+(j+.5)/S) for i in range(S) for j in range(S)]])
def ch(t,d): return struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d))
open('sce_sys/icon0.png','wb').write(b'\x89PNG\r\n\x1a\n'+ch(b'IHDR',struct.pack('>IIBBBBB',N,N,8,3,0,0,0))+ch(b'PLTE',b''.join(bytes(c) for c in pal))+ch(b'IDAT',zlib.compress(rows,9))+ch(b'IEND',b''))
