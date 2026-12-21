/*
 * PodMic Air ADPCM: host tool for the test vectors (PC; not for the target).
 *
 *   adp_tool enc   IN.wav OUT.adp                     encode (OUT.adp = packets, ADP_PKT_BYTES each (96 at frame 144, 81 at 120), back to back)
 *   adp_tool dec   IN.adp OUT.wav [LOSS.txt]          decode; LOSS.txt: one 0/1 per packet (1 = lost)
 *   adp_tool check IN.wav REF.adp REF_DEC.wav [LOSS.txt REF_LOSS_DEC.wav]
 *        encodes IN.wav and compares the packets with REF.adp byte for byte, decodes REF.adp and
 *        compares with REF_DEC.wav sample for sample (and the same with the loss pattern); prints the
 *        differences and the error in dB; exit code 0 only if everything is identical.
 * WAV: 16-bit PCM mono 48 kHz.
 *
 * Copyright (c) 2026 RODE. RODE proprietary.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "podmic_adpcm.h"

static int16_t *wav_read(const char *fn, long *n)
{
	FILE *f = fopen(fn, "rb");
	unsigned char h[12], ck[8];
	int16_t *x = NULL;
	int fmt_ok = 0;

	if (f == NULL || fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
		fprintf(stderr, "%s: not a WAV file\n", fn);
		exit(2);
	}
	while (fread(ck, 1, 8, f) == 8) {
		const unsigned long len = ck[4] | ck[5] << 8 | (unsigned long)ck[6] << 16 | (unsigned long)ck[7] << 24;

		if (!memcmp(ck, "fmt ", 4)) {
			unsigned char b[40];

			if (len < 16 || len > sizeof(b) || fread(b, 1, len, f) != len) {
				break;
			}
			const unsigned ch = b[2] | b[3] << 8, bits = b[14] | b[15] << 8;
			const unsigned long sr = b[4] | b[5] << 8 | (unsigned long)b[6] << 16 | (unsigned long)b[7] << 24;

			fmt_ok = (b[0] | b[1] << 8) == 1 && ch == 1 && bits == 16 && sr == ADP_SR_HZ;
		} else if (!memcmp(ck, "data", 4)) {
			if (!fmt_ok) {
				break;
			}
			*n = (long)(len / 2);
			x = malloc((size_t)len + 2);
			if (x == NULL || fread(x, 2, (size_t)*n, f) != (size_t)*n) {
				break;
			}
			fclose(f);
			return x;   /* little-endian host assumed */
		} else {
			fseek(f, (long)(len + (len & 1)), SEEK_CUR);
		}
	}
	fprintf(stderr, "%s: need 16-bit PCM mono %d Hz\n", fn, ADP_SR_HZ);
	exit(2);
}

static void put32(FILE *f, unsigned long v)
{
	fputc((int)(v & 255), f); fputc((int)(v >> 8 & 255), f); fputc((int)(v >> 16 & 255), f); fputc((int)(v >> 24 & 255), f);
}

static void wav_write(const char *fn, const int16_t *x, long n)
{
	FILE *f = fopen(fn, "wb");

	if (f == NULL) {
		perror(fn);
		exit(2);
	}
	fwrite("RIFF", 1, 4, f); put32(f, 36 + 2 * (unsigned long)n); fwrite("WAVEfmt ", 1, 8, f);
	put32(f, 16); put32(f, 1 | 1UL << 16); put32(f, ADP_SR_HZ); put32(f, 2 * ADP_SR_HZ); put32(f, 2 | 16UL << 16);
	fwrite("data", 1, 4, f); put32(f, 2 * (unsigned long)n);
	fwrite(x, 2, (size_t)n, f);
	fclose(f);
}

