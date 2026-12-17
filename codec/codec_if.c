/*
 * ADPCM stage 0: packet interface around a per-sample ADPCM core.
 *
 * Our own code (RODE). It links against the third-party core in
 * adpcm/third_party/ (confidential, never committed); nothing from that core
 * is copied here, only its public header is included.
 *
 * Packet: 120 samples (2.5 ms @ 48 kHz) -> 1 header byte + 120 * nbits bits,
 * LSB-first bit packing. 5 bit: 1 + 75 = 76 B. 4 bit: 1 + 60 = 61 B.
 * Header: bit7 = reset flag (decoder resets before decoding this packet),
 *         bit0-6 = qsync (encoder envelope, 7 bit).
 *
 * enc_packet(in[120] Q31, out[76]) -> bytes written
 * dec_packet(in[76] or NULL for a lost packet, out[120] Q31) -> 0
 *
 * Loss behaviour of the original core is kept: a lost packet is decoded as
 * idx = 1<<nbits for every sample (core outputs 0, env frozen, predictor state
 * keeps running on the zeros). The next good packet sets env from qsync.
 *
 * Instrumentation (for the stage-0 metrics, off the audio path):
 *  - max |k| (step-down of the predictor polynomial) of the interpolated
 *    predictor actually used for each sample, and of each new predictor
 *    produced by an update;
 *  - quantizer overload count (outermost index) per packet.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "adpcm_fp.h"

#define PKT_N    120
#define PKT_MAX  76
#define UPD_MAX  65536

typedef struct {
    adpcm_pr_t pr;
    adpcm_st_t st;
    adpcm_mem_t mem;
    int nbits;
    int qsync_every_packet;   /* 1: qsync every packet (interface spec); 0: only every count_0 samples */
    int reset_pending;        /* encoder: set reset flag on the next packet */
    int log_on;
    float kint[PKT_N];        /* per-sample max|k| of the interpolated predictor */
    int overload;             /* outermost-index count in the last packet */
    int upd_n;
    float upd_k[UPD_MAX];     /* max|k| of each new predictor */
    int upd_err;              /* update_predictor returned -1 */
    int64_t samples;
    int upd_delay;            /* test only: run the predictor update this many samples after the 288 boundary */
    int upd_wait;
} wg_t;

/* step-down: polynomial A(z) = 1 - sum c_i z^-(i+1); returns max |k| (>= 1 means not minimum phase) */
static float kmax_of(const fp_fract *pred, int n, fp_fract gain)
{
    double a[FILTLEN + 1], b[FILTLEN + 1];
    double g = (double)gain / 2147483648.0;
    int p = n;
    a[0] = 1.0;
    for (int i = 0; i < n; i++) {
        a[i + 1] = -(double)pred[i] / 2147483648.0 * (double)(1 << 2) * g;  /* core FIR coefficient shift = 2 */
    }
    while (p > 0 && fabs(a[p]) < 1e-12) {
        p--;
    }
    double km = 0.0;
    for (int m = p; m >= 1; m--) {
        double k = a[m];
        double ak = fabs(k);
        if (ak > km) {
            km = ak;
        }
        if (ak >= 1.0) {
            break;
        }
        double d = 1.0 - k * k;
        for (int i = 1; i < m; i++) {
            b[i] = (a[i] - k * a[m - i]) / d;
        }
        for (int i = 1; i < m; i++) {
            a[i] = b[i];
        }
    }
    return (float)km;
}

void *wg_new(int nbits, int qsync_every_packet)
{
    wg_t *h = calloc(1, sizeof(wg_t));
    if (!h) {
        return NULL;
    }
    /* the core init accepts 3 / 4 bit only: init as 4 bit, then unlock 5 bit (tables exist in the core) */
    if (adpcm_init_tables(48000, nbits == 3 ? 3 : 4, &h->pr, &h->st) != 0) {
        free(h);
        return NULL;
    }
    if (nbits == 5) {
        h->pr.nbits = 5;
        adpcm_reset(&h->pr, &h->st);
    } else if (nbits != 3 && nbits != 4) {
        free(h);
        return NULL;
    }
    h->nbits = nbits;
    h->qsync_every_packet = qsync_every_packet;
    h->reset_pending = 1;
    return h;
}

void wg_free(void *p) { free(p); }
void wg_set_log(void *p, int on) { ((wg_t *)p)->log_on = on; }
void wg_set_update_delay(void *p, int n) { ((wg_t *)p)->upd_delay = n; }
void wg_force_reset(void *p) { wg_t *h = p; adpcm_reset(&h->pr, &h->st); h->reset_pending = 1; }
int wg_packet_bytes(void *p) { return 1 + (PKT_N * ((wg_t *)p)->nbits + 7) / 8; }

