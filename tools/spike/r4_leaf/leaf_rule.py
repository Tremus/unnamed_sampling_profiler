import sys,collections,bisect,struct;sys.path.insert(0,__import__('os').path.dirname(__import__('os').path.abspath(__file__)))
from cache import *
from parse import load
c=Cache()
EXE=__import__('os').path.join(__import__('os').path.dirname(__file__),'../../../build/spike_target')
exedata=open(EXE,'rb').read()
M=0x7fffffffffff
class Mod: pass
def build(read,base,name,exe=False):
    m=Mod(); m.name=name; m.base=base; m.read=read
    mo=parse_macho(read,base) if not exe else parse_macho(lambda a,n: exedata[a-0x100000000:a-0x100000000+n],base)
    m.mo=mo
    m.text=[(s[1],s[1]+s[2]) for s in mo['segs'] if s[0]=='__TEXT'][0]
    # function starts
    fs=[]
    if mo['fstarts']:
        off,sz=mo['fstarts']
        if exe: raw=exedata[off:off+sz]
        else:
            lo=[s for s in mo['segs'] if s[0]=='__LINKEDIT'][0]; raw=read(lo[1]+(off-lo[3]),sz)
        o=0;cur=base
        while o<sz:
            v,o=uleb(raw,o)
            if v==0:break
            cur+=v;fs.append(cur)
    m.fs=fs
    m.stubs=[(a,a+s) for (sg,sn),(a,s) in mo['sects'].items() if sn in('__stubs','__auth_stubs')]
    ent=[]
    if ('__TEXT','__unwind_info') in mo['sects']:
        ua,us=mo['sects'][('__TEXT','__unwind_info')]
        b=read(ua,us) if not exe else exedata[ua-0x100000000:ua-0x100000000+us]
        ent=[(base+f,e) for f,e in parse_unwind(b,base)]
    m.ue=ent; m.ua=[a for a,_ in ent]
    return m
mods={}
def module(pc,exe_slide):
    if 0x102000000<=pc<0x103000000 and (pc-exe_slide)>=0x100000000 and pc-exe_slide<0x100010000:
        k='exe'
        if k not in mods: mods[k]=build(None,0x100000000,'spike_target',True); 
        return mods[k],pc-exe_slide
    u=pc-SLIDE
    r=c.image_for(u)
    if not r: return None,0
    a,path=r
    if a not in mods:
        mods[a]=build(c.read,a,path.split('/')[-1])
    m=mods[a]
    if not (m.text[0]<=u<m.text[1]): return None,0
    return m,u
def rd32(m,exe,ua):
    if exe: return struct.unpack_from('<I',exedata,ua-0x100000000)[0]
    b=c.read(ua,4); return struct.unpack('<I',b)[0] if b else None
def fstart(m,ua):
    i=bisect.bisect_right(m.fs,ua)-1
    return m.fs[i] if i>=0 else None
def enc(m,ua):
    i=bisect.bisect_right(m.ua,ua)-1
    return m.ue[i][1] if i>=0 else None
# ---- instruction classes
def is_setup(i): return (i&0xFFC003FF)==0x910003FD   # add x29, sp, #imm  (mov x29, sp)
def is_stp_fplr(i): return (i&0xFE407FFF)==0xA8007BFD  # stp x29,x30,[sp,...] pre/post/offset (mask)
def is_ldp_fplr(i): return (i&0xFE407FFF)==0xA8407BFD
def is_ret(i): return (i&0xFFFFFC1F)==0xD65F0000 or i in (0xD65F0FFF,0xD65F0BFF)
def is_epi_class(i):
    if (i&0xFFC003FF)==0x910003FF: return True        # add sp,sp,#imm
    if (i&0x3B400000)==0x28400000 and ((i>>5)&31)==31: return True   # ldp (any size) [sp..]
    if (i&0xFFC003E0)==0xF94003E0 and False: return True
    if (i&0xBFC003E0)==0xB94003E0 and False: return True
    if (i&0xFFE0FFE0)==0xF8400FE0: return True
    if (i&0xFFC003E0)==0xF94003E0: return True
    if i in (0xD50323FF,0xD503233F): return True      # autibsp / autiasp
    return False
def is_call(i): return (i&0xFC000000)==0x94000000 or (i&0xFFFFFC1F)==0xD63F0000 or (i&0xFEFFF800)==0xD63F0800
def call_target(i,addr):
    if (i&0xFC000000)==0x94000000:
        imm=i&0x3ffffff
        if imm&0x2000000: imm-=1<<26
        return addr+imm*4
    return None
