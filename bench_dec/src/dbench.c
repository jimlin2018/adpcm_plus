/*
 * Optimised decoder benchmark, runner (our own code). Same file on the DK (main.c) and on the PC
 * (host_main.c, C path only, no timing: it prints the reference CRCs).
 *
 * For every decoder variant (src/dinst_*.c, kernels/kq_dec.c compiled with different options /
 * placement):
 *  - bit-exact: decoder suite (kernels/kq_dec_suite.c), CRC32 per test vs the PC golden values
 *    (build/kernels/kqd_golden.h);
 *  - real stream: 400 packets of voice_f_close (own encoder model, order 16, build/kdec/kdec_stream.c)
 *    with a fixed loss pattern (single losses, a 6-packet burst past the fade, a 2-packet burst),
 *    decoded by packet32/lost32 and by packet16/lost16; CRC32 of all outputs vs the PC value in the
 *    stream file. The same packets decoded as order 12 (first 12 LSFs): CRC vs the PC twin;
 *  - timing per packet (DWT cycles, interrupts locked, read overhead removed): pass 0 = cold
 *    (first decode after boot / after the other variants ran), pass 1 = warm; avg / max for
 *    good packets, lost packets and all packets;
 *  - timing of the parts on the same stream: lsf_to_lpc (o12, o16), sub_coef, deq_table,
 *    synth32 (2 outputs per pass), synth32_1 (1 output per pass), synth16.
 * Output: "BENCH,<kind>,key=value,..." lines (tools/kernels_dec_parse.py).
 */
#include <string.h>
#include "dbench.h"
#include "kq_dec.h"
#include "kqd_golden.h"

#ifdef DBENCH_HOST
extern const kqd_api c_mram_dapi;
static const kqd_api *const V[] = {&c_mram_dapi};
#else
extern const kqd_api arm_mram_dapi, arm_mram_sched_dapi, arm_mram_o3_dapi, arm_tcm_dapi, arm_tcm_sched_dapi,
    c_mram_dapi;
static const kqd_api *const V[] = {&arm_mram_dapi, &arm_mram_sched_dapi, &arm_mram_o3_dapi, &arm_tcm_dapi,
                                   &arm_tcm_sched_dapi, &c_mram_dapi};
#endif
#define NV ((int)(sizeof(V) / sizeof(V[0])))

extern const uint8_t kqs_idx[400][120];
extern const uint8_t kqs_sf[400][3];
extern const int16_t kqs_lsf[400][16];
extern const int kqs_npk, kqs_order;
extern const uint32_t kqs_crc32, kqs_crc16;
extern const char kqs_name[];

/* order-12 decode of the same packets: PC twin values (host_main.c output, C path) */
#ifdef DBENCH_GEN12
static const uint32_t kqs12_crc32 = 0, kqs12_crc16 = 0;   /* first host pass: values unknown */
#else
#include "kqd_stream12.h"   /* build/kernels, written by bench_dec/host_ref.sh */
#endif

/* same loss pattern as kernels/test/kq_decprec.c */
static int stream_lost(int pk)
{
    return (pk % 37 == 10) || (pk >= 200 && pk < 206) || (pk >= 300 && pk < 302);
}

