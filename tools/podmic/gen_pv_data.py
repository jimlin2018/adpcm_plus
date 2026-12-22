#!/usr/bin/env python3
"""Regenerate the LM20 bench pv_data_<F>.c from the delivery vectors.
usage: gen_pv_data.py FRAME VEC_DIR OLD_PV_DATA.c OUT.c VERSION ADP_TOOL
pv_in (synthetic input) and pv_loss (the bench's own 14-packet pattern) are taken over from the
old file; packets / dec come from VEC_DIR/v1_speechlike{.adp,_dec.wav}; dec_loss is ADP_TOOL dec
of those 200 packets with pv_loss."""
import sys, re, wave, struct, subprocess, tempfile, os
F, vd, old, out, ver, tool = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6]
PK = {144: 87, 120: 81}[F]; N = 200   # 0.9.0: 144 = 87 B
src = open(old).read()
pv_in = re.search(r'const int16_t pv_in\[\d+\] = \{([^}]*)\}', src).group(1)
assert len(pv_in.split(',')) == N * F
pkt = open(f'{vd}/v1_speechlike.adp', 'rb').read()[:N * PK]
def wav(p):
    w = wave.open(p); d = w.readframes(N * F); return struct.unpack(f'<{N*F}h', d)
dec = wav(f'{vd}/v1_speechlike_dec.wav')
loss = [int(x) for x in re.search(r'pv_loss\[\d+\] = \{([^}]*)\}', src).group(1).split(',')]
assert len(loss) == N
with tempfile.TemporaryDirectory() as t:
    open(f'{t}/p.adp', 'wb').write(pkt); open(f'{t}/l.txt', 'w').write('\n'.join(map(str, loss)) + '\n')
    subprocess.run([tool, 'dec', f'{t}/p.adp', f'{t}/d.wav', f'{t}/l.txt'], check=True, stdout=subprocess.DEVNULL)
    decl = wav(f'{t}/d.wav')
    subprocess.run([tool, 'dec', f'{t}/p.adp', f'{t}/d0.wav'], check=True, stdout=subprocess.DEVNULL)
    assert wav(f'{t}/d0.wav') == dec, 'tool decode != vector dec'
j = lambda a: ', '.join(str(x) for x in a)
with open(out, 'w') as f:
    f.write(f'/* GENERATED: first {N} frames of podmic_adpcm_v2 vectors/f{F}/v1_speechlike (synthetic signal), the\n'
            f' * expected packets, decoder output and decoder output with a {sum(loss)}-packet loss pattern (podmic_adpcm {ver}) */\n')
    f.write('#include <stdint.h>\n')
    f.write(f'const int pv_npk = {N};\n')
    f.write(f'const int16_t pv_in[{N*F}] = {{{pv_in}}};\n')
    f.write(f'const uint8_t pv_pkt[{N*PK}] = {{ {j(pkt)} }};\n')
    f.write(f'const int16_t pv_dec[{N*F}] = {{ {j(dec)} }};\n')
    f.write(f'const int16_t pv_dec_loss[{N*F}] = {{ {j(decl)} }};\n')
    f.write(f'const uint8_t pv_loss[{N}] = {{ {j(loss)} }};\n')
