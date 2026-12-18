/*
 * Third-party baseline: QOA "Quite OK Audio" (Dominic Szablewski, MIT), 48 kHz mono.
 *
 * Our own driver (RODE). It #includes the QOA single-header implementation at build time:
 *   default        third_party/qoa/qoa.h, unmodified (3-bit residuals)
 *   -DBL_QOA5      out/build/bl/qoa5.h, a patched copy made by tools/bl_qoa5_patch.py
 *                  (5-bit residuals, 16 magnitudes, 13-byte slices; not bitstream compatible)
 * Nothing of the QOA code is copied here. Built by tools/bl_build.sh.
 *
 * QOA: 20-sample slices (4-bit scale factor + 20 residuals), LMS-4 predictor; each frame
 * starts with an 8 B frame header + 16 B LMS state (history + weights, int16).
 * Frame length F (samples) is a run-time parameter: 5120 = native QOA frame, 120 = one frame
 * per packet (header in every packet).
 * Packets: 120 samples = 6 slices; the frame header travels in the packet that holds the
 * frame's first slice. Bytes per 120 samples: 3 bit F=120: 24 + 6 x 8 = 72 B;
 * F=5120: (24 + 256 x 8) / 5120 x 120 = 48.56 B on average.
 * 5 bit: F=120: 24 + 6 x 13 = 102 B; F=5120: 78.56 B on average.
 *
 * Encoder: qoa_encode_frame() of the library, frame by frame, LMS state carried across frames
 * and initialised as qoa_encode() does.
 * Decoder: our own per-slice loop built from the library's qoa_lms_predict / qoa_lms_update /
 * qoa_dequant_tab (needed to decode at slice granularity with lost packets); bl_selftest()
 * checks it bit-exact against the library's qoa_decode_frame().
 * Lost packet: its 6 slices are output as zeros and the LMS state is not advanced; if the lost
 * packet carried a frame header, that header is lost too. The decoder resyncs (loads the LMS
 * state) at the next received frame header: with F=120 at the next packet, with F=5120 up to
 * 106.7 ms later (slices in between are decoded with the stale LMS state; their scale factors
 * are explicit, so only the prediction is wrong).
 *
 *   long bl_encode(x[n], n, buf, cap, F)    -> bytes written (whole stream, no file header)
 *   void bl_decode(buf, nbytes, n, loss[npk] or NULL, y[n], F)
 *   int  bl_selftest(x[n], n, F)            -> mismatching samples (0 = bit exact)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QOA_IMPLEMENTATION
#define QOA_NO_STDIO
#ifdef BL_QOA5
#include "qoa5.h"
#define SLICE_B QOA_SLICE_BYTES
#define QBITS 5
typedef unsigned __int128 slice_t;
#else
#include "qoa.h"
#define SLICE_B 8
#define QBITS 3
typedef qoa_uint64_t slice_t;
#endif

#define PKT_N 120
#define HDR_B (8 + QOA_LMS_LEN * 4)

static qoa_desc enc_q;
static qoa_lms_t dec_lms;

static long frame_bytes(int F)
{
    return HDR_B + (long)((F + QOA_SLICE_LEN - 1) / QOA_SLICE_LEN) * SLICE_B;
}

__attribute__((noinline)) unsigned bl_enc_unit(const int16_t *in, unsigned flen, uint8_t *out)
{
    return qoa_encode_frame(in, &enc_q, flen, out);
}

static void load_header(const uint8_t *h)
{
    unsigned p = 8;
    qoa_uint64_t history = qoa_read_u64(h, &p);
    qoa_uint64_t weights = qoa_read_u64(h, &p);
    for (int i = 0; i < QOA_LMS_LEN; i++) {
        dec_lms.history[i] = (signed short)(history >> 48);
        history <<= 16;
        dec_lms.weights[i] = (signed short)(weights >> 48);
        weights <<= 16;
    }
}

static void dec_slice(const uint8_t *s, int16_t *out, int len)
{
    slice_t v = 0;
    for (int i = 0; i < SLICE_B; i++) {
        v = (v << 8) | s[i];
    }
    const int top = SLICE_B * 8;
    int sf = (int)(v >> (top - 4)) & 0xf;
    for (int i = 0; i < len; i++) {
        int q = (int)(v >> (top - 4 - QBITS * (i + 1))) & ((1 << QBITS) - 1);
        int pred = qoa_lms_predict(&dec_lms);
        int dq = qoa_dequant_tab[sf][q];
        int r = qoa_clamp_s16(pred + dq);
        out[i] = r;
        qoa_lms_update(&dec_lms, r, dq);
    }
}

/* one packet (120 samples at sample offset s0): header if a frame starts in it, then its slices */
__attribute__((noinline)) void bl_dec_unit(const uint8_t *buf, int s0, int m, int F, int lost, int16_t *out)
{
    if (lost) {
        memset(out, 0, m * sizeof(int16_t));
        return;
    }
    long fb = frame_bytes(F);
    for (int s = s0; s < s0 + m; s += QOA_SLICE_LEN) {
        long fi = s / F, si = (s % F) / QOA_SLICE_LEN;
        const uint8_t *fr = buf + fi * fb;
        if (si == 0) {
            load_header(fr);
        }
        int len = s0 + m - s < QOA_SLICE_LEN ? s0 + m - s : QOA_SLICE_LEN;
        dec_slice(fr + HDR_B + si * SLICE_B, out + (s - s0), len);
    }
}

