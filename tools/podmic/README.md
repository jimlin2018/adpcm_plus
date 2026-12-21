# tools/podmic: podmic_adpcm development scripts (local paths; outputs under out/, gitignored)

| script | what |
|---|---|
| v2_train_eval.py | frame format v2 (144 samples): train LSF (33 bit, extra-bit position by LSF MSE) + residual tables on the train split with the double reference (ADP_PKT=144 -> out/build/libfwd144.so), evaluate SNR / ViSQOL / 1 % loss / single-loss recovery on the 7 test clips |
| mklib.sh | host .so of deliver/podmic_adpcm_v2 for frame 120 and 144 |
| cmp_ref.py | C library vs double reference: output SNR, packet agreement, SNR vs input, decoder on reference packets with 2 % loss (ADP_PKT=120/144, arg: params json) |
| snr_delta.py | encoder SNR vs input, C library minus reference, 3 decimals (the +-0.1 dB rule) |
| run_dk.sh | host make check, target vectors (pv_data.c), build bench_podmic, flash the H20 DK (tools/bench_dk.py checks), RTT report (FRAME=144/120) |
| accept.py | acceptance rule of 2026-12-21: per clip, C library vs double reference, segmental SNR and fwSNRseg within +-0.1 dB, ViSQOL not below the reference by more than 0.005 (whole-clip SNR listed only); last line ACCEPT PASS/FAIL |
| accept_both.sh | accept.py for frame 144 and 120 of a saved lib pair (DIR/lib144.so, lib120.so) |
| rec_eval.py | single-loss recovery with more events (default 7 clips or a clip list), reference model, env ADP_PKT / FWD_INTERP |
| loss_seeds.py | 1 % loss ViSQOL of one clip over several loss seeds (reference model) |
