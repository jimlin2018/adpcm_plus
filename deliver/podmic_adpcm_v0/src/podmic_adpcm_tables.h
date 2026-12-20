/*
 * PodMic Air ADPCM v0: table layout (the values are in podmic_adpcm_tables.c, versioned).
 *
 * Copyright (c) 2026 RODE. RODE proprietary.
 */
#ifndef PODMIC_ADPCM_TABLES_H_
#define PODMIC_ADPCM_TABLES_H_

#include <stdint.h>
#include "podmic_adpcm.h"

#define ADP_GRID 256   /* LSF root search grid over (0, pi) */

struct adp_tables {
	uint32_t version;
	const char *name;
	uint8_t lsf_bits[ADP_ORDER];          /* bits per LSF index (sum 32) */
	float lsf_mean[ADP_ORDER];            /* rad */
	float lsf_tab[ADP_ORDER][16];         /* LSF deviation levels (rad), 2^bits used */
	float lsf_min_gap;                    /* rad */
	float lev[16];                        /* residual magnitude levels (sign separate, no zero level) */
	float thr[15];                        /* decision thresholds between lev[] */
	float jay[16];                        /* in-block envelope step (log2) per magnitude index */
	float sf_min_log2, sf_step, sf_bias, fine_clamp;
	float lagwin[ADP_ORDER + 1];          /* autocorrelation lag window */
	float wnc;                            /* white-noise correction factor on R[0] */
	float gamma_pow[ADP_ORDER];           /* bandwidth expansion gamma^k, k = 1..ORDER */
	float nf_g1_pow[ADP_ORDER], nf_g2_pow[ADP_ORDER], nf_tilt;   /* noise feedback (encoder only) */
	float win[2 * ADP_FRAME_NS];          /* LPC analysis window */
	float grid_cos[ADP_GRID + 1];         /* cos(pi i / GRID) */
	uint16_t conceal_full, fade_len, xfade_len, mute_after, fadein_len;   /* samples / packets */
};

extern const struct adp_tables adp_tab;

#endif /* PODMIC_ADPCM_TABLES_H_ */
