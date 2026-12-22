# Stray-wait probe (throwaway, docs/research/stray-wait-stacks.md): test the rule "a PERF_LZ_WAITSAMPLE of a thread is spurious when the thread has not
# switched out (SCHED/STACK_HANDOFF logged by it with another thread incoming) since its previous LZ".
# Compares with the duplicate-wait-value test of classify.py. usage: rule.py file.kdraw
import sys,struct
d=open(sys.argv[1],'rb').read(); n=(len(d)-48)//64
R=[struct.unpack_from('<QQQQQQIIQ',d,48+64*i) for i in range(n)]
LZ,SCHED,HO=0x25090004,0x01400000,0x01400008
tgt={r[5] for r in R if (r[6]&~3)==0x25020018}
out_since={}; last={}; flagged=agree=tot=0; seen_first=set()
for r in R:
    ts,a1,a2,a3,a4,tid,dbg,cpu,_=r; e=dbg&~3
    if e in(SCHED,HO) and a2!=tid: out_since[tid]=True
    elif e==LZ and tid in tgt:
        tot+=1
        spur = tid in last and not out_since.get(tid)
        dup = tid in last and last[tid]==a1
        flagged+=spur; agree+= (spur==dup)
        if spur!=dup: print("  differ tid",tid,"spur",spur,"dup",dup,"wait_us %.1f prev %.1f"%(a1*125/3/1000,last[tid]*125/3/1000 if tid in last else -1))
        last[tid]=a1; out_since[tid]=False
print(sys.argv[1],'target LZ',tot,'flagged spurious',flagged,'agree with equal-wait test',agree)
