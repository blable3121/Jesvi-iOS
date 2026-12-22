#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/mtl2-clients-test.sh: the syntax of /var/local/mtl2-clients and /var/local/mtl2-native
# (tools/ios27/metal2/mtl2_clients.h, read by HotMetal2.mm and the NativeMetalDispatch.c gen-native-dispatch.py writes):
# mtl2_clients_test.c under the address and undefined-behaviour sanitizers.
set -e
D=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
${CC:-cc} -std=c11 -D_DEFAULT_SOURCE -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$D/mtl2_clients_test.c" -o "$tmp/mtl2_clients_test"
"$tmp/mtl2_clients_test"