def decide(m,exe,ua,lr_ok=True):
    """return (splice, why). ua = unslid pc"""
    fs=fstart(m,ua)
    i0=bisect.bisect_right(m.ua,ua)-1
    e=m.ue[i0][1] if i0>=0 and fs is not None and m.ue[i0][0]>=fs else None
    mode=(e>>24)&0xf if e is not None else None
    if fs is None: return False,'nofunc'
    if mode==2: return True,'frameless'
    # scan prologue for fp setup
    setup=None;stp=None
    for k in range(16):
        a=fs+4*k; i=rd32(m,exe,a)
        if i is None: break
        if is_stp_fplr(i) and stp is None: stp=a
        if is_setup(i): setup=a;break
    if setup is None and mode==4:
        return False,'frame_nosetup'      # FRAME mode: trust that fp is set
    if setup is None:
        return True,'nosetup(enc%s)'%(hex(e) if e is not None else 'none')
    if ua<=setup: return True,'prologue'
    # epilogue: scan backwards over epilogue-class insns for ldp x29,x30
    a=ua-4
    for k in range(8):
        if a<fs: break
        i=rd32(m,exe,a)
        if is_ldp_fplr(i): return True,'epilogue'
        if not is_epi_class(i): break
        a-=4
    return False,'frame'
def classify(path,action=1):
    h,s=load(path)
    cands=collections.Counter(g[0] for _,_,a,g in s if a==1 and 0x100000000<=g[0]<0x1f0000000 and g[0]<0x180000000)
    p=cands.most_common(1)[0][0]
    exe_slide=(p-0x100000000)&~0x3fff
    print('exe slide',hex(exe_slide))
    R=collections.Counter({'why_epilogue':0}); ex=collections.defaultdict(list)
    for tid,ts,a,g in s:
        if a!=action: continue
        fr=[x&M for x in g[:-1]]; lr=g[-1]&M
        while fr and fr[-1]==0: fr.pop()
        if len(fr)<1: continue
        if len(fr)<2: R['one_frame_stacks']+=1; R['one_frame_lr_zero']+=(lr==0)
        R['samples>=2frames']+=len(fr)>=2
        f1=fr[1] if len(fr)>1 else None
        pc=fr[0]
        m,ua=module(pc,exe_slide)
        lm,lua=module(lr,exe_slide) if lr else (None,0)
        # spike's measure
        if lr==f1: spike='second'
        elif lm is not None and lm is m and fstart(m,lua)==fstart(m,ua): spike='in_leaf'
        else: spike='elsewhere'
        R['spike_'+spike]+=1
        if not m: R['nomod']+=1; R['nomod_lr==f1']+=(lr==f1); continue
        sp,why=decide(m,m.name=='spike_target',ua)
        callok=False; t=None; i=None
        if lm:
            i=rd32(lm,lm.name=='spike_target',lua-4)
            callok=i is not None and is_call(i)
            if callok: t=call_target(i,lua-4)
        # truth: lr is a return address of a call that entered pc's function (directly or via stub/island), and lr is not already frame 1
        truth=False
        if callok and lr!=f1:
            if t is None: truth=not(lm is m and fstart(m,lua-4)==fstart(m,ua))
            elif lm is m and fstart(m,t)==fstart(m,ua): truth=True
            elif any(a0<=t<b0 for a0,b0 in lm.stubs): truth=not(lm is m and fstart(m,lua-4)==fstart(m,ua))
            elif not(lm.text[0]<=t<lm.text[1]): truth=True    # stub island / other image
        own=bool(lm is m and lm is not None and fstart(m,lua-1)==fstart(m,ua))
        R['lr_in_own_function']+=own; R['own_would_splice']+=(sp and own and lr!=f1 and callok)
        if own: sp=False
        r_raw=sp
        r_eq=sp and lr!=f1
        r_full=sp and lr!=f1 and callok
        R['rule_raw_splice']+=r_raw; R['rule_ne_second']+=r_eq; R['rule_final']+=r_full; R['truth_missing']+=truth
        R['TP']+=r_full and truth; R['FP']+=r_full and not truth; R['FN']+=truth and not r_full
        R['raw_would_duplicate(lr==frame1)']+= sp and lr==f1
        R['why_'+why.split('(')[0]]+=1
        if r_full: R['final_by_'+why.split('(')[0]+'_enc_'+(hex(enc(m,ua)&0x0f000000) if enc(m,ua) is not None else 'none')]+=1
        if r_raw and not r_full: R['raw_not_final_by_'+why.split('(')[0]+'_lr==f1:%s_callok:%s'%(lr==f1,callok)]+=1
        key=('FP' if r_full and not truth else 'FN' if truth and not r_full else 'ok')
        if key!='ok' and len(ex[key])<8: ex[key].append((hex(pc),m.name,hex(ua-m.base),why,hex(lr),hex(f1) if f1 else None,spike,hex(t) if t else None,fstart(lm,lua-4) is not None and hex(fstart(lm,lua-4)-lm.base) if lm else None))
    return R,ex
if __name__=='__main__':
    for act,nm in ((1,'on-cpu'),(2,'wait')):
        print('=====',nm)
        R,ex=classify(sys.argv[1],act)
        for k,v in sorted(R.items()): print(k,v)
        for k,v in ex.items():
            for e in v: print(k,e)