long bl_encode(const int16_t *x, int n, uint8_t *buf, long cap, int F)
{
    if (F % QOA_SLICE_LEN || F > QOA_FRAME_LEN || PKT_N % QOA_SLICE_LEN) {
        return -1;
    }
    long nf = (n + F - 1) / F;
    if (nf * frame_bytes(F) > cap) {
        return -1;
    }
    memset(&enc_q, 0, sizeof(enc_q));
    enc_q.channels = 1;
    enc_q.samplerate = 48000;
    enc_q.samples = n;
    enc_q.lms[0].weights[2] = -(1 << 13);   /* as qoa_encode() */
    enc_q.lms[0].weights[3] = (1 << 14);
    long p = 0;
    for (long s = 0; s < n; s += F) {
        unsigned flen = n - s < F ? (unsigned)(n - s) : (unsigned)F;
        p += bl_enc_unit(x + s, flen, buf + p);
    }
    return p;
}

void bl_decode(const uint8_t *buf, long nbytes, int n, const uint8_t *loss, int16_t *y, int F)
{
    (void)nbytes;
    int npk = (n + PKT_N - 1) / PKT_N;
    memset(&dec_lms, 0, sizeof(dec_lms));
    for (int p = 0; p < npk; p++) {
        int m = n - p * PKT_N < PKT_N ? n - p * PKT_N : PKT_N;
        bl_dec_unit(buf, p * PKT_N, m, F, loss && loss[p], y + p * PKT_N);
    }
}

int bl_selftest(const int16_t *x, int n, int F)
{
    long cap = ((long)n / F + 1) * frame_bytes(F);
    uint8_t *buf = malloc(cap);
    int16_t *a = calloc(n + QOA_FRAME_LEN, 2), *b = calloc(n + QOA_FRAME_LEN, 2);
    long nb = bl_encode(x, n, buf, cap, F);
    bl_decode(buf, nb, n, NULL, a, F);
    qoa_desc d;
    memset(&d, 0, sizeof(d));
    d.channels = 1;
    d.samplerate = 48000;
    long p = 0, s = 0;
    while (s < n) {
        unsigned fl = 0;
        unsigned used = qoa_decode_frame(buf + p, (unsigned)(nb - p), &d, b + s, &fl);
        if (!used || !fl) {
            break;
        }
        p += used;
        s += fl;
    }
    int bad = (s < n) ? n - (int)s : 0;
    for (long i = 0; i < s && i < n; i++) {
        bad += a[i] != b[i];
    }
    free(buf); free(a); free(b);
    return bad;
}

#ifdef BL_BENCH
int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: bl_qoa_bench in.i16 F\n");
        return 2;
    }
    int F = atoi(argv[2]);
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    int16_t *x = malloc(n * 2), *y = malloc(n * 2);
    if (fread(x, 2, n, f) != (size_t)n) {
        return 2;
    }
    fclose(f);
    long cap = (n / F + 1) * frame_bytes(F);
    uint8_t *buf = malloc(cap);
    long nb = bl_encode(x, (int)n, buf, cap, F);
    bl_decode(buf, nb, (int)n, NULL, y, F);
    long acc = 0;
    for (long i = 0; i < n; i++) {
        acc += y[i];
    }
    printf("samples %ld bytes %ld chk %ld\n", n, nb, acc);
    return 0;
}
#endif
