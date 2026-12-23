/* hc DIR K...: DIR/in/K.f32 (float32 mono) -> DIR/out/K.pkt (packets), K.dec (decoded), K.decl (decoded with
   frames 7, 44, 81, ... lost). Built with the library sources by hashrun.sh; DIR/out must exist. */
#include <stdio.h>
#include <stdlib.h>
#include "podmic_adpcm.h"
int main(int argc, char **argv)
{
	static adp_enc_t e; static adp_dec_t d;
	for (int a = 2; a < argc; a++) {
		char p[512]; snprintf(p, sizeof p, "%s/in/%s.f32", argv[1], argv[a]);
		FILE *f = fopen(p, "rb"); if (!f) { perror(p); return 1; } fseek(f, 0, SEEK_END); long n = ftell(f) / 4 / ADP_FRAME_NS; fseek(f, 0, SEEK_SET);
		float *x = malloc(n * ADP_FRAME_NS * 4); uint8_t *pk = calloc(n, ADP_PKT_BYTES); float *y = malloc(n * ADP_FRAME_NS * 4);
		if (fread(x, 4, n * ADP_FRAME_NS, f) != (size_t)(n * ADP_FRAME_NS)) return 1; fclose(f);
		adp_enc_init(&e);
		for (long i = 0; i < n; i++) adp_encode_f32(&e, x + i * ADP_FRAME_NS, pk + i * ADP_PKT_BYTES);
		snprintf(p, sizeof p, "%s/out/%s.pkt", argv[1], argv[a]); f = fopen(p, "wb"); fwrite(pk, ADP_PKT_BYTES, n, f); fclose(f);
		for (int l = 0; l < 2; l++) {
			adp_dec_init(&d);
			for (long i = 0; i < n; i++) adp_decode_f32(&d, (l && i >= 7 && (i - 7) % 37 == 0) ? NULL : pk + i * ADP_PKT_BYTES, y + i * ADP_FRAME_NS);
			snprintf(p, sizeof p, "%s/out/%s.%s", argv[1], argv[a], l ? "decl" : "dec"); f = fopen(p, "wb"); fwrite(y, 4, n * ADP_FRAME_NS, f); fclose(f);
		}
		free(x); free(pk); free(y);
	}
	return 0;
}
