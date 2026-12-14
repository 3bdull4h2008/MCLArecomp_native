import sys, re, subprocess, collections, glob, os
log, exe, bdir = sys.argv[1], sys.argv[2], sys.argv[3]
thr_min = float(sys.argv[4]) if len(sys.argv) > 4 else 100
slow = []
for line in open(log, 'rb'):
    m = re.search(rb'^\[(\d+):(\d+):(\d+)\.(\d+)\].*PERF-SLOW-FRAME ms=([\d.]+)', line)
    if m:
        h, mi, s, ms, d = int(m[1]), int(m[2]), int(m[3]), int(m[4]), float(m[5])
        end = ((h * 60 + mi) * 60 + s) * 1000 + ms
        if d >= thr_min:
            slow.append((end - d, end))
def in_slow(t):
    return any(a <= t <= b for a, b in slow)
print('slow frames', len(slow), 'total ms', sum(b - a for a, b in slow))
files = []
for p in glob.glob(os.path.join(bdir, 'guest_profile_*.txt')):
    tid = p.split('_')[-1][:-4]
    tp = os.path.join(bdir, f'guest_trace_{tid}.txt')
    hdr = open(p).readline()
    cyc = int(re.search(r'cycles=(\d+)', hdr)[1])
    if os.path.exists(tp) and cyc > 3e9:
        files.append((cyc, p, tp, hdr.strip()))
files.sort(reverse=True)
allr = set(); data = []
for cyc, p, tp, hdr in files[:int(sys.argv[5]) if len(sys.argv) > 5 else 6]:
    stacks = []
    for line in open(p):
        if line.startswith('#'): continue
        q = line.split(); stacks.append([int(x, 16) for x in q[1:]])
    tr = [tuple(map(int, l.split())) for l in open(tp)]
    data.append((hdr, stacks, tr))
    for fr in stacks:
        for f in fr:
            if not f >> 63: allr.add(f & ~(1 << 62))
rv = sorted(allr)
out = subprocess.run([r'C:\Program Files\LLVM\bin\llvm-symbolizer.exe', '--obj=' + exe, '--functions=short', '--no-inlines'],
                     input='\n'.join(hex(0x140000000 + r) for r in rv) + '\n', capture_output=True, text=True).stdout
name = {r: (b.strip().split('\n')[0] if b.strip() else '??') for r, b in zip(rv, out.split('\n\n'))}
def nm(f):
    return 'mod%d+%x' % ((f >> 32) & 0xFFFFFF, f & 0xFFFFFFFF) if f >> 63 else name.get(f & ~(1 << 62), '??')
for hdr, stacks, tr in data:
    S = [x for x in tr if in_slow(x[0])]
    if not S: continue
    blkS = sum(1 for t, i in S if stacks[i] and stacks[i][0] >> 62 & 1 and not stacks[i][0] >> 63)
    blkA = sum(1 for t, i in tr if stacks[i] and stacks[i][0] >> 62 & 1 and not stacks[i][0] >> 63)
    print('\n==', hdr[:70])
    print(f'   samples all={len(tr)} inSlow={len(S)} blocked all={blkA/len(tr):.1%} inSlow={blkS/len(S):.1%}')
    for label, sel in (('SLOW', S), ('ALL', tr)):
        inc = collections.Counter(); slf = collections.Counter()
        for t, i in sel:
            fr = stacks[i]
            if not fr: continue
            slf[nm(fr[0])] += 1
            for n in {nm(f) for f in fr}: inc[n] += 1
        print(f'   -- {label} top self'); [print(f'      {c/len(sel):6.1%} {n}') for n, c in slf.most_common(12)]
        print(f'   -- {label} top inclusive'); [print(f'      {c/len(sel):6.1%} {n}') for n, c in inc.most_common(30)]
