#!/bin/bash
# Builds the two programs that `run.sh` compares: one that calls OpenCV through the `opencv` Pome,
# and one that calls it directly.
#
#     EMELA=/path/to/emela check/opencv/build.sh [FLAG ...]
#
# The flags go to the compilers, such as `-fsanitize=address`. The programs are put into the folder
# `target/$OUT`, which is `target/native` without `OUT`.
set -eu
cd "$(dirname "$0")"
export CXXFLAGS="${CXXFLAGS:-} $*"
flags="$(../../flags.sh opencv) $*"
out=target/${OUT:-native}
EMELA_CC_ARGS=$flags "${EMELA:-emela}" build --target native --out-dir "$out" .
for folder in "$PWD"/../../.deps/opencv-*/lib/pkgconfig; do
  [ -d "$folder" ] && export PKG_CONFIG_PATH="$folder:${PKG_CONFIG_PATH:-}"
done
headers=$(pkg-config --cflags opencv5 2>/dev/null || pkg-config --cflags opencv4)
# shellcheck disable=SC2086
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra direct.cpp $headers $flags -o "$out/direct"
