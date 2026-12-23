/*
 * podmic_adpcm (0.9.0, frame 144) worst-frame cycle test, target-independent core.
 *
 * Load per frame, as assumed by the LM20 budget (<= 150,000 cycles per frame): 1 encode + 4 decodes.
 *   enc   = adp_enc_push (3 x 48 samples) + adp_enc_finish
 *   fin   = adp_enc_finish alone (the critical path after the frame's last sample)
 *   dec4  = 4 x adp_decode of the good packet just encoded (four decoder instances)
 *   total = enc + dec4
 * Each timed call runs with interrupts locked; the input frame is copied to RAM before the call.
 *
 * Two modes per clip:
 *   normal: the library as it runs on the device;
 *   forced: before every adp_enc_finish the root-search seed is overwritten with one that every repair
 *           level fails on (as bench_podmic_lm20's fin_main_forced), so each frame takes levels 1-3 and the
 *           grid search: the upper bound of the encoder's data-dependent path.
 * CYC_PASSES passes per mode (codec state re-initialised each pass): pass 0 = "cold" (first touch of code
 * and data, cache misses), passes 1.. = "warm".
 * The packets and decoder 3's output are checked against CRC-32 values made on the PC with the same library
 * (src/cyc_ref.c), so the cycles are only trusted if the code computed the right thing.
 * Plausibility (target): every timed value non-zero and in a sane range (CYC_TOT_MIN..), enc >= fin, and per
 * clip and mode the CYCCNT advance must match the measured core clock x the wall time (system timer) within
 * CYC_RATE_TOL: the DWT counter only runs while a debugger keeps the debug domain powered, so a counter that
 * stopped or paused during the run is caught. Any failure makes the verdict INVALID.
 */
#include <string.h>
#include "cyc_core.h"
#include "podmic_adpcm.h"

#ifndef CYC_PASSES
#define CYC_PASSES 3
#endif
#define CYC_MAXFR 64
#define CYC_MAXN (CYC_MAXFR * CYC_PASSES)
#define BUDGET 150000u

#if ADP_FRAME_NS != 144
#error "this test is for frame 144 (0.9.0, 87 B)"
#endif

volatile uint32_t adp_prof[32];
/* stage profile, normal and forced, warm passes: enc stages 0..12, dec stages 0..4 (decoder 0) */
#define NES 13
#define NDS 5
static uint64_t pe_sum[2][NES], pd_sum[2][NDS]; static uint32_t pe_max[2][NES], pd_max[2][NDS], p_n[2];
static adp_enc_t enc;
static adp_dec_t dec[4];
static int16_t xr[ADP_FRAME_NS];
static uint8_t pkt[ADP_PKT_BYTES];
static int16_t out[ADP_FRAME_NS];
static uint32_t t_enc[CYC_MAXN], t_fin[CYC_MAXN], t_dec[CYC_MAXN], t_tot[CYC_MAXN], srt[CYC_MAXN];

static uint32_t crc32_upd(uint32_t c, const uint8_t *p, int n)
{
	c = ~c;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}

static void sort_u32(uint32_t *a, int n)
{
	for (int i = 1; i < n; i++) {
		uint32_t v = a[i];
		int j = i - 1;

		while (j >= 0 && a[j] > v) {
			a[j + 1] = a[j];
			j--;
		}
		a[j + 1] = v;
	}
}

struct stat3 { uint32_t mean, p99, max; int max_at; };

/* over t[i0 .. i1-1]; max_at = frame index inside the segment */
static struct stat3 stats(const uint32_t *t, int i0, int i1, int nfr)
{
	struct stat3 s = { 0, 0, 0, 0 };
	uint64_t sum = 0;
	const int n = i1 - i0;

	for (int i = i0; i < i1; i++) {
		sum += t[i];
		if (t[i] > s.max) {
			s.max = t[i];
			s.max_at = (i % nfr);
		}
		srt[i - i0] = t[i];
	}
	sort_u32(srt, n);
	s.mean = (uint32_t)(sum / (uint64_t)n);
	s.p99 = srt[(n * 99 + 99) / 100 - 1];   /* nearest rank: ceil(0.99 n) */
	return s;
}

