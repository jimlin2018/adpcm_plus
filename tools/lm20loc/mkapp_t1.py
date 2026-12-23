"""mkapp_t1.py NAME LIBDIR "EXTRA_DEFS": local-only T1 cost app from app_prof (stage profile) with
committed synthetic clips + VCTK picks (local only) + 6 synthetic tonal windows around the host-worst T1 frames.
Packet buffer 87+64 B; CRC over 87+49 B when -DCYC_T1. Per-frame enc/dec lines for t1_* clips."""
import os, sys, json, shutil, subprocess, tempfile, re, numpy as np, soundfile as sf
H = '/home/jim/adpcm_plus/out/lm20loc'; SRC = f'{H}/app_prof'
COMMITTED = '/home/jim/adpcm_plus/out/keep_1223/podmic_adpcm_lm20_cycles/src/cyc_data.c'
RAW = '/home/jim/adpcm_plus/out/keep_1223/raw52'
name, LIB, defs = sys.argv[1], sys.argv[2], sys.argv[3].split()
APP = f'{H}/app_{name}'
shutil.rmtree(APP, ignore_errors=True); shutil.copytree(SRC, APP)
cm = open(f'{APP}/CMakeLists.txt').read()
cm = re.sub(r'set\(L [^)]*\)', f'set(L {LIB})', cm)
cm = cm.replace('add_compile_definitions(ADP_FRAME_NS=144)', 'add_compile_definitions(ADP_FRAME_NS=144 ' + ' '.join(d[2:] for d in defs) + ')')
open(f'{APP}/CMakeLists.txt', 'w').write(cm)
c = open(f'{APP}/src/cyc_core.c').read()
c = c.replace('static uint8_t pkt[ADP_PKT_BYTES];', '#ifdef CYC_T1\n#define CYC_PKT_CRC (ADP_PKT_BYTES + 49)\n#else\n#define CYC_PKT_CRC ADP_PKT_BYTES\n#endif\nstatic uint8_t pkt[ADP_PKT_BYTES + 64];\nstatic uint8_t t_flag[CYC_MAXN];')
assert c.count('crc32_upd(pc, pkt, ADP_PKT_BYTES)') == 2
c = c.replace('crc32_upd(pc, pkt, ADP_PKT_BYTES)', 'crc32_upd(pc, pkt, CYC_PKT_CRC)')
c = c.replace('\t\t\tt_tot[i] = t_enc[i] + t_dec[i];\n', '\t\t\tt_tot[i] = t_enc[i] + t_dec[i];\n\t\t\tt_flag[i] = pkt[ADP_PKT_BYTES];\n', 1)
anchor = '\tif (host) {\n\t\treturn 0;\n\t}\n'
assert c.count(anchor) == 1
c = c.replace(anchor, anchor + '\tif (c->name[0] == \'t\' && c->name[1] == \'1\' && c->name[2] == \'_\') {   /* per frame, max over warm passes */\n'
    '\t\tfor (int f = 0; f < nfr; f++) {\n\t\t\tuint32_t me = 0, md = 0;\n'
    '\t\t\tfor (int p = 1; p < CYC_PASSES; p++) { const int i = p * nfr + f; if (t_enc[i] > me) me = t_enc[i]; if (t_dec[i] > md) md = t_dec[i]; }\n'
    '\t\t\tcyc_print("CYC,fr,%s,%s,%d,%u,%u,%d\\n", c->name, mode, f, (unsigned)me, (unsigned)md, (int)t_flag[nfr + f]);\n\t\t}\n\t}\n')
c = c.replace('\t\t\tunsigned key = cyc_irq_off();\n\t\t\tuint32_t c0 = cyc_now();', '\t\t\tmemset(pkt + ADP_PKT_BYTES, 0, 64);   /* side bytes: no stale data in the CRC */\n\t\t\tunsigned key = cyc_irq_off();\n\t\t\tuint32_t c0 = cyc_now();', 1)
assert c.count('memset(pkt + ADP_PKT_BYTES') == 1
c = c.replace('\t\t\t\t\tadp_enc_finish(&enc, pkt);\n', '\t\t\t\t\tmemset(pkt + ADP_PKT_BYTES, 0, 64);\n\t\t\t\t\tadp_enc_finish(&enc, pkt);\n', 1)
assert c.count('memset(pkt + ADP_PKT_BYTES') == 2

