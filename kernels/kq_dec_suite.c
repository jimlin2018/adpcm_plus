/*
 * kq_dec_suite.c - decoder core correctness suite (own translation unit, our own code).
 * Deterministic integer streams (xorshift32): random sorted LSF sets (normal and very close
 * spacing = peaky filters), random scale factors / indices incl. full-scale saturation, loss
 * patterns incl. bursts past the fade. One CRC32 per test; PC (C path) and DK (ARM path) must agree.
 */
#include <string.h>
#include "kq_dec.h"

const char *const kqd_test_names[KQD_NTEST] = {
    "lsf_to_lpc", "deq_table", "sub_coef", "packet32", "packet16", "loss32", "loss16", "synth32_pair_eq_single",
};

static uint32_t s_rnd;
static uint32_t rnd(void)
{
    uint32_t x = s_rnd;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return s_rnd = x;
}

static void crc_put(uint32_t *c, const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t v = *c;
    for (uint32_t i = 0; i < n; i++) {
        v ^= b[i];
        for (int k = 0; k < 8; k++) {
            v = (v >> 1) ^ (0xedb88320u & (0u - (v & 1u)));
        }
    }
    *c = v;
}

/* sorted LSFs in (0, 32768) with minimum spacing sp */
static void rnd_lsf(int16_t *l, int ord, int sp)
{
    int32_t w = 0;
    for (int i = 0; i < ord; i++) {
        int32_t room = 32700 - w - (ord - i) * sp;
        uint32_t r = rnd();
        w += sp + (int32_t)(r % (uint32_t)(room / (ord - i) * 2 + 1));
        if (w > 32700 - (ord - i - 1) * sp) {
            w = 32700 - (ord - i - 1) * sp;
        }
        l[i] = (int16_t)w;
    }
}

static void rnd_packet(uint8_t *idx, uint8_t *sf, int16_t *lsf, int ord, int mode)
{
    for (int i = 0; i < KQ_PKT; i++) {
        uint32_t r = rnd();
        idx[i] = (uint8_t)(mode == 2 ? (15 | (r & 16)) : (r & 31));   /* mode 2: top levels only */
    }
    for (int s = 0; s < KQ_NSUB; s++) {
        uint32_t r = rnd();
        sf[s] = (uint8_t)(mode == 2 ? 31 : mode == 1 ? 8 + r % 8 : r % 32);
    }
    rnd_lsf(lsf, ord, mode == 1 ? 16 : 100);
}

int kqd_suite(const kqd_api *D, uint32_t *crc_out, int max)
{
    uint32_t c[KQD_NTEST];
    static kq_dec d, d2;
    uint8_t idx[KQ_PKT], sf[KQ_NSUB];
    int16_t lsf[16];
    int32_t y[KQ_PKT], y2[KQ_PKT], a[16];
    const kq_qtab *qt = &kq_qtab_placeholder;
    for (int i = 0; i < KQD_NTEST; i++) {
        c[i] = 0xffffffffu;
    }

    s_rnd = 0x1234567u;
    for (int t = 0; t < 400; t++) {
        int ord = (t & 1) ? 16 : 12;
        rnd_lsf(lsf, ord, (t & 2) ? 16 : 120);
        int rc = D->lsf_to_lpc(lsf, ord, a);
        crc_put(&c[0], a, (uint32_t)ord * 4);
        crc_put(&c[0], &rc, 4);
    }
    D->init(&d, 16, qt);
    for (int sfi = 0; sfi < 32; sfi++) {
        D->deq_table(&d, sfi);
        crc_put(&c[1], d.tq32, sizeof(d.tq32));
        crc_put(&c[1], d.tq16, sizeof(d.tq16));
    }
    for (int t = 0; t < 200; t++) {
        int ord = (t & 1) ? 16 : 12;
        D->init(&d, ord, qt);
        rnd_lsf(d.lsf_prev, ord, 60);
        rnd_lsf(d.lsf_cur, ord, (t & 2) ? 16 : 60);
        for (int s = 0; s < KQ_NSUB; s++) {
            D->sub_coef(&d, s);
            crc_put(&c[2], d.ar, sizeof(d.ar));
            crc_put(&c[2], d.ar16, sizeof(d.ar16));
        }
        crc_put(&c[2], &d.n_sat16, 4);
        crc_put(&c[2], &d.n_range, 4);
    }
    for (int path = 0; path < 2; path++) {
        for (int ord = 12; ord <= 16; ord += 4) {
            for (int mode = 0; mode < 3; mode++) {
                s_rnd = 0x9e3779b9u + (uint32_t)(ord * 3 + mode);
                D->init(&d, ord, qt);
                for (int pk = 0; pk < 60; pk++) {
                    rnd_packet(idx, sf, lsf, ord, mode);
                    (path ? D->packet16 : D->packet32)(&d, idx, sf, lsf, y);
                    crc_put(&c[3 + path], y, sizeof(y));
                }
                crc_put(&c[3 + path], d.h32, sizeof(d.h32));
                crc_put(&c[3 + path], d.h16, sizeof(d.h16));
            }
            /* loss: single, 2-burst, 7-burst (past the 10 ms fade), recovery */
            s_rnd = 0x51ed27u + (uint32_t)ord;
            D->init(&d, ord, qt);
            for (int pk = 0; pk < 80; pk++) {
                int lost = pk == 10 || pk == 20 || pk == 21 || (pk >= 40 && pk < 47) || pk == 79;
                rnd_packet(idx, sf, lsf, ord, pk % 3 == 0 ? 1 : 0);
                if (lost) {
                    (path ? D->lost16 : D->lost32)(&d, y);
                } else {
                    (path ? D->packet16 : D->packet32)(&d, idx, sf, lsf, y);
                }
                crc_put(&c[5 + path], y, sizeof(y));
                crc_put(&c[5 + path], &d.lost, 4);
            }
        }
    }
    /* 2-outputs-per-pass synthesis == 1-output-per-pass synthesis */
    s_rnd = 0x77u;
    uint32_t bad = 0;
    for (int t = 0; t < 100; t++) {
        int ord = (t & 1) ? 16 : 12;
        D->init(&d, ord, qt);
        rnd_packet(idx, sf, lsf, ord, t % 3);
        memcpy(d.lsf_cur, lsf, sizeof(lsf));
        D->sub_coef(&d, 1);
        D->deq_table(&d, sf[0]);
        for (int k = 0; k < KQD_HN; k++) {
            d.h32[k] = (int32_t)rnd() >> (t % 8);
        }
        d2 = d;
        D->synth32(&d, idx, y);
        D->synth32_1(&d2, idx, y2);
        bad += memcmp(y, y2, KQ_SUB * 4) != 0;
        crc_put(&c[7], y, KQ_SUB * 4);
    }
    crc_put(&c[7], &bad, 4);
    int n = max < KQD_NTEST ? max : KQD_NTEST;
    for (int i = 0; i < n; i++) {
        crc_out[i] = ~c[i];
    }
    return n;
}
