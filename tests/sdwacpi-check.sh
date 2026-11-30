#!/bin/sh
# Replays a saved sdwacpi dump (sdwacpi -s DIR) and compares the text and
# JSON output with the expected files.  The first line of the text
# output and the JSON "source" field name the dump location and are
# ignored.
#
#   sh tests/sdwacpi-check.sh ./sdwacpi tests/data/xps9320/acpi DUMPDIR
#
# The raw ACPI tables are not in the repository; DUMPDIR is a directory
# written by "sdwacpi -s" on the machine (for the XPS 13 9320 see
# tests/data/xps9320/acpi/README.md).

set -eu

prog=$1
expected=$2
dump=${3:-}

if [ -z "$dump" ]; then
	echo "usage: $0 sdwacpi expected-dir dump-dir" >&2
	exit 2
fi

tmp=$(mktemp -d /tmp/sdwacpi-check.XXXXXX)
status=0

"$prog" -D "$dump" | sed 1d > "$tmp/got.txt"
sed 1d "$expected/sdwacpi.txt" > "$tmp/want.txt"
if ! diff -u "$tmp/want.txt" "$tmp/got.txt"; then
	echo "FAIL: text output differs" >&2
	status=1
fi

"$prog" -D "$dump" -j | grep -v '"source"' > "$tmp/got.json"
grep -v '"source"' "$expected/sdwacpi.json" > "$tmp/want.json"
if ! diff -u "$tmp/want.json" "$tmp/got.json"; then
	echo "FAIL: JSON output differs" >&2
	status=1
fi

for f in got.txt want.txt got.json want.json; do
	rm -f "$tmp/$f"
done
rmdir "$tmp"

[ $status -eq 0 ] && echo "ok: sdwacpi output matches $expected"
exit $status
