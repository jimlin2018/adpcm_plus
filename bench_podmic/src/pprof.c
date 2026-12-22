/* Third copy of the library with ADP_PROF_MARK timestamps (public names renamed): cycles per stage. */
#include <stdint.h>
#include <cmsis_core.h>
uint32_t pp_t[32];
uint32_t pp_grid;   /* A -> LSF grid fallbacks */
uint32_t pp_rep;    /* A -> LSF bracket repairs (levels 2-3) */
#define ADP_PROF_MARK(k) (pp_t[(k)] = DWT->CYCCNT)
#define ADP_PROF_LSF_GRID() (pp_grid++)
#define ADP_PROF_LSF_REPAIR() (pp_rep++)
#define adp_enc_init adp_pp_enc_init
#define adp_enc_push adp_pp_enc_push
#define adp_enc_push_f32 adp_pp_enc_push_f32
#define adp_enc_finish adp_pp_enc_finish
#define adp_enc_reset adp_pp_enc_reset
#define adp_dec_init adp_pp_dec_init
#define adp_dec_reset adp_pp_dec_reset
#define adp_encode adp_pp_encode
#define adp_decode adp_pp_decode
#define adp_encode_f32 adp_pp_encode_f32
#define adp_decode_f32 adp_pp_decode_f32
#define adp_version adp_pp_version
#define adp_tables_version adp_pp_tables_version
#include "podmic_adpcm.c"   /* from ${L}/src (CMake include path; LIBDIR selects the tree) */
