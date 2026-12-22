# Stray-wait probe (throwaway, docs/research/stray-wait-stacks.md): for each wait stack (action 2) print that thread's kd_buf records before it.
# usage: seq.py file.kdraw [window_us] [--all]   Stray = leaf not in the two blocking stacks / read / thread_start.
import sys,struct,collections
d=open(sys.argv[1],'rb').read(); WIN=float(sys.argv[2]) if len(sys.argv)>2 else 200
hdr=struct.unpack_from('<8sIIIIIIIIII',d,0); numer,denom=hdr[4],hdr[5]; pid=hdr[6]
n=(len(d)-48)//64
R=[struct.unpack_from('<QQQQQQIIQ',d,48+64*i) for i in range(n)]
def us(t): return t*numer/denom/1000
def name(dbg):
    e=dbg&~3; f=dbg&3
    k={0x01400000:'SCHED',0x01400008:'HANDOFF',0x01400018:'MAKE_RUNNABLE',0x25090004:'LZ_WAITSAMPLE',0x25000000:'GENERIC',0x25020010:'CS_UDATA',0x25020018:'CS_UHDR',0x2502001c:'CS_ERROR',0x25090008:'LZ_MKRUNNABLE'}
    s=k.get(e) or ('%08x'%e)
    return s+{0:'',1:'.start',2:'.end',3:'.?'}[f]
# find wait stacks
pend={};act={};waits=[]
for i,(ts,a1,a2,a3,a4,tid,dbg,cpu,_) in enumerate(R):
    e=dbg&~3
    if e==0x25000000 and dbg&1: act[tid]=(a2,i)
    elif e==0x25020018: pend[tid]=dict(user=a2,tot=a2+a4,got=[],i0=i,act=act.get(tid,(None,i))[0],gi=act.get(tid,(None,i))[1],ts=ts)
    elif e==0x25020010 and tid in pend:
        p=pend[tid]; p['got']+= [a1,a2,a3,a4]
        if len(p['got'])>=p['tot']:
            p['fr']=p['got'][:p['user']]; p['iend']=i
            if p['act']==2: waits.append((tid,p))
            del pend[tid]
print('wait stacks',len(waits))
common=collections.Counter(tuple(p['fr'][:3]) for t,p in waits)
def stray(p):
    return common[tuple(p['fr'][:3])]<=20
sel=[(t,p) for t,p in waits if stray(p)]
print('stray (stack seen <=20 times)',len(sel))
for tid,p in sel:
    print('\n=== thread',tid,'stack',[hex(x&0x7fffffffffff) for x in p['fr'][:4]],'t=%.1f us'%us(p['ts']))
    last_lz=None
    for j in range(p['iend'],-1,-1):
        pass
    lo=p['gi']
    # walk back until 3 records of this thread's SCHED/LZ appear and window exceeded
    i0=p['gi']
    start=i0
    while start>0 and us(R[i0][0]-R[start][0])<WIN: start-=1
    for j in range(start,p['iend']+1):
        ts,a1,a2,a3,a4,t,dbg,cpu,_=R[j]
        e=dbg&~3
        interesting = (t==tid and e in (0x25000000,0x25090004,0x25020018,0x25020010,0x01400000,0x01400008)) or (e in (0x01400000,0x01400008) and a2==tid) or (e==0x01400018 and a1==tid)
        if interesting:
            extra=''
            if e in (0x01400000,0x01400008): extra=' reason=%#x in=%d outprio=%d inprio=%d'%(a1,a2,a3,a4)
            if e==0x25090004: extra=' wait=%.1fus runnable=%.1fus running=%.1fus'%(us(a1),us(a2),us(a3))
            if e==0x01400018: extra=' woken=%d prio=%d waitres=%d'%(a1,a2,a3)
            if e==0x25000000: extra=' what=%d action=%d'%(a1,a2)
            print('  %+10.1fus cpu%2d tid=%d %s%s'%(us(ts-p['ts']),cpu,t,name(dbg),extra))
