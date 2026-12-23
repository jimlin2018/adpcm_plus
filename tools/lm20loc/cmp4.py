"""cmp4.py BASE.txt NEW.txt [...]: step-4 table: worst normal / forced (all, excl frame 0), frame 0 (t1_* per-frame), enc mean, stage means"""
import sys
def rd(f):
    r = {'stage': {}, 'f0': {'normal': 0, 'forced': 0}, 'encm': {'normal': [], 'forced': []}, 'pass': 0, 'bad': 0}
    for l in open(f):
        l = l.strip()
        if l.startswith('CYC,worst,'):
            p = dict(kv.split('=') for kv in l.split(',')[2:] if '=' in kv); r[(p['mode'], p['frames'])] = (int(p['cyc']), p['clip'], p['max_frame'])
        elif l.startswith('CYC,fr,'):
            _, _, c, m, i, e, d, fl = l.split(',')
            if int(i) == 0: r['f0'][m] = max(r['f0'][m], int(e) + int(d))
        elif l.startswith('CYC,clip=') and 'pass=warm,what=enc,' in l:
            p = dict(kv.split('=') for kv in l.split(',')[1:] if '=' in kv); r['encm'][p['mode']].append(int(p['mean']))
        elif l.startswith('CYC,prof,mode=normal,part=enc_finish') or l.startswith('CYC,prof,mode=forced,part=enc_finish'):
            p = dict(kv.split('=') for kv in l.split(',')[1:] if '=' in kv); r['stage'][(p['mode'], p['stage'])] = (int(p['mean']), int(p['max']))
        elif l.startswith('CYC,check,'): r['pass'] += l.endswith('PASS'); r['bad'] += not l.endswith('PASS')
    return r
fs = sys.argv[1:]; R = [rd(f) for f in fs]; b = R[0]
print('%-22s' % 'item' + ''.join('%22s' % f.split('/')[-1][:-4] for f in fs))
def row(name, get):
    v = [get(r) for r in R]; print('%-22s' % name + ''.join('%22s' % (f'{x}' if i == 0 else f'{x} ({x - v[0]:+d})') for i, x in enumerate(v)))
row('checks PASS', lambda r: r['pass']); row('checks not PASS', lambda r: r['bad'])
for m in ('normal', 'forced'):
    for fr in ('all', 'excl_frame0'): row(f'worst {m} {fr}', lambda r: r[(m, fr)][0])
    row(f'frame0 {m} (t1 clips)', lambda r: r['f0'][m])
    row(f'enc mean {m}', lambda r: sum(r['encm'][m]) // len(r['encm'][m]))
for st in ('levinson', 'a2lsf', 'nf_lsfq_interp_lsf2a', 'sf0', 'sf1', 'sf2', 'res0'):
    row(f'normal {st} mean', lambda r: r['stage'][('normal', st)][0])
for f, r in zip(fs, R): print(f.split('/')[-1], 'worst clip normal', r[('normal', 'all')][1:], 'forced', r[('forced', 'all')][1:])
