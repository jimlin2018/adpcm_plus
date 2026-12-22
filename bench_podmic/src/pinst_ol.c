/* Second copy of the library built with the AbS scale-factor search (ADP_SF_SEARCH 1), public names renamed. */
#define ADP_SF_SEARCH 1
#define adp_enc_init adp_ol_enc_init
#define adp_enc_reset adp_ol_enc_reset
#define adp_dec_init adp_ol_dec_init
#define adp_dec_reset adp_ol_dec_reset
#define adp_encode adp_ol_encode
#define adp_decode adp_ol_decode
#define adp_encode_f32 adp_ol_encode_f32
#define adp_decode_f32 adp_ol_decode_f32
#define adp_version adp_ol_version
#define adp_tables_version adp_ol_tables_version
#define adp_enc_push adp_ol_enc_push
#define adp_enc_push_f32 adp_ol_enc_push_f32
#define adp_enc_finish adp_ol_enc_finish
#include "podmic_adpcm.c"   /* from ${L}/src (CMake include path; LIBDIR selects the tree) */
