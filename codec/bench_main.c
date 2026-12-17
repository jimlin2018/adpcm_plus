/*
 * Compute profile driver (host): encode + decode + predictor updates of a Q31 int32 file, as the TX / RX
 * would run them, for instruction counting under valgrind --tool=callgrind.
 *   bench_main NBITS in.i32
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "adpcm_fp.h"

static adpcm_pr_t pe, pd;
static adpcm_st_t se, sd;
static adpcm_mem_t mem;

int main(int argc, char **argv)
{
    if (argc < 3) {
        return 2;
    }
    int nb = atoi(argv[1]);
    FILE *f = fopen(argv[2], "rb");
    if (!f) {
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 4;
    fseek(f, 0, SEEK_SET);
    int32_t *x = malloc(n * 4);
    if (fread(x, 4, n, f) != (size_t)n) {
        return 2;
    }
    adpcm_init_tables(48000, 4, &pe, &se);
    adpcm_init_tables(48000, 4, &pd, &sd);
    if (nb == 5) {
        pe.nbits = pd.nbits = 5;
        adpcm_reset(&pe, &se);
        adpcm_reset(&pd, &sd);
    }
    long acc = 0;
    for (long i = 0; i < n; i++) {
        fp_int idx = adpcm_encode_1_sample(&pe, &se, x[i]);
        acc += adpcm_decode_1_sample(&pd, &sd, idx);
        if (se.start_sidechain) {
            adpcm_update_predictor(&pe, &se, &mem);
        }
        if (sd.start_sidechain) {
            adpcm_update_predictor(&pd, &sd, &mem);
        }
        if (se.count >= pe.count_0) {
            adpcm_decoder_qsync_set(&pd, &sd, adpcm_encoder_qsync_get(&pe, &se));
        }
    }
    printf("%ld samples, checksum %ld\n", n, acc);
    return 0;
}
