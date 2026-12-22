#!/bin/sh
# tools/ios27/metal2/tests/device-selectors-test.sh: every selector in device-selectors.txt (what Metal's _MTLDevice base methods
# send to the device) has a method in NBDeviceMethods, in HotMetal2.mm or NativeBridgeMetalFrontend.mm. An unanswered one aborts
# the process that reaches it (24C69, Poster extensions: newIndirectArgumentBufferLayoutWithStructType:).
#   tools/ios27/metal2/tests/device-selectors-test.sh [DIR]   DIR: the metal2 directory to check (default: this test's)
set -e
D=$(cd "$(dirname "$0")" && pwd); M=${1:-$D/..}
L=$D/../device-selectors.txt
[ -s "$L" ] || { echo "FAIL: no $L"; exit 1; }
# the methods of NBDeviceMethods: the bodies of its @implementation blocks (the class and its categories)
defs=$(awk '/^@implementation NBDeviceMethods/{on=1; next} on && /^@end/{on=0} on && /^- *\(/' "$M/HotMetal2.mm" "$M/NativeBridgeMetalFrontend.mm")
[ -n "$defs" ] || { echo "FAIL: no NBDeviceMethods methods found in $M"; exit 1; }
n=0; bad=0
for sel in $(grep -v '^#' "$L" | awk 'NF{print $1}'); do
	n=$((n + 1))
	# a:b: -> ^- *\([^)]*\) *a: *\([^)]*\) *[A-Za-z_0-9]+ +b:
	re=$(printf '%s' "$sel" | awk -F: '{r="^- *\\([^)]*\\) *"; for(i=1;i<NF;i++){ if(i>1) r=r" *\\([^)]*\\) *[A-Za-z_0-9]+ +"; r=r $i ":" } print r}')
	printf '%s\n' "$defs" | grep -Eq "$re" || { echo "FAIL: NBDeviceMethods has no $sel (device-selectors.txt)"; bad=$((bad + 1)); }
done
[ "$n" -gt 0 ] || { echo "FAIL: device-selectors.txt lists nothing"; exit 1; }
[ "$bad" = 0 ] || exit 1
echo "device-selectors-test: all $n selectors that Metal's _MTLDevice base methods send the device are answered"
