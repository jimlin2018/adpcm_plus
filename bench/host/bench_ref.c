/*
 * PC reference for the on-board benchmark: runs the same codec_if.c snapshot
 * + core as the target, on the same input, and writes the expected bitstream
 * and decoded output.
 *
 *   bench_ref <input.i16> <outdir>
 *   -> outdir/bits4.bin bits5.bin (packets back to back), dec4.i32 dec5.i32
 *
 * Encoder: wg_new(bits, 1), packets in order from a fresh instance.
 * Decoder: fresh wg_new(bits, 1), decodes the encoder's bitstream.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *wg_new(int nbits, int qsync_every_packet);
void wg_free(void *p);
int wg_enc_packet(void *p, const int32_t *in, uint8_t *out);
int wg_dec_packet(void *p, const uint8_t *in, int32_t *out);

#define PKT 120

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: bench_ref <input.i16> <outdir>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    int16_t *x = malloc(n * 2);
    if (fread(x, 2, n, f) != (size_t)n) {
        return 2;
    }
    fclose(f);
    long npkt = n / PKT;
    char path[1024];
    for (int bits = 4; bits <= 5; bits++) {
        int nb = 1 + (PKT * bits + 7) / 8;
        uint8_t *bs = calloc(npkt, nb);
        int32_t *dec = calloc(npkt * PKT, 4);
        void *e = wg_new(bits, 1), *d = wg_new(bits, 1);
        int32_t in[PKT];
        uint8_t out[80];
        for (long k = 0; k < npkt; k++) {
            for (int i = 0; i < PKT; i++) {
                in[i] = (int32_t)((uint32_t)(uint16_t)x[k * PKT + i] << 16);
            }
            int w = wg_enc_packet(e, in, out);
            if (w != nb) {
                fprintf(stderr, "packet %ld: %d bytes, expected %d\n", k, w, nb);
                return 1;
            }
            memcpy(bs + k * nb, out, nb);
        }
        for (long k = 0; k < npkt; k++) {
            wg_dec_packet(d, bs + k * nb, dec + k * PKT);
        }
        wg_free(e);
        wg_free(d);
        snprintf(path, sizeof(path), "%s/bits%d.bin", argv[2], bits);
        f = fopen(path, "wb");
        fwrite(bs, nb, npkt, f);
        fclose(f);
        snprintf(path, sizeof(path), "%s/dec%d.i32", argv[2], bits);
        f = fopen(path, "wb");
        fwrite(dec, 4, npkt * PKT, f);
        fclose(f);
        free(bs);
        free(dec);
    }
    printf("bench_ref: %ld packets\n", npkt);
    return 0;
}
