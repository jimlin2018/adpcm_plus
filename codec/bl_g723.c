/*
 * Third-party baseline: CCITT G.723 40 kbit/s (5 bit) ADPCM, Sun Microsystems reference code.
 *
 * Our own driver (RODE). It links the unmodified Sun files from third_party/g72x_sun/
 * (g72x.c, g723_40.c, g711.c; "provided for unrestricted use", see README); nothing
 * of the Sun code is copied here. Built by tools/bl_build.sh.
 *
 * Runs directly at 48 kHz mono. Input is 16-bit linear PCM with
 * AUDIO_ENCODING_LINEAR, as in the Sun encode.c (-l): the coder shifts it to
 * 14 bit internally (sl >>= 2) and returns sr << 2.
 *
 * Packet: 120 samples -> 120 x 5 bit = 75 B, LSB-first bit packing as in encode.c.
 * No header: the coder is fully backward adaptive.
 * Lost packet: the decoder outputs 120 zeros and its state is not advanced (codes
 * not fed). There is no resync point; the decoder re-converges only through the
 * leakage of its adaptive predictor / step size (G.726-style mistracking recovery).
 *
 *   long bl_encode(x[n], n, buf, cap)              -> bytes written (npk * 75)
 *   void bl_decode(buf, nbytes, n, loss[npk] or NULL, y[n])
 * With -DBL_BENCH: main(in.i16) encodes then decodes the file (for callgrind,
 * --toggle-collect=bl_enc_unit / bl_dec_unit).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "g72x.h"

#define PKT_N 120
#define PKT_B 75

void g72x_init_state(struct g72x_state *);   /* g72x.h declares it as g72x_init_stat (typo in the original) */

static struct g72x_state enc_st, dec_st;

__attribute__((noinline)) void bl_enc_unit(const int16_t *in, uint8_t *out)
{
    uint32_t acc = 0;
    int nb = 0, j = 0;
    for (int i = 0; i < PKT_N; i++) {
        int code = g723_40_encoder(in[i], AUDIO_ENCODING_LINEAR, &enc_st);
        acc |= (uint32_t)(code & 0x1f) << nb;
        nb += 5;
        while (nb >= 8) {
            out[j++] = acc & 0xff;
            acc >>= 8;
            nb -= 8;
        }
    }
}

__attribute__((noinline)) void bl_dec_unit(const uint8_t *in, int16_t *out)
{
    if (!in) {
        memset(out, 0, PKT_N * sizeof(int16_t));
        return;
    }
    uint32_t acc = 0;
    int nb = 0, j = 0;
    for (int i = 0; i < PKT_N; i++) {
        while (nb < 5) {
            acc |= (uint32_t)in[j++] << nb;
            nb += 8;
        }
        int v = g723_40_decoder(acc & 0x1f, AUDIO_ENCODING_LINEAR, &dec_st);
        acc >>= 5;
        nb -= 5;
        out[i] = v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
    }
}

long bl_encode(const int16_t *x, int n, uint8_t *buf, long cap)
{
    int npk = (n + PKT_N - 1) / PKT_N;
    if ((long)npk * PKT_B > cap) {
        return -1;
    }
    int16_t blk[PKT_N];
    g72x_init_state(&enc_st);
    for (int p = 0; p < npk; p++) {
        int m = n - p * PKT_N < PKT_N ? n - p * PKT_N : PKT_N;
        memset(blk, 0, sizeof(blk));
        memcpy(blk, x + p * PKT_N, m * sizeof(int16_t));
        bl_enc_unit(blk, buf + (long)p * PKT_B);
    }
    return (long)npk * PKT_B;
}

void bl_decode(const uint8_t *buf, long nbytes, int n, const uint8_t *loss, int16_t *y)
{
    (void)nbytes;
    int npk = (n + PKT_N - 1) / PKT_N;
    int16_t blk[PKT_N];
    g72x_init_state(&dec_st);
    for (int p = 0; p < npk; p++) {
        int lost = loss && loss[p];
        bl_dec_unit(lost ? NULL : buf + (long)p * PKT_B, blk);
        int m = n - p * PKT_N < PKT_N ? n - p * PKT_N : PKT_N;
        memcpy(y + p * PKT_N, blk, m * sizeof(int16_t));
    }
}

#ifdef BL_BENCH
int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: bl_g723_bench in.i16\n");
        return 2;
    }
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
    long cap = (n / PKT_N + 1) * PKT_B;
    uint8_t *buf = malloc(cap);
    long nb = bl_encode(x, (int)n, buf, cap);
    bl_decode(buf, nb, (int)n, NULL, y);
    long acc = 0;
    for (long i = 0; i < n; i++) {
        acc += y[i];
    }
    printf("samples %ld bytes %ld chk %ld\n", n, nb, acc);
    return 0;
}
#endif
