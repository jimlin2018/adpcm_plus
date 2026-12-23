/* frc DIR K...: like hc.c, but every frame with the forced seed (all repair levels fail -> grid), plus the normal run;
   prints md5-able packet stream to stdout */
#include <stdio.h>
#include <stdlib.h>
#include "podmic_adpcm.h"
int main(int argc, char **argv)
{
	static adp_enc_t e;
	for (int a = 2; a < argc; a++) {
		char p[512]; snprintf(p, sizeof p, "%s/in/%s.f32", argv[1], argv[a]);
		FILE *f = fopen(p, "rb"); if (!f) return 1; fseek(f, 0, SEEK_END); long n = ftell(f) / 4 / ADP_FRAME_NS; fseek(f, 0, SEEK_SET);
		float *x = malloc(n * ADP_FRAME_NS * 4); uint8_t pk[ADP_PKT_BYTES];
		if (fread(x, 4, n * ADP_FRAME_NS, f) != (size_t)(n * ADP_FRAME_NS)) return 1; fclose(f);
		adp_enc_init(&e);
		for (long i = 0; i < n; i++) {
			for (int j = 0; j < ADP_ORDER; j++) e.lsfx[j] = 0.999f - 1e-4f * (float)j;
			adp_encode_f32(&e, x + i * ADP_FRAME_NS, pk); fwrite(pk, 1, ADP_PKT_BYTES, stdout);
		}
		free(x);
	}
	return 0;
}
