import sys, csv
rows=[r for r in csv.reader(l for l in open(sys.argv[1]) if not l.startswith('#'))][1:]
b=float(sys.argv[2]) if len(sys.argv)>2 else 250
buckets={}
for r in rows:
    if r[2]!='frame': continue
    k=int(float(r[0])//b); buckets.setdefault(k,[]).append((float(r[5]),float(r[3])))
for k in sorted(buckets):
    v=buckets[k]; print(f"{k*b:7.0f}ms  quadros={len(v):3d}  dif_media={sum(x for x,_ in v)/len(v):6.3f}  dif_max={max(x for x,_ in v):6.2f}  luma={v[-1][1]:.1f}")
