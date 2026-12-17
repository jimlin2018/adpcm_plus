/*
 * Predictor update timing (link-time wrap): codec_if.c calls
 * adpcm_update_predictor() inline at the 288-sample boundary; the link uses
 * -Wl,--wrap=adpcm_update_predictor so every call lands here, is timed, and
 * goes on to the real core function. Relocated to RAM with the codec.
 */
#include <stdint.h>
#include "bench.h"
#include "adpcm_fp.h"

fp_int __real_adpcm_update_predictor(adpcm_pr_t *pr, adpcm_st_t *st, adpcm_mem_t *mem);

volatile uint32_t upd_pkt_cyc;   /* update cycles inside the current packet */
volatile uint32_t upd_pkt_n;
uint32_t upd_last_cyc[4];

fp_int __wrap_adpcm_update_predictor(adpcm_pr_t *pr, adpcm_st_t *st, adpcm_mem_t *mem)
{
    uint32_t t0 = bp_cycles();
    fp_int r = __real_adpcm_update_predictor(pr, st, mem);
    uint32_t d = bp_cycles() - t0;
    if (upd_pkt_n < 4) {
        upd_last_cyc[upd_pkt_n] = d;
    }
    upd_pkt_cyc += d;
    upd_pkt_n++;
    return r;
}

