import re, sys
def tsec(b):
    m = re.search(rb'(\d+):(\d+):(\d+)\.(\d+)\]', b); return int(m[1])*3600+int(m[2])*60+int(m[3])+int(m[4])/1000
off = float(sys.argv[1])
for log in sys.argv[2:]:
    t0 = None; rows = []; slow = 0; slowms = 0
    for line in open(log, 'rb'):
        if t0 is None: t0 = tsec(line)
        m = re.search(rb'PERF-FRAMES .*fps=([\d.]+) .*max=([\d.]+)ms gt33=(\d+) gt100=(\d+)', line)
        if m and tsec(line) - t0 >= off: rows.append((float(m[1]), float(m[2]), int(m[3]), int(m[4])))
        m = re.search(rb'PERF-SLOW-FRAME ms=([\d.]+)', line)
        if m and tsec(line) - t0 >= off: slow += 1; slowms += float(m[1])
    f = sorted(r[0] for r in rows)
    print(f'{log.split("/")[-1]:32s} win={len(rows)} fpsP50={f[len(f)//2]:.1f} hitchWin(max>50|gt100)={sum(1 for r in rows if r[1]>50 or r[3]>0)} gt100={sum(r[3] for r in rows)} gt33={sum(r[2] for r in rows)} slowRows={slow} slowMs={slowms:.0f} worst={max(r[1] for r in rows):.0f}')
