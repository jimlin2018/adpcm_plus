/*
 * PodMic Air ADPCM v0: RODE's own forward-adaptive ADPCM, 48 kHz mono, 2.5 ms packets.
 *
 *   encode: 120 samples -> 81 bytes      decode: 81 bytes (or NULL = lost) -> 120 samples
 *
 * Single-precision float, no libm, no malloc, no global state: every encoder / decoder is a
 * caller-owned struct, so any number of instances can run (e.g. 1 encoder + 4 decoders).
 * Not thread-safe per instance; different instances are independent.
 * Algorithmic delay: none beyond the 2.5 ms packet (no look-ahead).
 * Build with -ffp-contract=off and without -ffast-math so that every platform produces the
 * same bits as the test vectors (see README.md).
 *
 * Copyright (c) 2026 RODE. RODE proprietary.
 */
#ifndef PODMIC_ADPCM_H_
#define PODMIC_ADPCM_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ADP_SR_HZ      48000
#define ADP_FRAME_NS   120     /* samples per packet (2.5 ms) */
#define ADP_PKT_BYTES  81      /* 648 bits: 1 flag + 3 x 5 scale + 32 LSF + 120 x 5 residual */
#define ADP_ORDER      12
#define ADP_NSUB       3       /* LSF interpolation subblocks = scale-factor blocks */
#define ADP_SF_LEN     40

/* Encoder scale factor: 0 (default, final configuration) = open loop; 1 = refined by
 * analysis-by-synthesis over +-1 step (several times the residual loop, ViSQOL +0.004 offline).
 * The bitstream format and the decoder are the same either way; the test vectors are made with 0.
 */
#ifndef ADP_SF_SEARCH
#define ADP_SF_SEARCH  0
#endif

/* ---- state (treat as opaque; public only so it can be allocated statically) ---- */
struct adp_syn {
	float y[ADP_ORDER];               /* synthesis history, oldest first */
	float a[ADP_NSUB][ADP_ORDER];     /* A(z) = 1 - sum a_k z^-k, per subblock of the current packet */
	float alast[ADP_ORDER];           /* last subblock of the previous packet (concealment) */
	float lsf_prev[ADP_ORDER];
};

typedef struct {
	struct adp_syn s;
	float xin[2 * ADP_FRAME_NS];      /* analysis buffer: previous + current packet */
	float qh[ADP_ORDER + 1], eh[ADP_ORDER + 1];   /* noise-feedback histories, oldest first */
	uint32_t n_pkt, lsf_fail;
} adp_enc_t;

typedef struct {
	struct adp_syn s, conc;
	int32_t lost_run, conceal_n, fade_pos, xf_pos;
	float fgain, conc_gain;
	uint8_t first;
} adp_dec_t;

/* Cold start. reset() = init(): the next packet starts from zero history. */
void adp_enc_init(adp_enc_t *enc);
void adp_enc_reset(adp_enc_t *enc);
void adp_dec_init(adp_dec_t *dec);
void adp_dec_reset(adp_dec_t *dec);

/* 16-bit PCM in / out (full scale +-32768). */
void adp_encode(adp_enc_t *enc, const int16_t pcm[ADP_FRAME_NS], uint8_t pkt[ADP_PKT_BYTES]);
/* pkt == NULL: the packet was lost; concealment (extrapolation, then fade to silence) is output. */
void adp_decode(adp_dec_t *dec, const uint8_t *pkt, int16_t pcm[ADP_FRAME_NS]);

/* Float in / out, full scale +-1.0 (e.g. for 24-bit sources). Same bitstream. */
void adp_encode_f32(adp_enc_t *enc, const float x[ADP_FRAME_NS], uint8_t pkt[ADP_PKT_BYTES]);
void adp_decode_f32(adp_dec_t *dec, const uint8_t *pkt, float y[ADP_FRAME_NS]);

/* Library and table versions, e.g. "podmic_adpcm 0.5.0 tables 1". */
const char *adp_version(void);
uint32_t adp_tables_version(void);

#ifdef __cplusplus
}
#endif

#endif /* PODMIC_ADPCM_H_ */
