# tools/ci: podmic_adpcm compiler / bit-exactness checks

Local checks for a podmic_adpcm delivery folder (`podmic_adpcm_vX.Y.Z/` with `include/ src/ test/ vectors/`).
Nothing is uploaded: the containers run with `--network none` and read-only mounts.

| script | what it does |
|---|---|
| `hostcheck.sh DELIV WORK [REF]` | host: `make check`, ASan + UBSan (check-cc and the bit-compare), bit-compare with the host compilers |
| `ccheck.sh DELIV WORK [REF]` | in `adpcc:14` and `adpcc:15.2`: `make check-all` (gcc + clang, -O2/-O3/-Os) and the bit-compare per compiler / level |
| `hashrun.sh SRC WORK OUT [REF]` | the bit-compare: builds `hc.c` with the library (frame 144), encodes + decodes every input (decode also with frames 7, 44, 81, ... lost), prints `pkt <md5> dec <md5>` per compiler / level, PASS / FAIL against REF |
| `mkin.py FILELIST WORK` | makes the inputs: FILELIST lines `KEY PATH` (audio file) -> `WORK/in/KEY.f32` + `WORK/list.txt` (python3, numpy, soundfile) |
| `hc.c`, `hsum.py` | the bit-compare tool and its md5 summary (used by hashrun.sh) |

REF is a one-line file `pkt <md5> dec <md5>` from a trusted build of the same version and the same inputs
(e.g. the version's `hash_ref.txt`). Every script exits non-zero on any FAIL. `CFG` (e.g. `CFG="gcc:-O2 clang:-Os"`)
picks compilers / levels for hashrun.sh, `IMAGES` the images for ccheck.sh.

Example:

    python3 tools/ci/mkin.py my_files.txt /tmp/ciw        # local inputs, never committed
    tools/ci/hostcheck.sh path/to/podmic_adpcm_v0.9.2-rc1 /tmp/ciw /tmp/ciw/hash_ref.txt
    tools/ci/ccheck.sh    path/to/podmic_adpcm_v0.9.2-rc1 /tmp/ciw /tmp/ciw/hash_ref.txt

The work folder (inputs, outputs) and the images are local only: no wav / f32 / test output in the repo.

## Rebuilding the images

    cd tools/ci
    docker build -t adpcc:14   -f Dockerfile.14 .
    docker build -t adpcc:15.2 -f Dockerfile.15.2 .

Official `gcc:14` / `gcc:15.2` images plus Debian `clang` and `make`. The images used on 2026-12-23 had
gcc 14.4.0 / gcc 15.2.0 and clang 19.1.7 (base digests gcc:14 `sha256:5a07fd96b737...`, gcc:15.2
`sha256:3ae15afe768b...`); a rebuild later may get newer point releases. The output must stay bit-identical
with any of them.
