/*
 * podmic_adpcm v0 on the target: bit-exact check against the PC vectors and cycles per packet
 * (1 encoder + 4 decoders, as the dongle master; encoder alone; decoder good / lost packet).
 * Default library = open-loop encoder; the second copy (adp_ol_*, src/pinst_ol.c) = AbS search.
 */
#include <stdint.h>
#include <string.h>
#include <cmsis_core.h>
unsigned bp_irq_off(void);
void bp_irq_on(unsigned key);
#include "podmic_adpcm.h"

void bp_print(const char *fmt, ...);
extern const int pv_npk;
extern const int16_t pv_in[], pv_dec[], pv_dec_loss[];
extern const uint8_t pv_pkt[], pv_loss[];
void adp_ol_enc_init(adp_enc_t *e);
void adp_ol_encode(adp_enc_t *e, const int16_t *pcm, uint8_t *pkt);
extern uint32_t pp_t[32];
void adp_pp_enc_init(adp_enc_t *e);
void adp_pp_encode(adp_enc_t *e, const int16_t *pcm, uint8_t *pkt);
void adp_pp_dec_init(adp_dec_t *d);
void adp_pp_decode(adp_dec_t *d, const uint8_t *pkt, int16_t *pcm);


static adp_enc_t enc, enc_ol;
static adp_dec_t dec[4];
static uint8_t pkt[ADP_PKT_BYTES];
static int16_t out[ADP_FRAME_NS];

struct st { uint64_t sum; uint32_t max, n; };
static void acc(struct st *s, uint32_t c) { s->sum += c; s->max = c > s->max ? c : s->max; s->n++; }
static void rep(const char *what, const struct st *s)
{
	const uint32_t avg = s->n ? (uint32_t)(s->sum / s->n) : 0;
	/* MHz needed at the frame rate 48000 / ADP_FRAME_NS (333.3 fps at 144, 400 fps at 120), x100 */
	const uint32_t ma = (uint32_t)((uint64_t)avg * 48000u / ADP_FRAME_NS / 10000u);
	const uint32_t mm = (uint32_t)((uint64_t)s->max * 48000u / ADP_FRAME_NS / 10000u);

	bp_print("BENCH,cyc,%s,n=%u,avg=%u,max=%u,mhz_avg=%u.%02u,mhz_max=%u.%02u\n", what, (unsigned)s->n,
		 (unsigned)avg, (unsigned)s->max, (unsigned)(ma / 100u), (unsigned)(ma % 100u),
		 (unsigned)(mm / 100u), (unsigned)(mm % 100u));
}

void pmicro_run(void);
void tcm_run(void);
/* per-stage cycles: encoder marks 0..11, decoder marks 20..23 (see ADP_PROF_MARK in the library) */
void prof_run_tag(const char *tag);
static void prof_run(void)
{
	prof_run_tag("ram");
}

static int16_t xr[ADP_FRAME_NS];   /* frame input / packet copied to RAM before each timed call */
static uint8_t pr[ADP_PKT_BYTES];

void prof_run_tag(const char *tag)
{
	static const char *const en[] = { "win+autocorr", "levinson", "a2lsf", "nf+lsfq+lsf2a",
		"ol_sf0", "res0", "ol_sf1", "res1", "ol_sf2", "res2" };
	static const char *const dn[] = { "unpack", "lsf2a", "synth" };
	uint64_t es[10] = {0}, ds[3] = {0}, et = 0, dt = 0;
	adp_enc_t e;
	adp_dec_t d;

	adp_pp_enc_init(&e);
	adp_pp_dec_init(&d);
	for (int k = 0; k < pv_npk; k++) {
		memcpy(xr, &pv_in[k * ADP_FRAME_NS], sizeof(xr));
		memcpy(pr, &pv_pkt[k * ADP_PKT_BYTES], sizeof(pr));
		unsigned key = bp_irq_off();
		uint32_t c0 = DWT->CYCCNT;
		adp_pp_encode(&e, xr, pkt);
		uint32_t c1 = DWT->CYCCNT;
		for (int j = 0; j < 10; j++) es[j] += pp_t[j + 1] - pp_t[j];
		adp_pp_decode(&d, pr, out);
		uint32_t c2 = DWT->CYCCNT;
		bp_irq_on(key);
		for (int j = 0; j < 3; j++) ds[j] += pp_t[21 + j] - pp_t[20 + j];
		et += c1 - c0; dt += c2 - c1;
	}
	for (int j = 0; j < 10; j++) bp_print("BENCH,prof,%s,enc,%s,%u\n", tag, en[j], (unsigned)(es[j] / (unsigned)pv_npk));
	bp_print("BENCH,prof,%s,enc,total,%u\n", tag, (unsigned)(et / (unsigned)pv_npk));
	for (int j = 0; j < 3; j++) bp_print("BENCH,prof,%s,dec,%s,%u\n", tag, dn[j], (unsigned)(ds[j] / (unsigned)pv_npk));
	bp_print("BENCH,prof,%s,dec,total,%u\n", tag, (unsigned)(dt / (unsigned)pv_npk));
}

/* split encoder: adp_enc_push in 3 chunks of ADP_FRAME_NS / 3 (as the audio arrives), then adp_enc_finish
 * (the critical path after the frame's last sample); packets checked against the vectors */
