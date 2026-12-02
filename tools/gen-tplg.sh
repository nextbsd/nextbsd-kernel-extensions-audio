#!/bin/sh
# gen-tplg.sh: regenerate the static topology tables of IntelSOFAudio (E39 T6)
# from the pinned sof-bin release.
#
#   gen-tplg.sh <sof-tplg-dir> <dir with tplgtool2.py>
#
# <sof-tplg-dir> is sof-tplg-v2.2.6 from sof-bin v2.2.6; tplgtool2.py is
# thesofproject/sof-test tools/tplgtool2.py (commit 8930ea6, needs python3
# with construct). The output is committed and reviewed.
set -eu

[ $# -eq 2 ] || { echo "usage: gen-tplg.sh <sof-tplg-dir> <tplgtool-dir>" >&2; exit 1; }
T=$1; TOOL=$2
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/../IntelSOFAudio/src
PY=${PYTHON:-python3}

# The XPS 13 9320: RT1316 amplifiers on links 1 and 2, RT714 DMIC on link 0.
# PCM 2 is the speaker, PCM 4 the microphone; the HDMI PCMs are T17's.
"$PY" "$HERE/tplg2c.py" --tplgtool "$TOOL" --name adl_rt1316_l12_rt714_l0 \
	--short sdw --pcm 2,4 --source "sof-bin v2.2.6" \
	"$T/sof-adl-rt1316-l12-rt714-l0.tplg" -o "$SRC/sof_tplg_adl_sdw.c"

# The T7 test fixture: PCM 2 through SSP2 in internal loopback. On the
# XPS 13 9320 only SSP2 clocks; SSP0 and SSP1 accept their configuration
# but never drain their FIFOs.
"$PY" "$HERE/tplg2c.py" --tplgtool "$TOOL" --name adl_nocodec \
	--short nocodec --pcm 2 --source "sof-bin v2.2.6" \
	"$T/sof-adl-nocodec.tplg" -o "$SRC/sof_tplg_adl_nocodec.c"