static uint8_t *file_read(const char *fn, long *len)
{
	FILE *f = fopen(fn, "rb");
	uint8_t *b;

	if (f == NULL) {
		perror(fn);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	*len = ftell(f);
	fseek(f, 0, SEEK_SET);
	b = malloc((size_t)*len + 1);
	if (b == NULL || fread(b, 1, (size_t)*len, f) != (size_t)*len) {
		exit(2);
	}
	fclose(f);
	return b;
}

static char *loss_read(const char *fn, long npk)
{
	long len, k = 0;
	uint8_t *t = file_read(fn, &len);
	char *l = calloc((size_t)npk + 1, 1);

	for (long i = 0; i < len && k < npk; i++) {
		if (t[i] == '0' || t[i] == '1') {
			l[k++] = (char)(t[i] == '1');
		}
	}
	free(t);
	return l;
}

/* packets of x (n samples; the last packet zero padded) */
static uint8_t *encode_all(const int16_t *x, long n, long *npk)
{
	adp_enc_t e;
	int16_t fr[ADP_FRAME_NS];

	*npk = (n + ADP_FRAME_NS - 1) / ADP_FRAME_NS;
	uint8_t *p = malloc((size_t)*npk * ADP_PKT_BYTES);

	adp_enc_init(&e);
	for (long k = 0; k < *npk; k++) {
		for (int i = 0; i < ADP_FRAME_NS; i++) {
			const long j = k * ADP_FRAME_NS + i;

			fr[i] = j < n ? x[j] : 0;
		}
		adp_encode(&e, fr, p + k * ADP_PKT_BYTES);
	}
	return p;
}

/* the same through adp_enc_push / adp_enc_finish, chunk sizes 1, 3, 7, 16, 48, 5, 64, 2, 13 (cycled,
 * chunks cross frame ends) */
static uint8_t *encode_push_all(const int16_t *x, long n, long npk)
{
	static const int ch[] = { 1, 3, 7, 16, 48, 5, 64, 2, 13 };
	adp_enc_t e;
	uint8_t *p = malloc((size_t)npk * ADP_PKT_BYTES);
	int16_t *xx = calloc((size_t)npk * ADP_FRAME_NS, 2);
	long pos = 0, k = 0;
	int c = 0;

	memcpy(xx, x, (size_t)n * 2);
	adp_enc_init(&e);
	while (k < npk) {
		long want = ch[c++ % 9];

		while (want > 0 && k < npk) {
			const int got = adp_enc_push(&e, xx + pos, (int)want);

			pos += got;
			want -= got;
			if (pos == (k + 1) * ADP_FRAME_NS) {
				if (adp_enc_finish(&e, p + k * ADP_PKT_BYTES) != 0) {
					printf("adp_enc_finish failed at packet %ld\n", k);
				}
				k++;
			}
		}
	}
	free(xx);
	return p;
}

static int16_t *decode_all(const uint8_t *p, long npk, const char *loss)
{
	adp_dec_t d;
	int16_t *y = malloc((size_t)npk * ADP_FRAME_NS * 2);

	adp_dec_init(&d);
	for (long k = 0; k < npk; k++) {
		adp_decode(&d, (loss != NULL && loss[k]) ? NULL : p + k * ADP_PKT_BYTES, y + k * ADP_FRAME_NS);
	}
	return y;
}

static int cmp_pcm(const char *what, const int16_t *y, long ny, const char *reffn)
{
	long nr;
	int16_t *r = wav_read(reffn, &nr);
	const long n = ny < nr ? ny : nr;
	long diff = 0;
	double es = 0, rs = 0;

	for (long i = 0; i < n; i++) {
		const double d = (double)y[i] - r[i];

		diff += y[i] != r[i];
		es += d * d;
		rs += (double)r[i] * r[i];
	}
	printf("%-24s %ld / %ld samples differ, error %s%.1f dB re signal%s\n", what, diff, n,
	       es == 0 ? "-inf (" : "", es == 0 ? 0.0 : 10 * log10(es / (rs + 1e-30)), es == 0 ? ", identical)" : "");
	free(r);
	return diff != 0 || ny != nr;
}

int main(int argc, char **argv)
{
	long n, npk, len;

	if (argc >= 4 && !strcmp(argv[1], "enc")) {
		int16_t *x = wav_read(argv[2], &n);
		uint8_t *p = encode_all(x, n, &npk);
		FILE *f = fopen(argv[3], "wb");

		fwrite(p, ADP_PKT_BYTES, (size_t)npk, f);
		fclose(f);
		printf("%s: %ld packets\n", adp_version(), npk);
		free(p);
		free(x);
		return 0;
	}
	if (argc >= 4 && !strcmp(argv[1], "dec")) {
		uint8_t *p = file_read(argv[2], &len);

		npk = len / ADP_PKT_BYTES;
		char *loss = argc >= 5 ? loss_read(argv[4], npk) : NULL;
		int16_t *y = decode_all(p, npk, loss);

		wav_write(argv[3], y, npk * ADP_FRAME_NS);
		printf("%s: %ld packets\n", adp_version(), npk);
		free(y);
		free(loss);
		free(p);
		return 0;
	}
	if (argc >= 5 && !strcmp(argv[1], "check")) {
		int bad = 0;
		int16_t *x = wav_read(argv[2], &n);
		uint8_t *p = encode_all(x, n, &npk);
		uint8_t *r = file_read(argv[3], &len);
		long pd = 0;

		printf("%s, %s\n", adp_version(), argv[2]);
		if (len != npk * ADP_PKT_BYTES) {
			printf("encoder: %ld packets, reference has %ld bytes\n", npk, len);
			bad = 1;
		} else {
			for (long k = 0; k < npk; k++) {
				pd += memcmp(p + k * ADP_PKT_BYTES, r + k * ADP_PKT_BYTES, ADP_PKT_BYTES) != 0;
			}
			printf("%-24s %ld / %ld packets differ\n", "encoder packets", pd, npk);
			bad |= pd != 0;
			uint8_t *pp = encode_push_all(x, n, npk);

			pd = 0;
			for (long k = 0; k < npk; k++) {
				pd += memcmp(pp + k * ADP_PKT_BYTES, r + k * ADP_PKT_BYTES, ADP_PKT_BYTES) != 0;
			}
			printf("%-24s %ld / %ld packets differ\n", "encoder push (chunks)", pd, npk);
			bad |= pd != 0;
			free(pp);
		}
		const long rp = len / ADP_PKT_BYTES;
		int16_t *y = decode_all(r, rp, NULL);

		bad |= cmp_pcm("decoder (no loss)", y, rp * ADP_FRAME_NS, argv[4]);
		if (argc >= 7) {
			char *loss = loss_read(argv[5], rp);
			int16_t *yl = decode_all(r, rp, loss);

			bad |= cmp_pcm("decoder (loss pattern)", yl, rp * ADP_FRAME_NS, argv[6]);
			free(yl);
			free(loss);
		}
		printf("%s\n", bad ? "FAIL" : "PASS");
		free(y);
		free(r);
		free(p);
		free(x);
		return bad;
	}
	fprintf(stderr, "usage: see the top of adp_tool.c\n");
	return 2;
}
