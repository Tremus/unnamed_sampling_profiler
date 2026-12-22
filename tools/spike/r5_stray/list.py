# Stray-wait probe (throwaway, docs/research/stray-wait-stacks.md): list the wait stacks (action 2) of a kperf_spike .kdraw grouped by stack.
import sys,struct,collections
import os; sys.path.insert(0,os.path.join(os.path.dirname(os.path.abspath(__file__)),'..','r4_leaf')); from parse import load
h,st=load(sys.argv[1]); print(h[:1],h[1:])
g=collections.defaultdict(list)
for tid,ts,act,fr in st:
    if act==2: g[tuple(fr[:3])].append((tid,ts))
for k,v in sorted(g.items(),key=lambda kv:-len(kv[1])):
    print(len(v),[hex(x) for x in k],'tids',sorted({t for t,_ in v}))