c = c.replace('\t\t\tt_flag[i] = pkt[ADP_PKT_BYTES];\n', '#ifdef CYC_T1\n\t\t\tt_flag[i] = pkt[ADP_PKT_BYTES];\n#else\n\t\t\tt_flag[i] = ((unsigned)pkt[6] | ((unsigned)pkt[7] & 1u) << 8) >= 506u;\n#endif\n', 1)
c = c.replace('static uint64_t pe_sum[2][NES], pd_sum[2][NDS]; static uint32_t pe_max[2][NES], pd_max[2][NDS], p_n[2];',
              'static uint64_t pe_sum[4][NES], pd_sum[4][NDS]; static uint32_t pe_max[4][NES], pd_max[4][NDS], p_n[4];')
old = '\t\t\tif (pass > 0 && !host) {\n\t\t\t\tp_n[forced]++;\n'
assert c.count(old) == 1
c = c.replace(old, '\t\t\tconst int t1f = (int)(((unsigned)pkt[6] | ((unsigned)pkt[7] & 1u) << 8) >= 506u);\n\t\t\tfor (int bk = forced; bk < 4; bk += 2) if (pass > 0 && !host && (bk < 2 || t1f)) {\n\t\t\t\tconst int forced_ = forced; (void)forced_;\n\t\t\t\tp_n[bk]++;\n')
c = c.replace('for (int s = 0; s < NES; s++) { pe_sum[forced][s] += e[s]; if (e[s] > pe_max[forced][s]) pe_max[forced][s] = e[s]; }',
              'for (int s = 0; s < NES; s++) { pe_sum[bk][s] += e[s]; if (e[s] > pe_max[bk][s]) pe_max[bk][s] = e[s]; }')
c = c.replace('for (int s = 0; s < NDS; s++) { pd_sum[forced][s] += dd[s]; if (dd[s] > pd_max[forced][s]) pd_max[forced][s] = dd[s]; }',
              'for (int s = 0; s < NDS; s++) { pd_sum[bk][s] += dd[s]; if (dd[s] > pd_max[bk][s]) pd_max[bk][s] = dd[s]; }')
old = '\tfor (int m = 0; m < 2; m++) {\n\t\tfor (int s = 0; s < NES; s++) cyc_print("CYC,prof'
assert c.count(old) == 1
c = c.replace(old, '\tstatic const char *const mn[4] = { "normal", "forced", "normal_t1", "forced_t1" };\n\tfor (int m = 0; m < 4; m++) {\n\t\tif (!p_n[m]) continue;\n\t\tfor (int s = 0; s < NES; s++) cyc_print("CYC,prof')
c = c.replace('m ? "forced" : "normal", en[s]', 'mn[m], en[s]').replace('m ? "forced" : "normal", dn[s]', 'mn[m], dn[s]')
assert c.count('mn[m]') == 2
open(f'{APP}/src/cyc_core.c', 'w').write(c)
cd = open(COMMITTED).read(); segs = []
for m in re.finditer(r'\{ "(\w+)", "([^"]*)", (\d+), (\d+), pcm_\w+ \}', cd):
    n, desc, f0 = m.group(1), m.group(2), int(m.group(3))
    arr = re.search(r'pcm_%s\[\d+\] = \{(.*?)\};' % n, cd, re.S).group(1)
    segs.append((n, desc, f0, np.array([int(v) for v in arr.replace('\n', ' ').split(',') if v.strip()], np.int16)))
