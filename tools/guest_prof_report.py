import sys, re, subprocess, collections

prof, exe = sys.argv[1], sys.argv[2]
module_bit = 1 << 63
blocked_bit = 1 << 62
modules = {}
stacks = []
blocked = empty = 0
for line in open(prof):
    module = re.match(r'# mod (\d+) (.+)', line)
    if module:
        index, label = module.groups()
        modules[int(index)] = label
    if line.startswith('#'):
        continue
    p = line.split()
    c = int(p[0])
    fr = [int(x, 16) for x in p[1:]]
    if not fr:
        empty += c
        continue
    if fr[0] & blocked_bit:
        blocked += c
        continue
    stacks.append((c, fr))
total = sum(c for c, _ in stacks)
print(f'samples={total + blocked + empty} active={total} blocked={blocked} empty={empty}')
if not total:
    sys.exit(0)
rvas = sorted({f for _, fr in stacks for f in fr if not (f & module_bit)})
inp = '\n'.join(hex(0x140000000 + r) for r in rvas) + '\n'
out = subprocess.run([r'C:\Program Files\LLVM\bin\llvm-symbolizer.exe', '--obj=' + exe, '--functions=short',
                      '--no-inlines'], input=inp, capture_output=True, text=True).stdout
blocks = [b for b in out.split('\n\n')]
name = {}
for r, b in zip(rvas, blocks):
    name[r] = b.strip().split('\n')[0] if b.strip() else '??'


def nm(f):
    if not (f & module_bit):
        return name.get(f, '??')
    index = (f >> 32) & 0xFFFFFF
    return f'{modules.get(index, f"mod{index}")}+{f & 0xFFFFFFFF:x}'


def gva(n):
    m = re.search(r'sub_([0-9A-F]{8})', n)
    return int(m.group(1), 16) if m else None


selfc = collections.Counter()
incl = collections.Counter()
host_self = guest_self = other_self = 0
d3d_incl = 0
for c, fr in stacks:
    top = nm(fr[0])
    selfc[top] += c
    if gva(top) is not None:
        guest_self += c
    elif fr[0] & module_bit:
        other_self += c
    else:
        host_self += c
    seen = set()
    in_d3d = False
    for f in fr:
        n = nm(f)
        if n not in seen:
            seen.add(n)
            incl[n] += c
        v = gva(n)
        if v is not None and 0x82410000 <= v < 0x82430000:
            in_d3d = True
    if in_d3d:
        d3d_incl += c
print(f'self: guest={guest_self/total:.1%} host={host_self/total:.1%} otherMods={other_self/total:.1%}')
print(f'inclusive under guest D3D range 0x8241-0x8243: {d3d_incl/total:.1%}')
print('--- top self')
for n, c in selfc.most_common(30):
    print(f'{c/total:6.1%} {n}')
print('--- top inclusive')
for n, c in incl.most_common(45):
    print(f'{c/total:6.1%} {n}')
print('--- callers of memcpy/memcmp/memset (self in those, by parent)')
par = collections.Counter()
for c, fr in stacks:
    top = nm(fr[0])
    if top in ('memcpy', 'memcmp', 'memset', 'memcpy_repmovs', 'memchr'):
        p = nm(fr[1]) if len(fr) > 1 else '?'
        par[top + ' <- ' + p] += c
for n, c in par.most_common(15):
    print(f'{c/total:6.2%} {n}')
print('--- inclusive of our hook functions')
for k in ('Produce', 'BuildDraw', 'Submit', 'push_draw', 'SnapshotImm', 'CopyBankFast', 'ApplyShaderDefs', 'ReadProgram', 'CpLutScan'):
    v = sum(c for n, c in incl.items() if k in n)
    print(f'{v/total:6.2%} {k}')