/* worst frames: [mode][0 = all frames, 1 = frame 0 of each segment excluded (decoder start)] */
struct worst { uint32_t cyc, frame, src, pass; const char *clip; };
static struct worst wst[2][2];
static int n_invalid;
static uint32_t core_hz_meas;
static int cyc_bad;

static void invalid(const char *clip, const char *mode, const char *reason, int frame, uint32_t v)
{
	if (n_invalid++ < 20) {
		cyc_print("CYC,invalid,clip=%s,mode=%s,reason=%s,frame=%d,value=%u\n", clip, mode, reason, frame,
			  (unsigned)v);
	}
}

/* one clip, one mode: returns mismatches */
static int run_clip(int ci, int forced, int host)
{
	const struct cyc_clip *c = &cyc_clips[ci];
	const int nfr = c->nfr > CYC_MAXFR ? CYC_MAXFR : c->nfr;
	const char *mode = forced ? "forced" : "normal";
	uint32_t cp = 0, cd = 0;
	int bad = 0;
	const uint32_t r0 = cyc_now();
	const uint64_t u0 = cyc_wall_us();

	for (int pass = 0; pass < CYC_PASSES; pass++) {
		uint32_t pc = 0, dc = 0;

		adp_enc_init(&enc);
		for (int d = 0; d < 4; d++) {
			adp_dec_init(&dec[d]);
		}
		for (int k = 0; k < nfr; k++) {
			const int i = pass * nfr + k;
			uint32_t tp = 0;

			memcpy(xr, &c->pcm[k * ADP_FRAME_NS], sizeof(xr));
			for (int s = 0; s < 3; s++) {
				unsigned key = cyc_irq_off();
				uint32_t a = cyc_now();

				adp_enc_push(&enc, &xr[s * (ADP_FRAME_NS / 3)], ADP_FRAME_NS / 3);
				tp += cyc_now() - a;
				cyc_irq_on(key);
			}
			if (forced) {
				for (int j = 0; j < ADP_ORDER; j++) {
					enc.lsfx[j] = 0.999f - 1e-4f * (float)j;
				}
			}
			unsigned key = cyc_irq_off();
			uint32_t c0 = cyc_now();

			adp_enc_finish(&enc, pkt);
			uint32_t c1 = cyc_now();
			uint32_t e[NES];

			e[0] = adp_prof[0] - c0;
			for (int s = 0; s < 11; s++) e[s + 1] = adp_prof[s + 1] - adp_prof[s];
			e[12] = c1 - adp_prof[11];
			adp_decode(&dec[0], pkt, out);
			uint32_t c1b = cyc_now(), dd[NDS];

			dd[0] = adp_prof[20] - c1;
			for (int s = 0; s < 3; s++) dd[s + 1] = adp_prof[21 + s] - adp_prof[20 + s];
			dd[4] = c1b - adp_prof[23];
			if (pass > 0 && !host) {
				p_n[forced]++;
				for (int s = 0; s < NES; s++) { pe_sum[forced][s] += e[s]; if (e[s] > pe_max[forced][s]) pe_max[forced][s] = e[s]; }
				for (int s = 0; s < NDS; s++) { pd_sum[forced][s] += dd[s]; if (dd[s] > pd_max[forced][s]) pd_max[forced][s] = dd[s]; }
			}
			adp_decode(&dec[1], pkt, out);
			adp_decode(&dec[2], pkt, out);
			adp_decode(&dec[3], pkt, out);
			uint32_t c2 = cyc_now();

			cyc_irq_on(key);
			/* the CRC uses decoder 3's output (the last call; all four decoders get the same packets) */
			pc = crc32_upd(pc, pkt, ADP_PKT_BYTES);
			dc = crc32_upd(dc, (const uint8_t *)out, (int)sizeof(out));
			t_fin[i] = c1 - c0;
			t_enc[i] = tp + t_fin[i];
			t_dec[i] = c2 - c1;
			t_tot[i] = t_enc[i] + t_dec[i];
		}
		if (pass == 0) {
			cp = pc;
			cd = dc;
		} else if (pc != cp || dc != cd) {
			bad++;   /* passes must agree */
		}
	}
	if (host) {
		return 0;
	}
	{   /* plausibility: CYCCNT advance against the wall clock, then every frame's values */
		const uint32_t r = cyc_now() - r0;
		const uint64_t us = cyc_wall_us() - u0;
		const uint64_t expect = us * (uint64_t)core_hz_meas / 1000000ull;

		cyc_print("CYC,rate,clip=%s,mode=%s,cyccnt=%u,wall_us=%u,expect=%u\n", c->name, mode, (unsigned)r,
			  (unsigned)us, (unsigned)expect);
		if (expect == 0 || (uint64_t)r * 100u < expect * (100u - CYC_RATE_TOL) ||
		    (uint64_t)r * 100u > expect * (100u + CYC_RATE_TOL)) {
			invalid(c->name, mode, "cyccnt_vs_wall_clock", -1, r);
		}
		for (int i = 0; i < CYC_PASSES * nfr; i++) {
			if (t_tot[i] < CYC_TOT_MIN || t_tot[i] > CYC_TOT_MAX) {
				invalid(c->name, mode, "total_out_of_range", i % nfr, t_tot[i]);
			}
			if (t_dec[i] < CYC_DEC_MIN) {
				invalid(c->name, mode, "dec4_out_of_range", i % nfr, t_dec[i]);
			}
			if (t_fin[i] < CYC_FIN_MIN || t_enc[i] < t_fin[i]) {
				invalid(c->name, mode, "enc_fin_inconsistent", i % nfr, t_fin[i]);
			}
		}
	}
	if (ci < cyc_nrefs) {
		const int ok = cp == cyc_refs[ci].pkt[forced] && cd == cyc_refs[ci].dec[forced];

		bad += !ok;
		cyc_print("CYC,check,clip=%s,mode=%s,pkt_crc=%08x,dec_crc=%08x,%s\n", c->name, mode, (unsigned)cp,
			  (unsigned)cd, (ok && !bad) ? "PASS" : "FAIL");
	} else {
		bad++;
		cyc_print("CYC,check,clip=%s,mode=%s,no_reference,FAIL\n", c->name, mode);
	}
	static const char *const wn[4] = { "enc", "fin", "dec4", "total" };
	const uint32_t *const tv[4] = { t_enc, t_fin, t_dec, t_tot };

	for (int p = 0; p < 2; p++) {
		const int i0 = p ? nfr : 0, i1 = p ? CYC_PASSES * nfr : nfr;

		if (i1 <= i0) {
			continue;
		}
		for (int w = 0; w < 4; w++) {
			const struct stat3 s = stats(tv[w], i0, i1, nfr);

			cyc_print("CYC,clip=%s,mode=%s,pass=%s,what=%s,n=%d,mean=%u,p99=%u,max=%u,max_frame=%d,src_frame=%d\n",
				  c->name, mode, p ? "warm" : "cold", wn[w], i1 - i0, (unsigned)s.mean, (unsigned)s.p99,
				  (unsigned)s.max, s.max_at, c->frame0 + s.max_at);
		}
	}
	for (int i = 0; i < CYC_PASSES * nfr; i++) {   /* worst frames per mode, with and without frame 0 */
		for (int x = 0; x < 2; x++) {
			struct worst *w = &wst[forced][x];

			if ((x == 0 || i % nfr != 0) && t_tot[i] > w->cyc) {
				w->cyc = t_tot[i];
				w->frame = (uint32_t)(i % nfr);
				w->src = (uint32_t)(c->frame0 + (int)w->frame);
				w->pass = (uint32_t)(i / nfr);
				w->clip = c->name;
			}
		}
	}
	return bad;
}

