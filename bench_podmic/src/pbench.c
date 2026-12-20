/*
 * podmic_adpcm v0 on the target: bit-exact check against the PC vectors and cycles per packet
 * (1 encoder + 4 decoders, as the dongle master; encoder alone; decoder good / lost packet).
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

static adp_enc_t enc, enc_ol;
static adp_dec_t dec[4];
static uint8_t pkt[ADP_PKT_BYTES];
static int16_t out[ADP_FRAME_NS];

struct st { uint64_t sum; uint32_t max, n; };
static void acc(struct st *s, uint32_t c) { s->sum += c; s->max = c > s->max ? c : s->max; s->n++; }
static void rep(const char *what, const struct st *s)
{
	const uint32_t avg = s->n ? (uint32_t)(s->sum / s->n) : 0;
	/* MHz needed at 400 packets/s = cycles per packet x 400 / 1e6 */
	bp_print("BENCH,cyc,%s,n=%u,avg=%u,max=%u,mhz_avg=%u.%02u,mhz_max=%u.%02u\n", what, (unsigned)s->n,
		 (unsigned)avg, (unsigned)s->max, (unsigned)(avg * 400u / 1000000u), (unsigned)(avg * 400u / 10000u % 100u),
		 (unsigned)(s->max * 400u / 1000000u), (unsigned)(s->max * 400u / 10000u % 100u));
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
			const int16_t *x = &pv_in[k * ADP_FRAME_NS];
			const uint8_t *p = &pv_pkt[k * ADP_PKT_BYTES];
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
	rep("enc_abs", &se);
	rep("enc_openloop", &seo);
	rep("dec_good", &sdg);
	rep("dec_lost", &sdlost);
	rep("1enc_abs+4dec", &s14);
	rep("1enc_openloop+4dec", &s14o);
	return bad;
}
