import sys
def rd(f):
    d = {}; g = {}
    for l in open(f):
        if l.startswith('CYC,fr,'):
            _, _, c, m, i, e, dd, fl = l.strip().split(','); d[(c, m, int(i))] = (int(e), int(dd), int(fl))
        if l.startswith('CYC,clip=') and 'pass=warm,what=total' in l:
            p = dict(kv.split('=') for kv in l.strip().split(',')[1:] if '=' in kv); g[(p['clip'], p['mode'])] = int(p['max'])
    return d, g
a, ga = rd(sys.argv[1]); b, gb = rd(sys.argv[2])
for m in ('normal', 'forced'):
    ks = [k for k in b if k[1] == m]
    t1 = [k for k in ks if b[k][2] or (b[k][0] != a[k][0] and False)]
    for nm, kk in (('changed frames', [k for k in ks if abs(b[k][0] - a[k][0]) > 1500]), ('all tonal-window frames', ks)):
        if not kk: continue
        de = [b[k][0] - a[k][0] for k in kk]; dd = [b[k][1] - a[k][1] for k in kk]; dt = [x + y for x, y in zip(de, dd)]
        print(f'{m} {nm} n={len(kk)} enc d mean {sum(de)//len(de)} max {max(de)} | dec4 d mean {sum(dd)//len(dd)} max {max(dd)} | tot d max {max(dt)}')
    for grp, f in (('tonal win', lambda c: c.startswith('t1_')), ('speech', lambda c: c.startswith('vctk')), ('syn clip', lambda c: not c.startswith(('t1_', 'vctk')))):
        ca = [v for (c, mm), v in ga.items() if mm == m and f(c)]; cb = [v for (c, mm), v in gb.items() if mm == m and f(c)]
        print(f'  {m} {grp}: worst {max(ca)} -> {max(cb)} ({max(cb) - max(ca):+d})')
