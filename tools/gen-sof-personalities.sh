#!/bin/sh
# gen-sof-personalities.sh: the IOKitPersonalities block for IntelSOFAudio.kext,
# from the module's MODULE_PNP_INFO table (sof_pnp[] in sof_pci.c).
#
#   gen-sof-personalities.sh <sof_pci.c> <bundle-id> <IOClass>
#
# Prints a `<key>IOKitPersonalities</key><dict>...</dict>` block for
# ko2kext.sh -p: one IOPCIPrimaryMatch personality listing every vendor/device
# pair in the table as 0xDDDDVVVV, the form kextd matches PCI devices by.
set -eu

SRC=${1:?usage: gen-sof-personalities.sh <sof_pci.c> <bundle-id> <IOClass>}
BUNDLE_ID=${2:?missing bundle id}
IOCLASS=${3:?missing IOClass}

[ -f "$SRC" ] || { echo "gen-sof-personalities: no such file: $SRC" >&2; exit 1; }

# Entries look like { SOF_VENDOR_INTEL, 0x51c8, "..." }.
VENDOR=$(sed -n 's/^#define[[:space:]]*SOF_VENDOR_INTEL[[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p' "$SRC")
[ -n "$VENDOR" ] || VENDOR=$(grep -h 'define[[:space:]]*SOF_VENDOR_INTEL' "$(dirname "$SRC")"/*.h 2>/dev/null |
	sed -n 's/.*SOF_VENDOR_INTEL[[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p' | head -1)
[ -n "$VENDOR" ] || { echo "gen-sof-personalities: SOF_VENDOR_INTEL not found" >&2; exit 1; }

MATCH=$(awk '
	/sof_pnp\[\] *= *\{/ { in_tbl = 1; next }
	in_tbl && /^};/      { exit }
	in_tbl && /SOF_VENDOR_INTEL/ {
		if (match($0, /, *0x[0-9a-fA-F]+/)) {
			d = substr($0, RSTART, RLENGTH); sub(/^, */, "", d); print d
		}
	}
' "$SRC" | while read -r d; do
	printf '0x%04x%04x\n' "$((d))" "$((VENDOR))"
done | sort -u | tr '\n' ' ' | sed 's/ *$//')

[ -n "$MATCH" ] || { echo "gen-sof-personalities: no ids parsed from $SRC" >&2; exit 1; }
case " $MATCH " in
*" 0x51c88086 "*) ;;
*) echo "gen-sof-personalities: Alder Lake-P 0x51c88086 missing; table parse broke" >&2; exit 1 ;;
esac

cat <<PLIST
	<key>IOKitPersonalities</key>
	<dict>
		<key>${IOCLASS}</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>${BUNDLE_ID}</string>
			<key>IOClass</key>
			<string>${IOCLASS}</string>
			<key>IOProviderClass</key>
			<string>IOPCIDevice</string>
			<key>IOPCIPrimaryMatch</key>
			<string>${MATCH}</string>
			<key>IOProbeScore</key>
			<integer>10000</integer>
		</dict>
	</dict>
PLIST

N=$(printf '%s\n' $MATCH | wc -l | tr -d ' ')
echo "gen-sof-personalities: ${N} device id(s) from $(basename "$SRC"): ${MATCH}" >&2
