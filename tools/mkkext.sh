#!/bin/sh
# mkkext.sh: wrap a built module in a .kext bundle for testing (E39).
#
#   mkkext.sh <kext-dir> <module.ko> <outdir> <kernel-abi-version> [firmware-dir]
#
# Reads <kext-dir>/kext.env and writes <outdir>/<KEXT_NAME>.kext with an
# Info.plist carrying the PCI personality (KEXT_PERSONALITIES, as an
# IOPCIPrimaryMatch list), the kernel ABI version OSKext checks, and the
# module file. A bundle like this loads with `kextload <bundle>` from any
# directory. A firmware directory, if given, is copied to
# Contents/Resources/firmware, where firmware(9) looks for a loaded kext's
# images (e.g. firmware-dir/intel/sof/sof-adl.ri). The shipped bundle is
# made by CI instead (ko2kext.sh, gen-sof-personalities.sh,
# stamp-kernel-abi.py; .github/workflows/build.yml).
set -eu

[ $# -eq 4 ] || [ $# -eq 5 ] || { echo "usage: mkkext.sh <kext-dir> <module.ko> <outdir> <kernel-abi-version> [firmware-dir]" >&2; exit 1; }
KDIR=$1; KO=$2; OUT=$3; ABI=$4; FWDIR=${5:-}
[ -z "$FWDIR" ] || [ -d "$FWDIR" ] || { echo "mkkext: no such directory: $FWDIR" >&2; exit 1; }

[ -f "$KDIR/kext.env" ] || { echo "mkkext: no $KDIR/kext.env" >&2; exit 1; }
[ -f "$KO" ] || { echo "mkkext: no such module: $KO" >&2; exit 1; }
# shellcheck disable=SC1091
. "$KDIR/kext.env"

BUNDLE="$OUT/$KEXT_NAME.kext"
if [ -e "$BUNDLE" ]; then
	echo "mkkext: $BUNDLE exists; move it away first" >&2
	exit 1
fi
mkdir -p "$BUNDLE/Contents/MacOS"
cp "$KO" "$BUNDLE/Contents/MacOS/$KEXT_NAME"
chmod 0555 "$BUNDLE/Contents/MacOS/$KEXT_NAME"
MOD=$(basename "$KO" .ko)
if [ -n "$FWDIR" ]; then
	mkdir -p "$BUNDLE/Contents/Resources/firmware"
	cp -RL "$FWDIR/." "$BUNDLE/Contents/Resources/firmware/"
fi

{
	cat <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleExecutable</key>
	<string>$KEXT_NAME</string>
	<key>CFBundleIdentifier</key>
	<string>$KEXT_ID</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>$KEXT_NAME</string>
	<key>CFBundlePackageType</key>
	<string>KEXT</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleVersion</key>
	<string>1.0</string>
EOF
	if [ -n "$KEXT_PERSONALITIES" ]; then
		cat <<EOF
	<key>IOKitPersonalities</key>
	<dict>
		<key>$KEXT_NAME</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>$KEXT_ID</string>
			<key>IOClass</key>
			<string>$KEXT_NAME</string>
			<key>IOPCIPrimaryMatch</key>
			<string>$KEXT_PERSONALITIES</string>
			<key>IOProbeScore</key>
			<integer>10000</integer>
			<key>IOProviderClass</key>
			<string>IOPCIDevice</string>
		</dict>
	</dict>
EOF
	fi
	cat <<EOF
	<key>NBSDKernelABIVersion</key>
	<string>$ABI</string>
	<key>NBSDKernelBuildID</key>
	<string>$ABI</string>
	<key>NBSDModuleFile</key>
	<string>$MOD.ko</string>
	<key>NBSDModules</key>
	<array>
		<string>$MOD</string>
	</array>
	<key>OSBundleCompatibleVersion</key>
	<string>1.0</string>
</dict>
</plist>
EOF
} > "$BUNDLE/Contents/Info.plist"
echo "$BUNDLE"
