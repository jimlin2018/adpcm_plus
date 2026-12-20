# Host build of the test tool and the vector check (PC). The library flags that matter for
# bit-exactness: -ffp-contract=off, no -ffast-math.
CC ?= gcc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -ffp-contract=off
SRC = ../src/podmic_adpcm.c ../src/podmic_adpcm_tables.c adp_tool.c
V = ../vectors

adp_tool: $(SRC) ../include/podmic_adpcm.h ../src/podmic_adpcm_tables.h
	$(CC) $(CFLAGS) -I../include -I../src $(SRC) -lm -o $@

check: adp_tool
	./adp_tool check $(V)/v1_speechlike.wav $(V)/v1_speechlike.adp $(V)/v1_speechlike_dec.wav $(V)/v1_speechlike_loss.txt $(V)/v1_speechlike_loss_dec.wav
	./adp_tool check $(V)/v2_sweep.wav $(V)/v2_sweep.adp $(V)/v2_sweep_dec.wav
	./adp_tool check $(V)/v3_noise_overload.wav $(V)/v3_noise_overload.adp $(V)/v3_noise_overload_dec.wav
	./adp_tool check $(V)/v4_tones.wav $(V)/v4_tones.adp $(V)/v4_tones_dec.wav

clean:
	rm -f adp_tool
.PHONY: check clean
