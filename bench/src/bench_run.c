/*
 * ADPCM on-board benchmark, platform-neutral part.
 *
 * For 4 and 5 bit: encode the embedded input with codec_if.c (wg_enc_packet),
 * decode the embedded PC bitstream (wg_dec_packet), time every 120-sample
 * packet, and time the predictor update separately: codec_if.c calls
 * adpcm_update_predictor() inline at the 288-sample boundary; the link wraps
 * that call (-Wl,--wrap=adpcm_update_predictor) so each call is timed on its
 * own, without changing codec_if.c or the core.
 *
 * Compare: bitstream bytes against the PC bitstream, decoded samples against
 * a per-packet CRC32 of the PC output (full PC output stays on the PC; the
 * first mismatching packets are dumped for tools/bench_parse.py).
 *
 * Output: lines "BENCH,<kind>,key=value,..." (see tools/bench_parse.py).
 */
#include <stdint.h>
#include <string.h>
#include "bench.h"
#include "adpcm_fp.h"
#include "bench_vectors.h"

#define PKT 120
#define PASSES 2            /* pass 0 warms caches / branch state; stats from the last pass */
#define MAX_DUMP 3

/* predictor update timing: bench_wrap.c (runs from RAM with the codec) */
extern volatile uint32_t upd_pkt_cyc;
extern volatile uint32_t upd_pkt_n;
extern uint32_t upd_last_cyc[4];

/* ---- stats ---- */
typedef struct {
    uint32_t n;
    uint64_t sum;
    uint32_t max;
    int32_t max_at;
} stat_t;

static void st_add(stat_t *s, uint32_t v, int at)
{
    s->n++;
    s->sum += v;
    if (v > s->max) {
        s->max = v;
        s->max_at = at;
    }
}

static void st_print(int bits, const char *op, const char *seg, const stat_t *s)
{
    uint32_t avg = s->n ? (uint32_t)((s->sum + s->n / 2) / s->n) : 0;
    bp_print("BENCH,res,bits=%d,op=%s,seg=%s,n=%u,avg=%u,max=%u,max_at=%d\n",
             bits, op, seg, (unsigned)s->n, (unsigned)avg, (unsigned)s->max, (int)s->max_at);
}

