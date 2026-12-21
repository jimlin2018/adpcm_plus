#!/bin/bash
# ADPCM build (host, offline). Outputs go to out/build/ (gitignored):
#   libwgo2adpcm.so   WGO2 ADPCM core (third_party/adpcm_core/, confidential, see README) + codec/codec_if.c
#   lc3_ref           liblc3 reference codec, LTPF as the encoder decides
#   lc3_ref_noltpf    same, encoder disables LTPF every frame
#   libref.so         our own float reference ADPCM (codec_ref/, no third-party code), built first
# The .so contains the confidential core: never copy it into a tracked path.
set -e
cd "$(dirname "$0")/.."
TP=third_party/adpcm_core
B=out/build
mkdir -p "$B"
nice -n 19 gcc -O2 -fPIC -shared -std=gnu99 -Wall -ffp-contract=off -o $B/libref.so codec_ref/ref_core.c -lm
nice -n 19 gcc -O2 -fPIC -shared -std=gnu99 -Wall -ffp-contract=off -o $B/libfwd.so codec_ref/fwd_core.c -lm
nice -n 19 gcc -O2 -fPIC -shared -std=gnu99 -Wall -ffp-contract=off -DPKT=144 -DFLAG_BITS=0 -o $B/libfwd144.so codec_ref/fwd_core.c -lm
echo "built $B/libref.so $B/libfwd.so $B/libfwd144.so"
[ -f third_party/liblc3/src/lc3.c ] || { echo "missing third_party/liblc3 (see README)"; exit 2; }
for f in adpcm_fp.c il_fpmath_C_rode.c il_fft_dsp_fp.c; do
    [ -f "$TP/$f" ] || { echo "missing $TP/$f (copy lib/Rode_Adpcm from dsp_wgo2 @ 3fbbd51, see README)"; exit 2; }
done
git check-ignore -q "$TP/adpcm_fp.c" || { echo "$TP is not gitignored, refusing to build"; exit 2; }
CF="-O2 -fPIC -std=gnu99 -w -DTARGET_DSP=0"
nice -n 19 gcc $CF -shared -I$TP -o $B/libwgo2adpcm.so \
    codec/codec_if.c $TP/adpcm_fp.c $TP/il_fpmath_C_rode.c $TP/il_fft_dsp_fp.c -lm
# liblc3: patched copy of lc3.c in the build dir for the LTPF-off variant
L=third_party/liblc3
mkdir -p $B/lc3src
cp $L/src/*.c $L/src/*.h $B/lc3src/ 2>/dev/null || cp $L/src/*.c $B/lc3src/
sed -i 's|^\(\s*\)if (nn_flag)$|#ifdef NO_LTPF\n\1lc3_ltpf_disable(\&side->ltpf);\n#endif\n\1if (nn_flag)|' $B/lc3src/lc3.c
grep -q "ifdef NO_LTPF" $B/lc3src/lc3.c || { echo "LTPF patch did not apply"; exit 2; }
LF="-O2 -std=gnu11 -w -DLC3_PLUS_HR=1 -I$L/include -I$L/src"
nice -n 19 gcc $LF -o $B/lc3_ref codec/lc3_ref.c $B/lc3src/*.c -lm
nice -n 19 gcc $LF -DNO_LTPF -o $B/lc3_ref_noltpf codec/lc3_ref.c $B/lc3src/*.c -lm
echo "built $B/libwgo2adpcm.so $B/lc3_ref $B/lc3_ref_noltpf"
# diagnostic variant "hr2": 2 extra bits of predictor coefficient headroom (core FIR_FILT_SHIFT 2 -> 4).
# The modified core copy stays in out/build/core_hr2/ (gitignored, local only).
mkdir -p $B/core_hr2
cp $TP/*.c $TP/*.h $B/core_hr2/
sed -i 's|^#define FIR_FILT_SHIFT      (2)|#define FIR_FILT_SHIFT      (4)|' $B/core_hr2/adpcm_fp.c
grep -q "^#define FIR_FILT_SHIFT      (4)" $B/core_hr2/adpcm_fp.c || { echo "hr2 patch did not apply"; exit 2; }
nice -n 19 gcc $CF -shared -DWG_FIR_FILT_SHIFT=4 -I$B/core_hr2 -o $B/libwgo2adpcm_hr2.so \
    codec/codec_if.c $B/core_hr2/adpcm_fp.c $B/core_hr2/il_fpmath_C_rode.c $B/core_hr2/il_fft_dsp_fp.c -lm
echo "built $B/libwgo2adpcm_hr2.so"
# compute profile driver (callgrind), not inlined so the profile splits per function
nice -n 19 gcc -O2 -fno-inline -std=gnu99 -w -DTARGET_DSP=0 -g -I$TP -o $B/bench_main codec/bench_main.c \
    $TP/adpcm_fp.c $TP/il_fpmath_C_rode.c $TP/il_fft_dsp_fp.c -lm
nice -n 19 gcc -O2 -std=gnu99 -w -DTARGET_DSP=0 -g -I$TP -o $B/bench_main_inl codec/bench_main.c \
    $TP/adpcm_fp.c $TP/il_fpmath_C_rode.c $TP/il_fft_dsp_fp.c -lm
echo "built $B/bench_main $B/bench_main_inl"
