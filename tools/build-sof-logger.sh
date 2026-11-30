#!/bin/sh
# build-sof-logger.sh — build thesofproject's sof-logger on NextBSD.
#
#   usage: build-sof-logger.sh <sof source tree> [output]
#
# The source tree is a thesofproject/sof checkout or release tarball of the
# firmware's version (v2.2.6 for sof-bin v2.2.6); tools/logger and its
# headers (src/include, smex) are BSD-3-Clause. Decode with the firmware's
# dictionary from sof-bin (sof-v2.2.6/sof-adl.ldc), from the devices sof(4)
# creates:
#
#   sof-logger -l sof-adl.ldc -v /dev/sof0/fw_version -i /dev/sof0/etrace
#   cat /dev/sof0/trace > trace.bin   (^C after a while)
#   sof-logger -l sof-adl.ldc -v /dev/sof0/fw_version -i trace.bin
#   cat /dev/sof0/trace | sof-logger -l sof-adl.ldc -v /dev/sof0/fw_version -t -p
#
# sof-logger's -t ignores -i and opens Linux's debugfs path, so the live DMA
# trace goes through stdin (-p).
set -eu
[ $# -ge 1 ] || { echo "usage: $0 <sof source tree> [output]" >&2; exit 64; }
src=$1
out=${2:-sof-logger}
[ -f "$src/tools/logger/logger.c" ] || { echo "$src: no tools/logger" >&2; exit 66; }
cc -O2 -Wall -I"$src/src/include" -I"$src" -o "$out" \
	"$src"/tools/logger/logger.c "$src"/tools/logger/convert.c \
	"$src"/tools/logger/filter.c "$src"/tools/logger/misc.c -lm
echo "$out"