/* ---- CRC32 (zlib polynomial, same as Python zlib.crc32) ---- */
static uint32_t crc32_buf(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xffffffffu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

static uint32_t crc_samples(const int32_t *x)
{
    uint8_t b[PKT * 4];
    for (int i = 0; i < PKT; i++) {
        uint32_t v = (uint32_t)x[i];
        b[4 * i] = v & 0xff;
        b[4 * i + 1] = (v >> 8) & 0xff;
        b[4 * i + 2] = (v >> 16) & 0xff;
        b[4 * i + 3] = (v >> 24) & 0xff;
    }
    return crc32_buf(b, sizeof(b));
}

static int seg_of(int k)
{
    int s = 0;
    for (int i = 0; i < BV_NSEG; i++) {
        if (k >= bv_seg_start[i]) {
            s = i;
        }
    }
    return s;
}

static uint32_t overhead;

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

static int32_t inq[PKT];
static int32_t dec_out[PKT];
static uint8_t enc_out[80];

static int run_bits(int bits)
{
    const int nb = bits == 4 ? BV_BYTES4 : BV_BYTES5;
    const uint8_t *exp_bits = bits == 4 ? bv_bits4 : bv_bits5;
    const uint32_t *exp_crc = bits == 4 ? bv_crc4 : bv_crc5;
    stat_t enc, enc_noupd, dec, dec_noupd, upd_e, upd_d, enc_upd_pkt, enc_plain_pkt, dec_upd_pkt;
    stat_t seg_enc[BV_NSEG], seg_dec[BV_NSEG];
    uint32_t cold_enc = 0, cold_dec = 0;
    int bad_bytes = 0, bad_pkts = 0, first_pkt = -1, first_byte = -1, got_b = 0, exp_b = 0, len_bad = 0;
    int dbad_pkts = 0, dfirst = -1, ndump = 0;
    int dump_at[MAX_DUMP];
    static int32_t dump[MAX_DUMP][PKT];

    for (int pass = 0; pass < PASSES; pass++) {
        const int last = pass == PASSES - 1;
        memset(&enc, 0, sizeof(enc));
        enc_noupd = dec = dec_noupd = upd_e = upd_d = enc_upd_pkt = enc_plain_pkt = dec_upd_pkt = enc;
        memset(seg_enc, 0, sizeof(seg_enc));
        memset(seg_dec, 0, sizeof(seg_dec));

        /* encoder */
        void *h = wg_new(bits, 1);
        if (!h) {
            bp_print("BENCH,error,bits=%d,what=wg_new_enc\n", bits);
            return 1;
        }
        for (int k = 0; k < BV_NPKT; k++) {
            for (int i = 0; i < PKT; i++) {
                inq[i] = (int32_t)((uint32_t)(uint16_t)bv_input[k * PKT + i] << 16);
            }
            unsigned key = bp_irq_off();
            upd_pkt_cyc = 0;
            upd_pkt_n = 0;
            uint32_t t0 = bp_cycles();
            int w = wg_enc_packet(h, inq, enc_out);
            uint32_t t1 = bp_cycles();
            bp_irq_on(key);
            uint32_t c = t1 - t0 - overhead;
            if (pass == 0 && k == 0) {
                cold_enc = c;
            }
            if (!last) {
                continue;
            }
            st_add(&enc, c, k);
            st_add(&enc_noupd, c - upd_pkt_cyc, k);
            st_add(&seg_enc[seg_of(k)], c, k);
            st_add(upd_pkt_n ? &enc_upd_pkt : &enc_plain_pkt, c, k);
            for (uint32_t u = 0; u < upd_pkt_n && u < 4; u++) {
                st_add(&upd_e, upd_last_cyc[u], k);
            }
            if (w != nb) {
                len_bad++;
            }
            const uint8_t *e = exp_bits + (uint32_t)k * nb;
            int pbad = 0;
            for (int i = 0; i < nb; i++) {
                if (enc_out[i] != e[i]) {
                    bad_bytes++;
                    pbad = 1;
                    if (first_pkt < 0) {
                        first_pkt = k;
                        first_byte = i;
                        got_b = enc_out[i];
                        exp_b = e[i];
                    }
                }
            }
            bad_pkts += pbad;
        }
        wg_free(h);

        /* decoder, fed with the PC bitstream */
        h = wg_new(bits, 1);
        if (!h) {
            bp_print("BENCH,error,bits=%d,what=wg_new_dec\n", bits);
            return 1;
        }
        for (int k = 0; k < BV_NPKT; k++) {
            unsigned key = bp_irq_off();
            upd_pkt_cyc = 0;
            upd_pkt_n = 0;
            uint32_t t0 = bp_cycles();
            wg_dec_packet(h, exp_bits + (uint32_t)k * nb, dec_out);
            uint32_t t1 = bp_cycles();
            bp_irq_on(key);
            uint32_t c = t1 - t0 - overhead;
            if (pass == 0 && k == 0) {
                cold_dec = c;
            }
            if (!last) {
                continue;
            }
            st_add(&dec, c, k);
            st_add(&dec_noupd, c - upd_pkt_cyc, k);
            st_add(&seg_dec[seg_of(k)], c, k);
            if (upd_pkt_n) {
                st_add(&dec_upd_pkt, c, k);
            }
            for (uint32_t u = 0; u < upd_pkt_n && u < 4; u++) {
                st_add(&upd_d, upd_last_cyc[u], k);
            }
            if (crc_samples(dec_out) != exp_crc[k]) {
                dbad_pkts++;
                if (dfirst < 0) {
                    dfirst = k;
                }
                if (ndump < MAX_DUMP) {
                    dump_at[ndump] = k;
                    memcpy(dump[ndump], dec_out, sizeof(dec_out));
                    ndump++;
                }
            }
        }
        wg_free(h);
    }

    st_print(bits, "enc", "all", &enc);
    st_print(bits, "enc_noupd", "all", &enc_noupd);
    st_print(bits, "enc_pkt_with_upd", "all", &enc_upd_pkt);
    st_print(bits, "enc_pkt_without_upd", "all", &enc_plain_pkt);
    st_print(bits, "upd_enc", "all", &upd_e);
    st_print(bits, "dec", "all", &dec);
    st_print(bits, "dec_noupd", "all", &dec_noupd);
    st_print(bits, "dec_pkt_with_upd", "all", &dec_upd_pkt);
    st_print(bits, "upd_dec", "all", &upd_d);
    for (int s = 0; s < BV_NSEG; s++) {
        st_print(bits, "enc", bv_seg_name[s], &seg_enc[s]);
        st_print(bits, "dec", bv_seg_name[s], &seg_dec[s]);
    }
    bp_print("BENCH,cold,bits=%d,enc_first_pkt=%u,dec_first_pkt=%u\n", bits, (unsigned)cold_enc,
             (unsigned)cold_dec);
    bp_print("BENCH,cmp,bits=%d,kind=bitstream,pkts=%d,bytes=%d,bad_bytes=%d,bad_pkts=%d,len_bad=%d,"
             "first_pkt=%d,first_byte=%d,got=0x%02x,exp=0x%02x\n",
             bits, BV_NPKT, BV_NPKT * nb, bad_bytes, bad_pkts, len_bad, first_pkt, first_byte, got_b, exp_b);
    bp_print("BENCH,cmp,bits=%d,kind=decoded,pkts=%d,samples=%d,bad_pkts=%d,first_pkt=%d\n", bits, BV_NPKT,
             BV_NPKT * PKT, dbad_pkts, dfirst);
    for (int d = 0; d < ndump; d++) {
        bp_print("BENCH,dump,bits=%d,pkt=%d,data=", bits, dump_at[d]);
        for (int i = 0; i < PKT; i++) {
            bp_print("%08x", (unsigned)dump[d][i]);
        }
        bp_print("\n");
    }
    return bad_bytes + len_bad + dbad_pkts;
}

int bench_run(void)
{
    calib();
    bp_print("BENCH,info,codec_if_blob=%s,gen_id=%s,npkt=%d,pkt=%d,passes=%d,overhead=%u\n", BV_CODEC_BLOB,
             BV_GEN_ID, BV_NPKT, PKT, PASSES, (unsigned)overhead);
    for (int s = 0; s < BV_NSEG; s++) {
        bp_print("BENCH,seg,name=%s,first_pkt=%d\n", bv_seg_name[s], bv_seg_start[s]);
    }
    int bad = run_bits(4);
    bad += run_bits(5);
    bp_print("BENCH,done,status=%s,mismatches=%d\n", bad ? "FAIL" : "PASS", bad);
    return bad;
}
