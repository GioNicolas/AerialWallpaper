import sys, csv
rows=[r for r in csv.reader(l for l in open(sys.argv[1]) if not l.startswith('#'))]
hdr=rows[0]; rows=rows[1:]
idx={h:i for i,h in enumerate(hdr)}
prev=None; last=None
print("t_ms    logon_ms  evento        luma  preto%  dif  input progman filha")
for r in rows:
    key=(r[idx['event']], r[idx['input_default']], r[idx['progman']], r[idx['aerial_child']])
    luma=float(r[idx['mean_luma']]); black=float(r[idx['black_frac']]); diff=float(r[idx['diff_prev']])
    interesting = key!=prev or (r[idx['event']]=='frame' and (black>0.05 or diff>6 or (last is not None and abs(luma-last)>4)))
    if interesting:
        print(f"{float(r[0]):8.1f} {r[1]:>8} {r[2]:<12} {luma:6.1f} {black*100:6.1f} {diff:5.1f}   {r[6]}     {r[7]}      {r[8]}")
    prev=key
    if r[idx['event']]=='frame': last=luma
fr=[r for r in rows if r[2]=='frame']
print(f"quadros={len(fr)}  max_preto={max(float(r[4]) for r in fr)*100:.1f}%  luma_min={min(float(r[3]) for r in fr):.1f} luma_max={max(float(r[3]) for r in fr):.1f}")