static void after_sample(wg_t *h, int i)
{
    if (h->st.start_sidechain && h->upd_wait < h->upd_delay) {
        h->upd_wait++;  /* simulated late (asynchronous) update, as the WGO2 main loop does it */
    } else if (h->st.start_sidechain) {
        h->upd_wait = 0;
        fp_fract *nxt = (h->st.pred_0 == h->st.pred_1) ? h->st.pred_2 : h->st.pred_1;
        if (adpcm_update_predictor(&h->pr, &h->st, &h->mem) != 0) {
            h->upd_err++;
        } else if (h->log_on && h->upd_n < UPD_MAX) {
            h->upd_k[h->upd_n++] = kmax_of(nxt, h->pr.filtlen, h->pr.pred_gain);
        }
    }
    if (h->log_on) {
        h->kint[i] = kmax_of(h->st.pred, h->pr.filtlen, h->pr.pred_gain);
    }
    h->samples++;
}

int wg_enc_packet(void *p, const int32_t *in, uint8_t *out)
{
    wg_t *h = p;
    int nb = h->nbits, top = (1 << nb) - 1;
    uint8_t hdr = 0;
    if (h->reset_pending) {
        hdr |= 0x80;
        h->reset_pending = 0;
    }
    int qs;
    if (h->qsync_every_packet || h->st.count >= h->pr.count_0) {
        qs = adpcm_encoder_qsync_get(&h->pr, &h->st) & 0x7f;
    } else {
        qs = 0x7f;  /* not sent this packet; decoder keeps its env (only used with qsync_every_packet = 0) */
    }
    hdr |= (uint8_t)qs;
    memset(out, 0, PKT_MAX);
    out[0] = hdr;
    uint32_t acc = 0;
    int nacc = 0, w = 1;
    h->overload = 0;
    for (int i = 0; i < PKT_N; i++) {
        int idx = adpcm_encode_1_sample(&h->pr, &h->st, (fp_fract)in[i]) & top;
        if (idx == 0 || idx == top) {
            h->overload++;
        }
        acc |= (uint32_t)idx << nacc;
        nacc += nb;
        while (nacc >= 8) {
            out[w++] = acc & 0xff;
            acc >>= 8;
            nacc -= 8;
        }
        after_sample(h, i);
    }
    if (nacc > 0) {
        out[w++] = acc & 0xff;
    }
    return w;
}

int wg_dec_packet(void *p, const uint8_t *in, int32_t *out)
{
    wg_t *h = p;
    int nb = h->nbits, top = (1 << nb) - 1;
    h->overload = 0;
    if (!in) {
        for (int i = 0; i < PKT_N; i++) {
            out[i] = adpcm_decode_1_sample(&h->pr, &h->st, (fp_int)(1 << nb));
            after_sample(h, i);
        }
        return 1;
    }
    if (in[0] & 0x80) {
        adpcm_reset(&h->pr, &h->st);
    }
    int qs = in[0] & 0x7f;
    if (h->qsync_every_packet || qs != 0x7f) {
        adpcm_decoder_qsync_set(&h->pr, &h->st, (fp_int)qs);
    }
    uint32_t acc = 0;
    int nacc = 0, r = 1;
    for (int i = 0; i < PKT_N; i++) {
        while (nacc < nb) {
            acc |= (uint32_t)in[r++] << nacc;
            nacc += 8;
        }
        int idx = acc & top;
        acc >>= nb;
        nacc -= nb;
        if (idx == 0 || idx == top) {
            h->overload++;
        }
        out[i] = adpcm_decode_1_sample(&h->pr, &h->st, (fp_int)idx);
        after_sample(h, i);
    }
    return 0;
}

/* logs: kint[120] of the last packet; returns overload count of the last packet */
int wg_get_kint(void *p, float *kint)
{
    wg_t *h = p;
    memcpy(kint, h->kint, sizeof(h->kint));
    return h->overload;
}

/* copies up to n update max|k| values, clears the list; returns count */
int wg_get_updates(void *p, float *k, int n, int *errs)
{
    wg_t *h = p;
    int c = h->upd_n < n ? h->upd_n : n;
    memcpy(k, h->upd_k, c * sizeof(float));
    h->upd_n = 0;
    *errs = h->upd_err;
    return c;
}

/* debug: env and lost_count of the state */
void wg_state(void *p, int32_t *env, int32_t *lost)
{
    wg_t *h = p;
    *env = h->st.env;
    *lost = h->st.lost_count;
}
