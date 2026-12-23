/*
 * PodMic Air ADPCM: RODE's own forward-adaptive ADPCM, 48 kHz mono.
 *
 *   Frame format v2 (default):  144 samples (3 ms)   -> 87 bytes   (residual 4.5 bits per sample; 0.9.0)
 *   Frame format v0 (option):   120 samples (2.5 ms) -> 81 bytes   (residual 5 bits per sample; build with -DADP_FRAME_NS=120)
 *   0.9.0 is not compatible with 0.8.x / 0.7.x at frame 144 (96 B packets); frame 120 is unchanged.
 *   0.9.2 (bitstream 0x84): T1 refinement on tonal frames (see ADP_T1); other frames as 0.9.0 / 0.9.1 (0x83).
 *
 *   encode: one frame of samples -> one packet      decode: one packet (or NULL = lost) -> one frame
 *
 * Single-precision float, no libm, no malloc, no global state: every encoder / decoder is a
 * caller-owned struct, so any number of instances can run (e.g. 1 encoder + 4 decoders).
 * Not thread-safe per instance; different instances are independent.
 * Algorithmic delay: none beyond the frame (no look-ahead).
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

#ifndef ADP_FRAME_NS
#define ADP_FRAME_NS   144     /* samples per frame / packet */
#endif

#define ADP_SR_HZ      48000
#define ADP_ORDER      12
#define ADP_NSUB       3       /* LSF interpolation subblocks = scale-factor blocks */
#define ADP_SF_LEN     (ADP_FRAME_NS / ADP_NSUB)

#if ADP_FRAME_NS == 144
#define ADP_PKT_BYTES  87      /* 696 bits: 3 x 5 scale + 33 LSF + 72 x 9 residual (pairs, 4.5 bit / sample) */
#define ADP_FLAG_BITS  0
#elif ADP_FRAME_NS == 120
#define ADP_PKT_BYTES  81      /* 648 bits: 1 flag + 3 x 5 scale + 32 LSF + 120 x 5 residual */
#define ADP_FLAG_BITS  1
#else
#error "ADP_FRAME_NS must be 144 (format v2) or 120 (format v0)"
#endif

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
	float a[ADP_NSUB][ADP_ORDER];     /* A(z) = 1 - sum a_k z^-k, per subblock of the current frame */
	float alast[ADP_ORDER];           /* last subblock of the previous frame (concealment) */
	float lsf_prev[ADP_ORDER];
};

/* adaptive tonal noise shaping in the encoder (frame 144 only; no side info, decoder unaffected) */
#define ADP_TONAL_SHAPE (ADP_FRAME_NS == 144)

/* T1 (0.9.2, bitstream 0x84, frame 144 only): on tonal frames the 4 LSFs around the 2 narrowest gaps get 2 extra
 * bits each, paid by 18 residual pairs coded with sample 0 on every other level; signalled by an escape code in
 * pair 0. Other frames are bit-identical to 0x83, and the decoder also decodes 0x83 streams bit-identically. */
#define ADP_T1 (ADP_FRAME_NS == 144)

#define ADP_AC_PAD     8          /* zeros in front of the windowed buffer (autocorrelation) */

typedef struct {
	struct adp_syn s;
	float xin[2 * ADP_FRAME_NS];      /* analysis buffer: previous + current frame */
	float wxb[ADP_AC_PAD + 2 * ADP_FRAME_NS];     /* windowed analysis buffer (zero padding first) */
	float acc[ADP_ORDER + 1];         /* autocorrelation partial sums of the frame being pushed */
	float qh[ADP_ORDER + 1], eh[ADP_ORDER + 1];   /* noise-feedback histories, oldest first */
	float lsfx[ADP_ORDER];            /* previous frame's unquantized LSF as cos(LSF) (seeds the root search) */
	uint32_t n_pkt, lsf_fail;
	uint16_t n_in, n_ac;              /* samples pushed into the current frame / autocorrelation done up to */
	uint8_t lsfx_ok;                  /* lsfx valid */
#if ADP_TONAL_SHAPE
	uint8_t tn_on;                    /* adaptive tonal noise shaping engaged (hysteresis state) */
	uint8_t tn_run;                   /* consecutive frames towards entering (off) / leaving (on) */
	uint32_t n_tonal;                 /* statistics: frames coded with tonal shaping (t > 0) */
#endif
#if ADP_T1
	uint8_t t1_off;                   /* 1: never code T1 frames (0x83-compatible packets); set after init */
	uint32_t n_t1;                    /* statistics: T1 frames */
#endif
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

/* Split encoder (lower latency): push the frame's samples as they arrive, in any chunk sizes, then call
 * adp_enc_finish() once the frame has ADP_FRAME_NS samples. The analysis window and the autocorrelation
 * are done during push (the first push of a frame also does the previous frame's half); finish does the
 * rest (the critical path after the last sample). The packet is bit-identical to adp_encode() of the same
 * samples; do not mix the two calls within one frame.
 * push returns the number of samples taken (fewer if the frame is full); finish returns 0, or -1 (and
 * writes nothing) if the frame is not complete.
 */
int adp_enc_push(adp_enc_t *enc, const int16_t *pcm, int n);
int adp_enc_push_f32(adp_enc_t *enc, const float *x, int n);
int adp_enc_finish(adp_enc_t *enc, uint8_t pkt[ADP_PKT_BYTES]);
void adp_decode_f32(adp_dec_t *dec, const uint8_t *pkt, float y[ADP_FRAME_NS]);

#if ADP_T1
/* T1 on (default after init / reset: 0x84) or off (on = 0: the packets are 0x83, bit-identical to 0.9.1). */
void adp_enc_set_t1(adp_enc_t *enc, int on);
#endif

/* Library and table versions, e.g. "podmic_adpcm 0.9.0 frame 144 tables 5". */
const char *adp_version(void);
uint32_t adp_tables_version(void);

#ifdef __cplusplus
}
#endif

#endif /* PODMIC_ADPCM_H_ */
