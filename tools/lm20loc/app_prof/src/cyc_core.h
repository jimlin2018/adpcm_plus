/* podmic_adpcm LM20 worst-frame cycle test: target-independent core (also built on the host by
 * tools/gen_cyc_data.py to produce the expected CRCs in src/cyc_ref.c). */
#ifndef CYC_CORE_H_
#define CYC_CORE_H_
#include <stdint.h>

struct cyc_clip {
	const char *name;      /* clip name */
	const char *src;       /* source clip and licence (all synthetic) */
	int frame0;            /* first frame of this segment in the source clip */
	int nfr;               /* frames in the segment */
	const int16_t *pcm;    /* nfr x 144 samples, mono, 48 kHz */
};
extern const struct cyc_clip cyc_clips[];
extern const int cyc_nclips;

/* expected CRC-32 of the packets and of decoder 3's output, per clip: [0] normal, [1] forced worst seed */
struct cyc_ref { uint32_t pkt[2], dec[2]; };
extern const struct cyc_ref cyc_refs[];
extern const int cyc_nrefs;

/* platform hooks */
uint32_t cyc_now(void);          /* DWT->CYCCNT on the target, 0 on the host */
uint64_t cyc_wall_us(void);      /* wall clock in us (system timer, independent of the DWT), 0 on the host */
unsigned cyc_irq_off(void);
void cyc_irq_on(unsigned key);
void cyc_print(const char *fmt, ...);

/* plausibility limits: a measurement outside them is INVALID (not WITHIN / OVER) */
#define CYC_HZ_NOM   128000000u   /* nominal core clock */
#define CYC_HZ_TOL   4u           /* measured clock within +-4 % of nominal (the DK measured 127.4 MHz) */
#define CYC_RATE_TOL 3u           /* CYCCNT advance over a clip within +-3 % of (measured clock x wall time) */
#define CYC_TOT_MIN  30000u       /* 1 enc + 4 dec per frame: sane range (0.9.0 measures ~145-175 k) */
#define CYC_TOT_MAX  1000000u
#define CYC_DEC_MIN  20000u       /* 4 decodes */
#define CYC_FIN_MIN  10000u       /* adp_enc_finish */

/* runs everything, prints the CYC lines; returns the number of CRC mismatches (host: prints REF lines).
 * hz = the measured core clock (target); *invalid = number of failed plausibility checks (target). */
int cyc_run(int host, uint32_t hz, int *invalid);
/* prints the CYC,worst lines (normal / forced, all frames / frame 0 excluded); verdict INVALID if
 * invalid_total > 0 or a CRC check failed, else WITHIN / OVER */
void cyc_worst(int invalid_total);
#endif
