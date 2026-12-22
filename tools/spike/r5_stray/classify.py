# Stray-wait probe (throwaway, docs/research/stray-wait-stacks.md): classify every wait sample of a .kdraw by what preceded its PERF_LZ_WAITSAMPLE.
# usage: classify.py file.kdraw
import sys,struct,collections
d=open(sys.argv[1],'rb').read()
n=(len(d)-48)//64
R=[struct.unpack_from('<QQQQQQIIQ',d,48+64*i) for i in range(n)]
LZ,GEN,UH,SCHED,HO,MR=0x25090004,0x25000000,0x25020018,0x01400000,0x01400008,0x01400018
lastlz={}     # tid -> (wait,i)
mr_since={}   # tid -> MAKE_RUNNABLE seen since last LZ
selfsw={}     # tid -> index of last self-switch SCHED/HANDOFF
lz_pending={} # tid -> dict for the LZ whose stack hasn't started
tgt={r[5] for r in R if (r[6]&~3)==0x25020018}
lzs=[]        # every LZ: dict
sw_out={}     # tid -> last switch-out reason
act={}
for i,(ts,a1,a2,a3,a4,tid,dbg,cpu,_) in enumerate(R):
    e=dbg&~3
    if e in(SCHED,HO):
        sw_out[tid]=a1
        if a2==tid: selfsw[tid]=i
    elif e==MR: mr_since[a1]=mr_since.get(a1,0)+1
    elif e==LZ:
        prev=lastlz.get(tid)
        r=dict(i=i,tid=tid,wait=a1,runnable=a2,running=a3,dup=bool(prev and prev[0]==a1 and not mr_since.get(tid)),
               self_adj=False,got_stack=False,ts=ts,out=sw_out.get(tid))
        lzs.append(r); lz_pending[tid]=r; lastlz[tid]=(a1,i); mr_since[tid]=0
    elif e==GEN and dbg&1 and a2==2 and tid in lz_pending:
        lz_pending[tid]['got_stack']=True; del lz_pending[tid]
for r in lzs:
    for j in range(r["i"]-3,r["i"]+4):
        if 0<=j<n and (R[j][6]&~3) in (SCHED,HO) and R[j][5]==r["tid"] and R[j][2]==r["tid"]: r["self_adj"]=True
c=collections.Counter()
for r in lzs:
    if r["tid"] not in tgt: continue
    c[('dup' if r['dup'] else 'fresh','selfswitch' if r['self_adj'] else 'other-switch')]+=1
print(sys.argv[1],'LZ_WAITSAMPLE records',len(lzs),'(target threads only in the table)')
for k,v in sorted(c.items()): print('  ',k,v)
print('dup LZ records of target threads that got a stack:',sum(1 for r in lzs if r['tid'] in tgt and r['dup'] and r['got_stack']))
for r in lzs:
    if r['tid'] in tgt and r['dup']: print('   dup tid',r['tid'],'wait %.1fus running %.1fus selfswitch'%(r['wait']*125/3/1000,r['running']*125/3/1000),r['self_adj'],'stack',r['got_stack'])
