#!/bin/bash
# Compares the `opencv` Pome with OpenCV itself. Both do the same to the same images, and each
# result must be the same, down to the last byte, and the Pome must refuse what OpenCV refuses.
# Prints what differs, and how many cases there were.
#
#     check/opencv/build.sh && check/opencv/run.sh
#
# `OUT` is that of `build.sh`. The images and both results are in `target/check`.
set -u
cd "$(dirname "$0")"
out=target/${OUT:-native} work=target/check${OUT:+.$OUT}
rm -rf "$work" && mkdir -p "$work" && "$out/direct" make "$work" || exit 1
"$out/direct" "$work" >"$work/direct.txt" 2>"$work/direct.log" & direct=$!
"$out/main" "$work" >"$work/pome.txt" 2>"$work/pome.log" || { echo "the Pome failed:"; tail -5 "$work/pome.log"; exit 1; }
wait $direct || { echo "the direct calls failed:"; tail -5 "$work/direct.log"; exit 1; }
different=$(diff "$work/direct.txt" "$work/pome.txt" | cut -c1-300)
[ -z "$different" ] || echo "$different"
echo "$(grep -c '' "$work/direct.txt") cases, $(grep -c '^>' <<<"$different") differ"
[ -z "$different" ] && [ -s "$work/direct.txt" ]
