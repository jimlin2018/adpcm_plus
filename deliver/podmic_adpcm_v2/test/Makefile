# Host build of the test tool and the vector check (PC), for both frame lengths:
#   make check              frame 144 (format v2) and frame 120 (format v0)
#   make check FRAMES=144   one of them
# The library flags that matter for bit-exactness: -ffp-contract=off, no -ffast-math.
CC ?= gcc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -ffp-contract=off
SRC = ../src/podmic_adpcm.c ../src/podmic_adpcm_tables_144.c ../src/podmic_adpcm_tables_120.c adp_tool.c
HDR = ../include/podmic_adpcm.h ../src/podmic_adpcm_tables.h
V = ../vectors
FRAMES ?= 144 120
SIG = v1_speechlike v2_sweep v3_noise_overload v4_tones

all: adp_tool_144 adp_tool_120

adp_tool_%: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -DADP_FRAME_NS=$* -I../include -I../src $(SRC) -lm -o $@

check: $(addprefix adp_tool_,$(FRAMES))
	@for f in $(FRAMES); do for v in $(SIG); do \
	  if [ $$v = v1_speechlike ]; then L="$(V)/f$$f/v1_speechlike_loss.txt $(V)/f$$f/v1_speechlike_loss_dec.wav"; else L=; fi; \
	  ./adp_tool_$$f check $(V)/in/$$v.wav $(V)/f$$f/$$v.adp $(V)/f$$f/$${v}_dec.wav $$L || exit 1; done; done

# regenerate the expected outputs from the inputs (only when the library output changes on purpose),
# then the checksum list of all vector files
vectors: $(addprefix adp_tool_,$(FRAMES))
	for f in $(FRAMES); do mkdir -p $(V)/f$$f; for v in $(SIG); do \
	  ./adp_tool_$$f enc $(V)/in/$$v.wav $(V)/f$$f/$$v.adp && ./adp_tool_$$f dec $(V)/f$$f/$$v.adp $(V)/f$$f/$${v}_dec.wav || exit 1; done; \
	  ./adp_tool_$$f dec $(V)/f$$f/v1_speechlike.adp $(V)/f$$f/v1_speechlike_loss_dec.wav $(V)/f$$f/v1_speechlike_loss.txt || exit 1; done
	cd $(V) && sha256sum in/*.wav f*/*.adp f*/*.wav f*/*.txt > SHA256SUMS

# regenerate the inputs and the loss lists from the script (python3 + numpy)
signals:
	python3 gen_signals.py $(V)/in 144 && mkdir -p $(V)/f144 && mv $(V)/in/v1_speechlike_loss.txt $(V)/f144/
	python3 gen_signals.py $(V)/in 120 && mkdir -p $(V)/f120 && mv $(V)/in/v1_speechlike_loss.txt $(V)/f120/

# check the vector files against vectors/SHA256SUMS (e.g. after "make signals vectors")
sums:
	cd $(V) && sha256sum -c SHA256SUMS

clean:
	rm -f adp_tool_144 adp_tool_120
.PHONY: all check vectors signals sums clean
