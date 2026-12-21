import struct,sys,collections
def load(path):
    d=open(path,'rb').read()
    hdr=struct.unpack_from('<8sIIIIIIIIII',d,0)
    recs=[]
    n=(len(d)-48)//64
    pend={}  # tid -> dict
    stacks=[]
    act={}
    for i in range(n):
        ts,a1,a2,a3,a4,tid,dbg,cpu,_=struct.unpack_from('<QQQQQQIIQ',d,48+64*i)
        ev=dbg&~3
        # kdebug: class<<24 | subclass<<16 | code<<2 | func
        cls=dbg>>24; sub=(dbg>>16)&0xff; code=(dbg>>2)&0x3fff
        if cls==0x25:  # DBG_PERF
            if sub==0 and code==0 and dbg&1: act[tid]=a2   # PERF_GENERIC start
            elif sub==2 and code==6:   # PERF_CALLSTACK UHDR
                pend[tid]=dict(user=a2,total=a2+a4,got=[],ts=ts,act=act.get(tid),flags=a1)
            elif sub==2 and code==4:
                p=pend.get(tid)
                if p:
                    p['got'].extend([a1,a2,a3,a4])
                    if len(p['got'])>=p['total']:
                        g=p['got'][:p['user']]
                        stacks.append((tid,p['ts'],p['act'],g)); del pend[tid]
    return hdr,stacks
if __name__=='__main__':
    h,s=load(sys.argv[1]); print(h,len(s))
    print(collections.Counter(a for _,_,a,_ in s))
    for t in s[:5]: print(t[0],t[2],[hex(x) for x in t[3]])
