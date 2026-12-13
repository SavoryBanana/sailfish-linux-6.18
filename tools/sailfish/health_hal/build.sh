#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
CC="$REPO_ROOT/mesa/android-ndk-r27c/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang"

"$CC" -O2 -s -pie -fPIE -Wall -Wextra -Werror \
    -Wl,--as-needed \
    -o "$SCRIPT_DIR/health_hal" \
    "$SCRIPT_DIR/health_hal.c" \
    -ldl