static void split_run(void)
{
	struct st sp0 = {0}, sp = {0}, spt = {0}, sf = {0};
	uint32_t bad = 0;

	for (int rep_i = 0; rep_i < 3; rep_i++) {
		adp_enc_init(&enc);
		for (int k = 0; k < pv_npk; k++) {
			uint32_t tot = 0;

			memcpy(xr, &pv_in[k * ADP_FRAME_NS], sizeof(xr));
			for (int c = 0; c < 3; c++) {
				unsigned key = bp_irq_off();
				uint32_t c0 = DWT->CYCCNT;
				adp_enc_push(&enc, &xr[c * (ADP_FRAME_NS / 3)], ADP_FRAME_NS / 3);
				uint32_t c1 = DWT->CYCCNT;
				bp_irq_on(key);
				acc(c == 0 ? &sp0 : &sp, c1 - c0);
				tot += c1 - c0;
			}
			acc(&spt, tot);
			unsigned key = bp_irq_off();
			uint32_t c0 = DWT->CYCCNT;
			adp_enc_finish(&enc, pkt);
			uint32_t c1 = DWT->CYCCNT;
			bp_irq_on(key);
			acc(&sf, c1 - c0);
			bad += memcmp(pkt, &pv_pkt[k * ADP_PKT_BYTES], ADP_PKT_BYTES) != 0;
		}
	}
	rep("split_push_first_chunk", &sp0);
	rep("split_push_other_chunk", &sp);
	rep("split_push_per_frame", &spt);
	rep("split_finish", &sf);
	bp_print("BENCH,exact_split,packets_differ=%u,%s\n", (unsigned)bad, bad ? "FAIL" : "PASS");
}

int pbench_run(void)
{
	int bad = 0;
	uint32_t pd = 0, sd = 0, sdl = 0;
	struct st se = {0}, seo = {0}, sdg = {0}, sdlost = {0}, s14 = {0}, s14o = {0};

	bp_print("BENCH,lib,%s,state_enc=%u,state_dec=%u\n", adp_version(), (unsigned)sizeof(adp_enc_t),
		 (unsigned)sizeof(adp_dec_t));
	/* 1) bit-exact: encoder packets, decoder outputs (no loss, loss pattern) */
	adp_enc_init(&enc);
	adp_dec_init(&dec[0]);
	adp_dec_init(&dec[1]);
	for (int k = 0; k < pv_npk; k++) {
		adp_encode(&enc, &pv_in[k * ADP_FRAME_NS], pkt);
		pd += memcmp(pkt, &pv_pkt[k * ADP_PKT_BYTES], ADP_PKT_BYTES) != 0;
		adp_decode(&dec[0], &pv_pkt[k * ADP_PKT_BYTES], out);
		for (int i = 0; i < ADP_FRAME_NS; i++) sd += out[i] != pv_dec[k * ADP_FRAME_NS + i];
		adp_decode(&dec[1], pv_loss[k] ? NULL : &pv_pkt[k * ADP_PKT_BYTES], out);
		for (int i = 0; i < ADP_FRAME_NS; i++) sdl += out[i] != pv_dec_loss[k * ADP_FRAME_NS + i];
	}
	bad = pd || sd || sdl;
	bp_print("BENCH,exact,packets_differ=%u/%d,dec_samples_differ=%u,dec_loss_samples_differ=%u,%s\n",
		 (unsigned)pd, pv_npk, (unsigned)sd, (unsigned)sdl, bad ? "FAIL" : "PASS");
	/* 2) cycles, interrupts locked per measured call */
	for (int rep_i = 0; rep_i < 3; rep_i++) {
		adp_enc_init(&enc);
		adp_ol_enc_init(&enc_ol);
		for (int d = 0; d < 4; d++) adp_dec_init(&dec[d]);
		for (int k = 0; k < pv_npk; k++) {
			const int16_t *x = xr;
			const uint8_t *p = pr;

			memcpy(xr, &pv_in[k * ADP_FRAME_NS], sizeof(xr));
			memcpy(pr, &pv_pkt[k * ADP_PKT_BYTES], sizeof(pr));
			unsigned key = bp_irq_off();
			uint32_t c0 = DWT->CYCCNT;
			adp_encode(&enc, x, pkt);
			uint32_t c1 = DWT->CYCCNT;
			for (int d = 0; d < 4; d++) adp_decode(&dec[d], p, out);
			uint32_t c2 = DWT->CYCCNT;
			adp_ol_encode(&enc_ol, x, pkt);
			uint32_t c3 = DWT->CYCCNT;
			adp_decode(&dec[0], NULL, out);   /* a lost packet (worst case path) */
			uint32_t c4 = DWT->CYCCNT;
			bp_irq_on(key);
			acc(&se, c1 - c0); acc(&sdg, (c2 - c1) / 4); acc(&s14, c2 - c0);
			acc(&seo, c3 - c2); acc(&s14o, (c3 - c2) + (c2 - c1)); acc(&sdlost, c4 - c3);
		}
	}
	rep("enc_openloop", &se);
	rep("enc_abs", &seo);
	rep("dec_good", &sdg);
	rep("dec_lost", &sdlost);
	rep("1enc_openloop+4dec", &s14);
	rep("1enc_abs+4dec", &s14o);
	split_run();
	prof_run();
	pmicro_run();
	return bad;
}
