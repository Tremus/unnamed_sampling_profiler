import mmap,struct,os,bisect
DIR='/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/'
BASE='dyld_shared_cache_arm64e'
SLIDE=0x1bbf4000
class Cache:
    def __init__(s):
        s.files=[];s.maps=[]
        s._add(DIR+BASE)
        h=s.files[0]
        sao,sac=struct.unpack_from('<II',h,0x188)
        for i in range(sac):
            suf=bytes(h[sao+i*56+24:sao+i*56+56]).split(b'\0')[0].decode()
            s._add(DIR+BASE+suf)
        io,ic=struct.unpack_from('<II',h,0x1c0)
        s.images=[]
        for i in range(ic):
            a,_,_,po=struct.unpack_from('<QQQI',h,io+i*32)
            path=bytes(h[po:po+256]).split(b'\0')[0].decode()
            s.images.append((a,path))
        s.images.sort()
        s.addrs=[a for a,_ in s.images]
    def _add(s,p):
        f=open(p,'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); s.files.append(m)
        fi=len(s.files)-1
        mo,mc=struct.unpack_from('<II',m,0x10)
        for i in range(mc):
            a,sz,fo=struct.unpack_from('<QQQ',m,mo+i*32)
            s.maps.append((a,sz,fo,fi))
    def read(s,a,n):
        for ad,sz,fo,fi in s.maps:
            if ad<=a<ad+sz:
                o=fo+a-ad; return s.files[fi][o:o+n]
        return None
    def image_for(s,a):
        i=bisect.bisect_right(s.addrs,a)-1
        return s.images[i] if i>=0 else None
def parse_macho(read,base):
    """read(addr,n)->bytes. returns dict: text range, sections, function starts"""
    h=read(base,32); ncmds,sizeofcmds=struct.unpack_from('<II',h,16)
    cmds=read(base+32,sizeofcmds); off=0; segs=[]; sects={}; fstarts=None; linkedit=None
    for _ in range(ncmds):
        cmd,sz=struct.unpack_from('<II',cmds,off)
        if cmd==0x19:
            name=cmds[off+8:off+24].split(b'\0')[0].decode()
            vmaddr,vmsize,fileoff,filesize=struct.unpack_from('<QQQQ',cmds,off+24)
            segs.append((name,vmaddr,vmsize,fileoff,filesize))
            nsect=struct.unpack_from('<I',cmds,off+64)[0]
            for k in range(nsect):
                so=off+72+k*80
                sn=cmds[so:so+16].split(b'\0')[0].decode(); sg=cmds[so+16:so+32].split(b'\0')[0].decode()
                saddr,ssize=struct.unpack_from('<QQ',cmds,so+32)
                sects[(sg,sn)]=(saddr,ssize)
        elif cmd==0x26: fstarts=struct.unpack_from('<II',cmds,off+8)
        off+=sz
    return dict(segs=segs,sects=sects,fstarts=fstarts)
def uleb(b,o):
    r=0;sh=0
    while True:
        x=b[o];o+=1;r|=(x&0x7f)<<sh;sh+=7
        if not x&0x80:return r,o
def parse_unwind(b,text_base):
    """b = bytes of __unwind_info. returns sorted list of (func_off, encoding, lsda_flag) as offsets from text base"""
    ver,ceo,cec,peo,pec,ieo,ic=struct.unpack_from('<7I',b,0)
    assert ver==1
    common=struct.unpack_from('<%dI'%cec,b,ceo)
    ents=[]
    idx=[struct.unpack_from('<III',b,ieo+i*12) for i in range(ic)]
    for i,(fo,slo,lso) in enumerate(idx[:-1]):
        if slo==0: continue
        kind=struct.unpack_from('<I',b,slo)[0]
        if kind==2:
            eo,ec=struct.unpack_from('<HH',b,slo+4)
            for k in range(ec):
                f,e=struct.unpack_from('<II',b,slo+eo+k*8); ents.append((f,e))
        elif kind==3:
            eo,ec,eeo,eec=struct.unpack_from('<HHHH',b,slo+4)
            local=struct.unpack_from('<%dI'%eec,b,slo+eeo)
            for k in range(ec):
                w=struct.unpack_from('<I',b,slo+eo+k*4)[0]
                f=fo+(w&0xffffff); ei=w>>24
                e=common[ei] if ei<cec else local[ei-cec]
                ents.append((f,e))
    ents.sort()
    return ents
