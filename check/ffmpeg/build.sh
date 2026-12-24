#!/bin/bash
# Builds the program that `run.sh` compares with the `ffmpeg` command.
#
#     EMELA=/path/to/emela check/ffmpeg/build.sh [FLAG ...]
#
# The flags go to the C compiler, such as `-fsanitize=address`. The program is put into the folder
# `target/$OUT`, which is `target/native` without `OUT`.
set -eu
cd "$(dirname "$0")"
flags=$(../../flags.sh ffmpeg)
# Emela splits flags on whitespace, even when several arrive in one argument.
args=" $* "
if [[ $OSTYPE == darwin* && $args == *[[:space:]]-fsanitize=* ]]; then
  # Full debug info for the generated state machine can cost Apple Clang 20 GiB.
  # Keep file and line numbers for sanitizer reports. Use -g2 to inspect locals.
  while [[ $args == *[[:space:]]-g[[:space:]]* ]]; do
    args=${args/[[:space:]]-g[[:space:]]/ -g1 }
  done
fi
EMELA_CC_ARGS="$flags$args" "${EMELA:-emela}" build --target native --out-dir "target/${OUT:-native}" .
