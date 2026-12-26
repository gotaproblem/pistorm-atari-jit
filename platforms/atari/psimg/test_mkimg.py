# Writes GEM .IMG test pictures (every run type: vertical, pattern, literal,
# solid; XIMG palette and plain mono) with the RGB each must decode to.
import struct, random, sys
D = sys.argv[1] + '/'
random.seed(7)
def enc_plane_row(row, patlen):
    out=bytearray(); i=0; n=len(row)
    while i<n:
        b=row[i]
        # solid run
        if b in (0,255):
            j=i
            while j<n and row[j]==b and j-i<127: j+=1
            if j-i>=2: out.append((0x80 if b==255 else 0)|(j-i)); i=j; continue
        # pattern run
        if i+2*patlen<=n:
            pat=row[i:i+patlen]; k=1
            while i+(k+1)*patlen<=n and row[i+k*patlen:i+(k+1)*patlen]==pat and k<255: k+=1
            if k>=2: out+=bytes([0,k])+pat; i+=k*patlen; continue
        # literal
        j=i+1
        while j<n and j-i<255 and row[j] not in (0,255): j+=1
        out+=bytes([0x80,j-i])+row[i:j]; i=j
    return out
def make(w,h,planes,pixels,pal=None,patlen=2):
    rowb=(w+7)//8
    hdrw=8+(3+3*(1<<planes) if pal else 0)
    hd=struct.pack('>8H',1,hdrw,planes,patlen,85,85,w,h)
    if pal:
        hd+=b'XIMG'+struct.pack('>H',0)
        for r,g,b in pal: hd+=struct.pack('>3H',r*1000//255,g*1000//255,b*1000//255)
    data=bytearray(); y=0
    lines=[]
    for y in range(h):
        planesb=[]
        for pl in range(planes):
            row=bytearray(rowb)
            for x in range(w):
                if (pixels[y][x]>>pl)&1: row[x>>3]|=0x80>>(x&7)
            planesb.append(bytes(row))
        lines.append(b''.join(enc_plane_row(bytearray(r),patlen) for r in planesb))
    y=0
    while y<h:
        k=1
        while y+k<h and lines[y+k]==lines[y] and k<255: k+=1
        if k>1: data+=bytes([0,0,0xFF,k])
        data+=lines[y]; y+=k
    return hd+data
w,h=37,23
pix=[[ (x//5 + y//4)%16 if y<10 else (x*3)%16 if y<15 else 5 for x in range(w)] for y in range(h)]
pal=[(random.randrange(256),random.randrange(256),random.randrange(256)) for _ in range(16)]
open(D+'c16.img','wb').write(make(w,h,4,pix,pal))
open(D+'c16.exp','wb').write(bytes(c for row in pix for v in row for c in [pal[v][0]*1000//255*255//1000,pal[v][1]*1000//255*255//1000,pal[v][2]*1000//255*255//1000]))
mono=[[1 if ((x^y)&4) or x<3 else 0 for x in range(50)] for y in range(17)]
open(D+'mono.img','wb').write(make(50,17,1,mono,None,1))
open(D+'mono.exp','wb').write(bytes(c for row in mono for v in row for c in ([0,0,0] if v else [255,255,255])))
