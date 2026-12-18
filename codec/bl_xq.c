/*
 * Third-party baseline: adpcm-xq (David Bryant, BSD-3-Clause), IMA ADPCM with look-ahead
 * search and noise shaping, 4 or 5 bit.
 *
 * Our own driver (RODE). It links the unmodified library files from third_party/adpcm_xq/
 * (adpcm-lib.c, adpcm-dns.c); nothing of that code is copied here. Built by tools/bl_build.sh.
 *
 * Runs directly at 48 kHz mono, 16-bit PCM.
 * Packet = one IMA block of 120 samples: 4 B header (first sample verbatim, step index)
 * + 119 codes packed into 32-bit words: 4 bit -> 4 + 60 = 64 B, 5 bit -> 4 + 76 = 80 B.
 * The format's exact-fill block sizes would hold 121 (4 bit) or 97 / 129 (5 bit) samples;
 * we encode 120 samples per block and the decoder's extra 1-2 output samples (padding)
 * are dropped, which the library's decoder accepts (see adpcm-lib.c block size comment).
 * Each block is self-contained (header = predictor + index): a lost packet is 120 zeros,
 * the next block decodes exactly.
 * Encoder options as the adpcm-xq command line at 48 kHz: look-ahead depth D (non-
 * exhaustive), noise shaping on = dynamic noise shaping (NOISE_SHAPING_DYNAMIC, the CLI
 * default for sample rates <= 64 kHz); the encoder context carries the shaping state and the
 * step index across blocks. Look-ahead never reaches past the end of the 120-sample block.
 *
 *   long bl_encode(x[n], n, buf, cap, bps, depth, shaping)   -> bytes written
 *   void bl_decode(buf, nbytes, n, loss[npk] or NULL, y[n], bps)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adpcm-lib.h"

#define PKT_N 120

static void *enc_ctx;
static int enc_bps, blk_bytes;

int bl_block_bytes(int bps)
{
    return adpcm_sample_count_to_block_size(PKT_N, 1, bps);
}

__attribute__((noinline)) void bl_enc_unit(const int16_t *in, uint8_t *out)
{
    size_t got = 0;
    adpcm_encode_block_ex(enc_ctx, out, &got, in, PKT_N, enc_bps);
    if ((int)got != blk_bytes) {
        fprintf(stderr, "bl_xq: block %d B, expected %d\n", (int)got, blk_bytes);
        abort();
    }
}

__attribute__((noinline)) void bl_dec_unit(const uint8_t *in, int16_t *out, int bps)
{
    int16_t tmp[256];
    if (!in) {
        memset(out, 0, PKT_N * sizeof(int16_t));
        return;
    }
    int ns = adpcm_decode_block_ex(tmp, in, blk_bytes, 1, bps);
    if (ns < PKT_N) {
        fprintf(stderr, "bl_xq: decoder returned %d samples\n", ns);
        abort();
    }
    memcpy(out, tmp, PKT_N * sizeof(int16_t));
}

long bl_encode(const int16_t *x, int n, uint8_t *buf, long cap, int bps, int depth, int shaping)
{
    int npk = (n + PKT_N - 1) / PKT_N;
    enc_bps = bps;
    blk_bytes = bl_block_bytes(bps);
    if ((long)npk * blk_bytes > cap) {
        return -1;
    }
    enc_ctx = adpcm_create_context(1, 48000, depth & LOOKAHEAD_DEPTH, shaping ? NOISE_SHAPING_DYNAMIC : NOISE_SHAPING_OFF);
    int16_t blk[PKT_N];
    for (int p = 0; p < npk; p++) {
        int m = n - p * PKT_N < PKT_N ? n - p * PKT_N : PKT_N;
        memcpy(blk, x + p * PKT_N, m * sizeof(int16_t));
        for (int i = m; i < PKT_N; i++) {
            blk[i] = m ? blk[m - 1] : 0;   /* last block: repeat the last sample, as adpcm-xq.c does */
        }
        bl_enc_unit(blk, buf + (long)p * blk_bytes);
    }
    adpcm_free_context(enc_ctx);
    enc_ctx = NULL;
    return (long)npk * blk_bytes;
}

void bl_decode(const uint8_t *buf, long nbytes, int n, const uint8_t *loss, int16_t *y, int bps)
{
    (void)nbytes;
    int npk = (n + PKT_N - 1) / PKT_N;
    blk_bytes = bl_block_bytes(bps);
    int16_t blk[PKT_N];
    for (int p = 0; p < npk; p++) {
        int lost = loss && loss[p];
        bl_dec_unit(lost ? NULL : buf + (long)p * blk_bytes, blk, bps);
        int m = n - p * PKT_N < PKT_N ? n - p * PKT_N : PKT_N;
        memcpy(y + p * PKT_N, blk, m * sizeof(int16_t));
    }
}

#ifdef BL_BENCH
int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: bl_xq_bench in.i16 BPS DEPTH\n");
        return 2;
    }
    int bps = atoi(argv[2]), depth = atoi(argv[3]);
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
    long cap = (n / PKT_N + 1) * bl_block_bytes(bps);
    uint8_t *buf = malloc(cap);
    long nb = bl_encode(x, (int)n, buf, cap, bps, depth, 1);
    bl_decode(buf, nb, (int)n, NULL, y, bps);
    long acc = 0;
    for (long i = 0; i < n; i++) {
        acc += y[i];
    }
    printf("samples %ld bytes %ld chk %ld\n", n, nb, acc);
    return 0;
}
#endif
