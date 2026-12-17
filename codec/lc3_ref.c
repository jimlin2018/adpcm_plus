/*
 * ADPCM stage 0 reference codec: liblc3 (third_party/liblc3_wplus, Apache-2.0)
 * encode + decode of a mono 48 kHz float32 file.
 *   lc3_ref HR DT_US BYTES in.f32 out.f32 [loss.txt]
 * HR 1 = LC3plus high-resolution mode, 0 = LC3plus/LC3 normal mode.
 * Built twice by build.sh: with -DNO_LTPF (the encoder disables LTPF every
 * frame, see the sed in build.sh) and without.
 * loss.txt: optional, one 0/1 per frame (1 = lost -> lc3 PLC, decode(NULL)).
 * Output is the raw decoder output (codec delay not removed).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "lc3.h"

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "usage: lc3_ref HR DT_US BYTES in.f32 out.f32 [loss.txt]\n");
        return 2;
    }
    int hr = atoi(argv[1]), dt = atoi(argv[2]), bytes = atoi(argv[3]);
    FILE *fi = fopen(argv[4], "rb"), *fo = fopen(argv[5], "wb");
    FILE *fl = argc > 6 ? fopen(argv[6], "r") : NULL;
    if (!fi || !fo || (argc > 6 && !fl)) {
        return 2;
    }
    int ns = lc3_hr_frame_samples(hr, dt, 48000);
    void *em = malloc(lc3_hr_encoder_size(hr, dt, 48000));
    void *dm = malloc(lc3_hr_decoder_size(hr, dt, 48000));
    lc3_encoder_t enc = lc3_hr_setup_encoder(hr, dt, 48000, 0, em);
    lc3_decoder_t dec = lc3_hr_setup_decoder(hr, dt, 48000, 0, dm);
    if (ns <= 0 || !enc || !dec) {
        fprintf(stderr, "lc3 setup failed\n");
        return 2;
    }
    float *x = calloc(ns, sizeof(float)), *y = calloc(ns, sizeof(float));
    uint8_t frame[1024];
    long nf = 0;
    for (;;) {
        size_t got = fread(x, sizeof(float), ns, fi);
        if (got == 0) {
            break;
        }
        memset(x + got, 0, (ns - got) * sizeof(float));
        int lost = 0;
        if (fl && fscanf(fl, "%d", &lost) != 1) {
            lost = 0;
        }
        if (lc3_encode(enc, LC3_PCM_FORMAT_FLOAT, x, 1, bytes, frame) != 0) {
            fprintf(stderr, "encode error at frame %ld\n", nf);
            return 1;
        }
        if (lc3_decode(dec, lost ? NULL : frame, bytes, LC3_PCM_FORMAT_FLOAT, y, 1) < 0) {
            fprintf(stderr, "decode error at frame %ld\n", nf);
            return 1;
        }
        fwrite(y, sizeof(float), ns, fo);
        nf++;
    }
    fclose(fo);
    fprintf(stderr, "frames %ld ns %d bytes %d hr %d dt %d\n", nf, ns, bytes, hr, dt);
    return 0;
}
