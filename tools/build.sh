#!/bin/bash
# ADPCM build (host, offline). Outputs go to out/build/ (gitignored):
#   libwgo2adpcm.so   WGO2 ADPCM core (third_party/adpcm_core/, confidential, see README) + codec/codec_if.c
#   lc3_ref           liblc3 reference codec, LTPF as the encoder decides
#   lc3_ref_noltpf    same, encoder disables LTPF every frame
# The .so contains the confidential core: never copy it into a tracked path.
set -e
cd "$(dirname "$0")/.."
TP=third_party/adpcm_core
B=out/build
mkdir -p "$B"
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
