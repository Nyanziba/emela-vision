#!/bin/bash
# Prints what the C compiler needs for the `opencv` Pome:
#
#     EMELA_CC_ARGS="$(opencv/flags.sh)" emela build --target native .
#
# Before that, it builds the bridge to OpenCV (`src/opencv.cpp`), unless that is already done. It
# takes the OpenCV that pkg-config finds, 5 before 4. The bridge goes to a folder of its own in
# `~/.cache/emela-opencv`, because Emela checks that the files of a Pome have not changed.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
source=$here/src/opencv.cpp
compiler=${CXX:-c++}

name=
for candidate in opencv5 opencv4; do
  if pkg-config --exists $candidate; then name=$candidate; break; fi
done
if [ -z "$name" ]; then
  echo "flags.sh: pkg-config finds neither opencv5 nor opencv4" >&2
  exit 1
fi
version=$(pkg-config --modversion $name)
libraries=$(pkg-config --variable=libdir $name)

key=$({ cat "$source"; echo "$libraries $compiler ${CXXFLAGS:-}"; } | cksum | cut -d' ' -f1)
folder=${XDG_CACHE_HOME:-$HOME/.cache}/emela-opencv/$version-$key
if [ ! -e "$folder/libemela_opencv.a" ]; then
  mkdir -p "$folder"
  part=$(mktemp -d "$folder/build.XXXXXX")
  # shellcheck disable=SC2046,SC2086
  "$compiler" -std=c++17 -O2 -Wall -Wextra $(pkg-config --cflags $name) ${CXXFLAGS:-} -c "$source" \
    -o "$part/opencv.o" >&2
  ar rcs "$part/libemela_opencv.a" "$part/opencv.o" >&2
  mv "$part/libemela_opencv.a" "$folder/libemela_opencv.a"
  rm "$part/opencv.o" && rmdir "$part"
fi

modules="video imgcodecs imgproc core"
[ $name = opencv5 ] && modules="video features geometry imgcodecs imgproc core"
printf '%s' "-DEMELA_OPENCV $folder/libemela_opencv.a -L$libraries -Wl,-rpath,$libraries"
for module in $modules; do printf ' -lopencv_%s' "$module"; done
if [ "$(uname)" = Darwin ]; then echo " -lc++"; else echo " -lstdc++"; fi
