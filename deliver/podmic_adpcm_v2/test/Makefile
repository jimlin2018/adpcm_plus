# Host build of the test tool and the vector check (PC), for both frame lengths:
#   make check              check-cc, then check-all
#   make check-cc           $(CC) $(CFLAGS): frame 144 (format v2) and frame 120 (format v0)
#   make check FRAMES=144   one of them
#   make check-all          the vector check with every compiler / optimisation level in CHECK_CFG that is
#                           installed (gcc -O2/-O3/-Os, clang -O2/-O3/-Os by default); a missing compiler
#                           is reported as SKIP, a mismatch fails. E.g. CHECK_CFG="gcc-15:-O2 clang:-Os"
# The library flags that matter for bit-exactness: -ffp-contract=off, no -ffast-math.
# The output must be bit-identical with every compiler and level (no per-compiler flags are needed).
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

check: check-cc check-all

check-cc: $(addprefix adp_tool_,$(FRAMES))
	@for f in $(FRAMES); do for v in $(SIG); do \
	  if [ $$v = v1_speechlike ]; then L="$(V)/f$$f/v1_speechlike_loss.txt $(V)/f$$f/v1_speechlike_loss_dec.wav"; else L=; fi; \
	  ./adp_tool_$$f check $(V)/in/$$v.wav $(V)/f$$f/$$v.adp $(V)/f$$f/$${v}_dec.wav $$L || exit 1; done; done

CHECK_CFG ?= gcc:-O2 gcc:-O3 gcc:-Os clang:-O2 clang:-O3 clang:-Os
WFLAGS = -std=c11 -Wall -Wextra -ffp-contract=off
check-all:
	@ok=0; skip=0; for c in $(CHECK_CFG); do cc=$${c%%:*}; o=$${c#*:}; \
	  if ! command -v $$cc >/dev/null 2>&1; then echo "== $$cc $$o: SKIP (not installed)"; skip=$$((skip+1)); continue; fi; \
	  d=build_$$cc$$o; mkdir -p $$d; echo "== $$cc $$o ($$($$cc --version | head -1))"; \
	  for f in $(FRAMES); do $$cc $$o $(WFLAGS) -DADP_FRAME_NS=$$f -I../include -I../src $(SRC) -lm -o $$d/adp_tool_$$f || exit 1; done; \
	  for f in $(FRAMES); do for v in $(SIG); do \
	    if [ $$v = v1_speechlike ]; then L="$(V)/f$$f/v1_speechlike_loss.txt $(V)/f$$f/v1_speechlike_loss_dec.wav"; else L=; fi; \
	    $$d/adp_tool_$$f check $(V)/in/$$v.wav $(V)/f$$f/$$v.adp $(V)/f$$f/$${v}_dec.wav $$L > $$d/log_$${f}_$${v}.txt \
	      || { cat $$d/log_$${f}_$${v}.txt; echo "== $$cc $$o: FAIL (f$$f $$v)"; exit 1; }; done; done; \
	  echo "== $$cc $$o: PASS"; ok=$$((ok+1)); done; \
	echo "check-all: $$ok PASS, $$skip SKIP, 0 FAIL"; [ $$ok -gt 0 ]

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
	rm -rf build_*
.PHONY: all check check-cc check-all vectors signals sums clean
