#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
OUT_DIR=build/tests/driver-udp
mkdir -p "$OUT_DIR"
for legacy_socket in 0 1; do
    "${CC:-clang}" -std=gnu11 -Wall -Wextra -Werror -g \
        -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
        -DSGAME_UDP_LEGACY_SOCKET="$legacy_socket" \
        sgame/tests/driver_udp_test.c -o "$OUT_DIR/capture-test-$legacy_socket"
    "$OUT_DIR/capture-test-$legacy_socket"
done
