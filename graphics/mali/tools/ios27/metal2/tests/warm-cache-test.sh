#!/bin/bash
# warm-cache-test.sh: harvest-m2v-cache.sh and steps.d/81-m2v-cache.sh on a made-up cache (no phone, no root image; CI).
#   Checks: the build directories of the warm-up are kept (both, with the split layout) and an old one dropped; the content
#   directory is kept; MANIFEST names the bundle, the builds, their entry counts; step 81 installs the entries owner-only, says
#   the cache matches when the root has that bundle, warns loudly when it has another (and still installs), stops under
#   WARM_M2V_STRICT=1, and warns on a cache without MANIFEST.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
HARVEST=$H/harvest-m2v-cache.sh STEP=$H/../fullroot/steps.d/81-m2v-cache.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "warm-cache-test: FAIL: $*"; exit 1; }
. "$H/../../lib/sh/sha256.sh"     # sha
CONTENT=$(printf 'metal2vulkan shader cache content\0' | sha | cut -d' ' -f1)
P=$T/pulled/u501/v1
NEW=aaaa000000000000000000000000000000000000000000000000000000000000
TRN=bbbb000000000000000000000000000000000000000000000000000000000000
OLD=cccc000000000000000000000000000000000000000000000000000000000000
for d in $NEW/1a $TRN/2b $OLD/3c $CONTENT/4d; do mkdir -p "$P/$d"; done
for i in 1 2 3; do echo n$i > "$P/$NEW/1a/e$i"; done
for i in 1 2; do echo t$i > "$P/$TRN/2b/e$i"; done
echo o > "$P/$OLD/3c/e1"; echo c > "$P/$CONTENT/4d/e1"
touch -t 202611010000 "$P/$OLD/3c/e1"            # weeks before the warm-up: an old bundle's build
mkdir -p "$T/bundle"; echo bridge > "$T/bundle/StarbiteMetal"; echo panvk > "$T/bundle/libvulkan_panfrost.dylib"

out=$(bash "$HARVEST" "$T/pulled" "$T/warm" "$T/bundle")
W=$T/warm/u501/v1
[[ -d $W/$NEW && -d $W/$TRN ]] || fail "both warm-up builds kept: $out"
[[ ! -d $W/$OLD ]] || fail "the old build dropped"
[[ -f $W/$CONTENT/4d/e1 ]] || fail "content kept"
M=$T/warm/MANIFEST
grep -qx "starbitemetal $(sha "$T/bundle/StarbiteMetal" | cut -d' ' -f1)" "$M" || fail "manifest bundle: $(cat "$M")"
grep -qx "panvk $(sha "$T/bundle/libvulkan_panfrost.dylib" | cut -d' ' -f1)" "$M" || fail "manifest panvk"
grep -q "^build u501 $NEW 3 " "$M" || fail "manifest entry count: $(cat "$M")"
grep -q "^build u501 $TRN 2 " "$M" || fail "manifest translator build"
grep -q "^content u501 1 " "$M" || fail "manifest content"
! grep -q "$OLD" "$M" || fail "manifest names the dropped build"

root() { rm -rf "$T/root"; mkdir -p "$T/root/System/Library/Extensions/StarbiteMetal.bundle"; cp "$1"/* "$T/root/System/Library/Extensions/StarbiteMetal.bundle/"; }
root "$T/bundle"
out=$(WARM_M2V_CACHE=$T/warm bash "$STEP" "$T/root" 2>&1)
grep -q "warm cache matches the bundle" <<<"$out" || fail "match: $out"
I=$T/root/private/var/local/m2v-cache/u501/v1
[[ -f $I/$NEW/1a/e1 && -f $I/$CONTENT/4d/e1 && ! -e $T/root/private/var/local/m2v-cache/MANIFEST ]] || fail "installed: $(find "$T/root/private" | head)"
perm() { stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"; }
[[ $(perm "$I/$NEW/1a/e1") == 600 && $(perm "$I/$NEW") == 700 ]] || fail "owner-only"

mkdir -p "$T/other"; echo bridge2 > "$T/other/StarbiteMetal"; echo panvk > "$T/other/libvulkan_panfrost.dylib"
root "$T/other"
out=$(WARM_M2V_CACHE=$T/warm bash "$STEP" "$T/root" 2>&1)
grep -q "DOES NOT MATCH" <<<"$out" && grep -q "StarbiteMetal: harvested with" <<<"$out" || fail "mismatch warning: $out"
! grep -q "libvulkan_panfrost.dylib: harvested" <<<"$out" || fail "PanVK named although it matches"
[[ -f $I/$NEW/1a/e1 ]] || fail "a mismatching cache is still installed (verified on load)"
if WARM_M2V_CACHE=$T/warm WARM_M2V_STRICT=1 bash "$STEP" "$T/root" >/dev/null 2>&1; then fail "strict mismatch must stop"; fi

rm "$M"; root "$T/bundle"
out=$(WARM_M2V_CACHE=$T/warm bash "$STEP" "$T/root" 2>&1)
grep -q "no MANIFEST" <<<"$out" || fail "no manifest: $out"

if bash "$HARVEST" "$T/empty-nothing" "$T/warm2" "$T/bundle" >/dev/null 2>&1; then fail "no u<uid>: must fail"; fi
echo "warm-cache-test: all passed"