int cyc_run(int host, uint32_t hz, int *inv)
{
	int bad = 0;

	core_hz_meas = hz;
	n_invalid = 0;

	if (host) {   /* reference CRCs for src/cyc_ref.c */
		for (int ci = 0; ci < cyc_nclips; ci++) {
			uint32_t r[4];

			for (int f = 0; f < 2; f++) {
				const struct cyc_clip *c = &cyc_clips[ci];
				const int nfr = c->nfr > CYC_MAXFR ? CYC_MAXFR : c->nfr;
				uint32_t pc = 0, dc = 0;

				adp_enc_init(&enc);
				for (int d = 0; d < 4; d++) {
					adp_dec_init(&dec[d]);
				}
				for (int k = 0; k < nfr; k++) {
					memcpy(xr, &c->pcm[k * ADP_FRAME_NS], sizeof(xr));
					for (int s = 0; s < 3; s++) {
						adp_enc_push(&enc, &xr[s * (ADP_FRAME_NS / 3)], ADP_FRAME_NS / 3);
					}
					if (f) {
						for (int j = 0; j < ADP_ORDER; j++) {
							enc.lsfx[j] = 0.999f - 1e-4f * (float)j;
						}
					}
					adp_enc_finish(&enc, pkt);
					for (int d = 0; d < 4; d++) {
						adp_decode(&dec[d], pkt, out);
					}
					pc = crc32_upd(pc, pkt, ADP_PKT_BYTES);
					dc = crc32_upd(dc, (const uint8_t *)out, (int)sizeof(out));
				}
				r[f] = pc;
				r[2 + f] = dc;
			}
			cyc_print("REF,%d,%s,0x%08xu,0x%08xu,0x%08xu,0x%08xu\n", ci, cyc_clips[ci].name, (unsigned)r[0],
				  (unsigned)r[1], (unsigned)r[2], (unsigned)r[3]);
		}
		return 0;
	}
	memset(wst, 0, sizeof(wst));
	for (int ci = 0; ci < cyc_nclips; ci++) {
		cyc_print("CYC,clip_info,clip=%s,src=%s,src_frame0=%d,frames=%d\n", cyc_clips[ci].name, cyc_clips[ci].src,
			  cyc_clips[ci].frame0, cyc_clips[ci].nfr);
		bad += run_clip(ci, 0, 0);
		bad += run_clip(ci, 1, 0);
	}
	*inv = n_invalid;
	cyc_bad = bad;
	static const char *const en[NES] = { "entry", "win_autocorr", "levinson", "a2lsf", "nf_lsfq_interp_lsf2a",
		"sf0", "res0", "sf1", "res1", "sf2", "res2", "pack", "tail" };
	static const char *const dn[NDS] = { "entry", "unpack", "lsfdeq_interp_lsf2a", "synthesis", "tail_fade_pcm" };
	for (int m = 0; m < 2; m++) {
		for (int s = 0; s < NES; s++) cyc_print("CYC,prof,mode=%s,part=enc_finish,stage=%s,mean=%u,max=%u\n", m ? "forced" : "normal", en[s], (unsigned)(pe_sum[m][s] / p_n[m]), (unsigned)pe_max[m][s]);
		for (int s = 0; s < NDS; s++) cyc_print("CYC,prof,mode=%s,part=dec0,stage=%s,mean=%u,max=%u\n", m ? "forced" : "normal", dn[s], (unsigned)(pd_sum[m][s] / p_n[m]), (unsigned)pd_max[m][s]);
	}
	return bad;
}

/* the worst-frame lines; invalid_total = all failed checks (cyc_run's and the caller's clock checks) */
void cyc_worst(int invalid_total)
{
	invalid_total += cyc_bad;
	for (int m = 0; m < 2; m++) {
		for (int x = 0; x < 2; x++) {
			const struct worst *w = &wst[m][x];

			cyc_print("CYC,worst,mode=%s,frames=%s,what=total,cyc=%u,clip=%s,max_frame=%u,src_frame=%u,pass=%u,"
				  "budget=%u,%s\n", m ? "forced" : "normal", x ? "excl_frame0" : "all", (unsigned)w->cyc,
				  w->clip ? w->clip : "-", (unsigned)w->frame, (unsigned)w->src, (unsigned)w->pass, BUDGET,
				  invalid_total ? "INVALID" : (w->cyc <= BUDGET ? "WITHIN" : "OVER"));
		}
	}
}