static uint32_t crc32_upd(uint32_t c, const void *p, uint32_t n)
{
    const uint8_t *b = p;
    c = ~c;
    for (uint32_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

typedef struct {
    uint32_t n;
    uint64_t sum;
    uint32_t max;
    int32_t at;   /* packet of the max */
} stat_t;

static uint32_t overhead;

static void st_add(stat_t *s, uint32_t v, int at)
{
    s->n++;
    s->sum += v;
    if (v > s->max) {
        s->max = v;
        s->at = at;
    }
}

static unsigned st_avg(const stat_t *s) { return s->n ? (unsigned)(s->sum / s->n) : 0; }

#define TIME(st, at, call)                          \
    do {                                            \
        unsigned key_ = bp_irq_off();               \
        uint32_t t0_ = bp_cycles();                 \
        call;                                       \
        uint32_t t1_ = bp_cycles();                 \
        bp_irq_on(key_);                            \
        st_add(&(st), t1_ - t0_ - overhead, (at)); \
    } while (0)

static void calib(void)
{
    uint32_t best = 0xffffffffu;
    for (int i = 0; i < 64; i++) {
        unsigned key = bp_irq_off();
        uint32_t t0 = bp_cycles();
        uint32_t t1 = bp_cycles();
        bp_irq_on(key);
        if (t1 - t0 < best) {
            best = t1 - t0;
        }
    }
    overhead = best;
}

static kq_dec da, db, dc;
static int32_t y1[KQ_PKT], y2[KQ_PKT];

/* decode the stream with one path; returns CRC32 of all outputs. st[0] good, [1] lost, [2] all */
static uint32_t run_stream(const kqd_api *D, int order, int q15, stat_t st[3])
{
    uint32_t crc = 0;
    memset(st, 0, 3 * sizeof(stat_t));
    D->init(&da, order, &kq_qtab_placeholder);
    for (int pk = 0; pk < kqs_npk; pk++) {
        stat_t one = {0};
        int lost = stream_lost(pk);
        if (lost) {
            if (q15) {
                TIME(one, pk, D->lost16(&da, y1));
            } else {
                TIME(one, pk, D->lost32(&da, y1));
            }
        } else {
            if (q15) {
                TIME(one, pk, D->packet16(&da, kqs_idx[pk], kqs_sf[pk], kqs_lsf[pk], y1));
            } else {
                TIME(one, pk, D->packet32(&da, kqs_idx[pk], kqs_sf[pk], kqs_lsf[pk], y1));
            }
        }
        st_add(&st[lost], one.max, pk);
        st_add(&st[2], one.max, pk);
        crc = crc32_upd(crc, y1, sizeof(y1));
    }
    return crc;
}

enum { P_L2A12, P_L2A16, P_SUBC, P_DEQ, P_S32, P_S32_1, P_S16, NP };
static const char *const pname[NP] = {"lsf_to_lpc_o12", "lsf_to_lpc_o16", "sub_coef_o16", "deq_table",
                                      "synth32",        "synth32_1",      "synth16"};

/* parts on the stream (good packets only, order 16): returns #mismatches synth32 vs synth32_1 */
static int run_parts(const kqd_api *D, stat_t st[NP])
{
    int bad = 0;
    int32_t a[16];
    memset(st, 0, NP * sizeof(stat_t));
    D->init(&da, kqs_order, &kq_qtab_placeholder);
    D->init(&dc, kqs_order, &kq_qtab_placeholder);
    for (int pk = 0; pk < kqs_npk; pk++) {
        if (stream_lost(pk)) {
            continue;
        }
        TIME(st[P_L2A12], pk, D->lsf_to_lpc(kqs_lsf[pk], 12, a));
        TIME(st[P_L2A16], pk, D->lsf_to_lpc(kqs_lsf[pk], 16, a));
        memcpy(da.lsf_prev, da.lsf_cur, sizeof(da.lsf_cur));
        memcpy(da.lsf_cur, kqs_lsf[pk], sizeof(da.lsf_cur));
        memcpy(dc.lsf_prev, dc.lsf_cur, sizeof(dc.lsf_cur));
        memcpy(dc.lsf_cur, kqs_lsf[pk], sizeof(dc.lsf_cur));
        for (int s = 0; s < KQ_NSUB; s++) {
            const uint8_t *idx = kqs_idx[pk] + s * KQ_SUB;
            TIME(st[P_SUBC], pk, D->sub_coef(&da, s));
            TIME(st[P_DEQ], pk, D->deq_table(&da, kqs_sf[pk][s]));
            db = da;
            TIME(st[P_S32], pk, D->synth32(&da, idx, y1));
            TIME(st[P_S32_1], pk, D->synth32_1(&db, idx, y2));
            if (memcmp(y1, y2, KQ_SUB * 4) || memcmp(da.h32, db.h32, sizeof(da.h32))) {
                bad++;
            }
            D->sub_coef(&dc, s);
            D->deq_table(&dc, kqs_sf[pk][s]);
            TIME(st[P_S16], pk, D->synth16(&dc, idx, y1));
        }
    }
    return bad;
}

static const char *const sname[3] = {"good", "lost", "all"};

int dbench_run(void)
{
    int bad = 0;
    calib();
    bp_print("BENCH,info,overhead=%u,ntest=%d,nvar=%d,stream=%s,npk=%d,order=%d\n", (unsigned)overhead, KQD_NTEST,
             NV, kqs_name, kqs_npk, kqs_order);

    /* 1. suites */
    for (int v = 0; v < NV; v++) {
        const kqd_api *D = V[v];
        uint32_t crc[KQD_NTEST];
        bp_mark("suite", D->name);
        uint32_t t0 = bp_cycles();
        kqd_suite(D, crc, KQD_NTEST);
        uint32_t t1 = bp_cycles();
        int pass = 0;
        for (int i = 0; i < KQD_NTEST; i++) {
            if (crc[i] == kqd_golden[i]) {
                pass++;
            } else {
                bp_print("BENCH,cmp,var=%s,test=%s,got=%08x,exp=%08x\n", D->name, kqd_test_names[i],
                         (unsigned)crc[i], (unsigned)kqd_golden[i]);
            }
        }
        bad += KQD_NTEST - pass;
        bp_print("BENCH,suite,var=%s,arm=%d,pass=%d,fail=%d,cycles=%u\n", D->name, D->arm, pass, KQD_NTEST - pass,
                 (unsigned)(t1 - t0));
    }

    /* 2. stream, per packet: pass 0 cold, pass 1 warm; the whole round twice (v2 saw the very
     * first stream decode after boot 2.5x slower than every later one) */
    for (int round = 0; round < 2; round++)
    for (int v = 0; v < NV; v++) {
        const kqd_api *D = V[v];
        bp_mark(round ? "stream_r1" : "stream_r0", D->name);
        for (int q15 = 0; q15 < 2; q15++) {
            for (int o = 0; o < 2; o++) {
                int order = o ? 12 : kqs_order;
                uint32_t exp = o ? (q15 ? kqs12_crc16 : kqs12_crc32) : (q15 ? kqs_crc16 : kqs_crc32);
                for (int pass = 0; pass < 2; pass++) {
                    stat_t st[3];
                    uint32_t crc = run_stream(D, order, q15, st);
                    int ok = crc == exp;
                    bad += !ok;
                    bp_print("BENCH,stream,var=%s,round=%d,path=%s,order=%d,pass=%d,crc=%08x,exp=%08x,ok=%d", D->name,
                             round, q15 ? "q15" : "q31", order, pass, (unsigned)crc, (unsigned)exp, ok);
                    for (int k = 0; k < 3; k++) {
                        bp_print(",%s_n=%u,%s_avg=%u,%s_max=%u,%s_maxpk=%d", sname[k], (unsigned)st[k].n, sname[k],
                                 st_avg(&st[k]), sname[k], (unsigned)st[k].max, sname[k], (int)st[k].at);
                    }
                    bp_print("\n");
                }
            }
        }
    }

    /* 3. parts (warm: second pass) */
    for (int v = 0; v < NV; v++) {
        const kqd_api *D = V[v];
        stat_t st[NP];
        int ne = 0;
        bp_mark("parts", D->name);
        for (int pass = 0; pass < 2; pass++) {
            ne = run_parts(D, st);
        }
        bad += ne != 0;
        bp_print("BENCH,pair_eq,var=%s,mismatch=%d\n", D->name, ne);
        for (int p = 0; p < NP; p++) {
            bp_print("BENCH,part,var=%s,op=%s,n=%u,avg=%u,max=%u\n", D->name, pname[p], (unsigned)st[p].n,
                     st_avg(&st[p]), (unsigned)st[p].max);
        }
        bp_print("BENCH,range,var=%s,n_sat16=%u,n_range=%u\n", D->name, (unsigned)dc.n_sat16, (unsigned)da.n_range);
    }
    bp_print("BENCH,done,bad=%d\n", bad);
    return bad;
}
