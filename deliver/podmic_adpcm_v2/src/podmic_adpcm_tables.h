/*
 * PodMic Air ADPCM: table layout (values in podmic_adpcm_tables_120.c / _144.c, versioned; only the file
 * matching ADP_FRAME_NS produces the symbol).
 *
 * Copyright (c) 2026 RODE. RODE proprietary.
 */
#ifndef PODMIC_ADPCM_TABLES_H_
#define PODMIC_ADPCM_TABLES_H_

#include <stdint.h>
#include "podmic_adpcm.h"

#define ADP_GRID 256   /* LSF root search grid over (0, pi) */
#define ADP_ENV_J 100  /* envelope offset range in 0.01 log2 steps (fine_clamp 1.0) */
/* in-block envelope adaptation (Jayant step per magnitude index): frame 120 only. Frame 144 has none from 0.8
 * (levels retrained without it); its code and tables are compiled out. Part of the format: not an option. */
#define ADP_FINE_ADAPT (ADP_FRAME_NS != 144)

struct adp_tables {
	uint32_t version;
	const char *name;
	uint8_t lsf_bits[ADP_ORDER];          /* bits per LSF index (sum 48 - 15 - ADP_FLAG_BITS) */
	float lsf_mean[ADP_ORDER];            /* rad */
	float lsf_tab[ADP_ORDER][16];         /* LSF deviation levels (rad), 2^bits used */
	float lsf_min_gap;                    /* rad */
	float lev[16];                        /* residual magnitude levels (sign separate, no zero level) */
	float lev_signed[32];                 /* derived: index (sign << 4 | magnitude) -> +-lev */
	float thr[15];                        /* decision thresholds between lev[] */
	float sf_min_log2, sf_step, sf_bias;
#if ADP_FINE_ADAPT
	float jay[16];                        /* in-block envelope step (log2) per magnitude index */
	float fine_clamp;
	/* derived from jay / fine_clamp (same quantizer): jay = jay_i x 0.01, offset clamp +-fine_clamp_i */
	int8_t jay_i[16];
	int16_t fine_clamp_i;
	float env_tab[2 * ADP_ENV_J + 1];     /* 2^(j/100), j = -J..J */
	float inv_tab[2 * ADP_ENV_J + 1];     /* 2^(-j/100) */
#endif
	float lagwin[ADP_ORDER + 1];          /* autocorrelation lag window */
	float wnc;                            /* white-noise correction factor on R[0] */
	float gamma_pow[ADP_ORDER];           /* bandwidth expansion gamma^k, k = 1..ORDER */
	float nf_g1_pow[ADP_ORDER], nf_g2_pow[ADP_ORDER], nf_tilt;   /* noise feedback (encoder only) */
	float win[2 * ADP_FRAME_NS];          /* LPC analysis window (previous + current frame) */
	float grid_cos[ADP_GRID + 1];         /* cos(pi i / GRID) */
	uint16_t conceal_full, fade_len, xfade_len, mute_after, fadein_len;   /* samples / packets */
};

/* Placement of adp_tab (5.2 KB at 144): by default in RAM, as initialised data (copied from flash at start-up
 * with the rest of .data), so the per-frame table reads never wait for flash / RRAM / MRAM or a cache miss.
 * ADP_TAB_SECTION overrides the section name (e.g. a TCM data section); ADP_TAB_IN_RAM=0 keeps it in .rodata
 * (flash). Only the location changes, never the values or the output.
 */
#ifndef ADP_TAB_IN_RAM
#define ADP_TAB_IN_RAM 1
#endif
#ifndef ADP_TAB_SECTION
#define ADP_TAB_SECTION ".data.adp_tab"
#endif
#if ADP_TAB_IN_RAM && defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
#define ADP_TAB_PLACE __attribute__((section(ADP_TAB_SECTION)))
#else
#define ADP_TAB_PLACE
#endif

extern const struct adp_tables adp_tab;

#endif /* PODMIC_ADPCM_TABLES_H_ */