paths = dict(l.split(None, 1) for l in open('/home/jim/adpcm_plus/out/lsfrep/flvall.txt').read().splitlines())
for k, p in enumerate(json.load(open(f'{H}/picks.json'))):
    x = sf.read(paths[p['tag']].strip(), dtype='float64')[0]; x = x[:, 0] if x.ndim > 1 else x
    x = np.clip(np.round(x * 32768), -32768, 32767).astype(np.int16)
    segs.append((f'vctk{k}', f"LOCAL ONLY VCTK {p['tag']} frame {p['frame']}", p['f0'], x[p['f0'] * 144:(p['f0'] + 64) * 144]))
SH = {'clips_sweep': 'sw', 'clips_tone_bursts': 'tb', 'clips_v4_tones': 'v4', 'test_near_fullscale': 'nf', 'clips_whistle': 'wh'}
for tag, fr in [('clips_sweep', 2487), ('clips_tone_bursts', 999), ('clips_tone_bursts', 803), ('clips_v4_tones', 601),
                ('test_near_fullscale', 1084), ('clips_whistle', 752)]:
    x = np.fromfile(f'{RAW}/{tag}.raw', '<i2'); f0 = fr - 40
    segs.append((f't1_{SH[tag]}{fr}', f'generated tonal ({tag}) host-worst T1 frame {fr}', f0, x[f0 * 144:(f0 + 64) * 144].copy()))
with open(f'{APP}/src/cyc_data.c', 'w') as f:
    f.write('/* LOCAL ONLY (contains VCTK speech): never commit. Generated by out/lm20loc/mkapp_t1.py */\n#include "cyc_core.h"\n\n')
    for n, desc, f0, s in segs:
        assert len(s) == 64 * 144, n
        f.write(f'static const int16_t pcm_{n}[{len(s)}] = {{\n')
        for i in range(0, len(s), 16):
            f.write('\t' + ', '.join(str(int(v)) for v in s[i:i + 16]) + ',\n')
        f.write('};\n\n')
    f.write('const struct cyc_clip cyc_clips[] = {\n')
    for n, desc, f0, s in segs:
        f.write(f'\t{{ "{n}", "{desc}", {f0}, {len(s) // 144}, pcm_{n} }},\n')
    f.write('};\nconst int cyc_nclips = sizeof(cyc_clips) / sizeof(cyc_clips[0]);\n')
with tempfile.TemporaryDirectory() as td:
    stub = os.path.join(td, 'host.c')
    open(stub, 'w').write('#include <stdio.h>\n#include <stdarg.h>\n#include "cyc_core.h"\n'
        'uint32_t cyc_now(void) { return 0; }\nuint64_t cyc_wall_us(void) { return 0; }\nunsigned cyc_irq_off(void) { return 0; }\n'
        'void cyc_irq_on(unsigned k) { (void)k; }\n'
        'void cyc_print(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); }\n'
        'const struct cyc_ref cyc_refs[1]; const int cyc_nrefs = 0;\nint main(void) { int inv; return cyc_run(1, 0, &inv); }\n')
    exe = os.path.join(td, 'h')
    subprocess.check_call(['gcc', '-O2', '-std=c11', '-ffp-contract=off', '-DADP_FRAME_NS=144', *defs, f'-I{APP}/src', f'-I{LIB}/include',
                           f'-I{LIB}/src', stub, f'{APP}/src/cyc_core.c', f'{APP}/src/cyc_data.c', f'{LIB}/src/podmic_adpcm.c',
                           f'{LIB}/src/podmic_adpcm_tables_144.c', '-o', exe, '-lm'])
    out = subprocess.check_output([exe], text=True)
refs = [l.split(',') for l in out.splitlines() if l.startswith('REF,')]
with open(f'{APP}/src/cyc_ref.c', 'w') as f:
    f.write('/* LOCAL ONLY: reference CRCs for the local segments */\n#include "cyc_core.h"\n\nconst struct cyc_ref cyc_refs[] = {\n')
    for r in refs:
        f.write(f'\t{{ {{ {r[3]}, {r[4]} }}, {{ {r[5]}, {r[6]} }} }},   /* {r[2]} */\n')
    f.write('};\nconst int cyc_nrefs = sizeof(cyc_refs) / sizeof(cyc_refs[0]);\n')
print(name, 'segments', len(segs), 'refs', len(refs))
