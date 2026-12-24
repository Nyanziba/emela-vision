#!/bin/bash
# Prints what the C compiler needs for the `ffmpeg` Pome, the `opencv` Pome, or both:
#
#     EMELA_CC_ARGS="$(./flags.sh ffmpeg opencv)" emela build --target native .
#
# An OpenCV that `tools/build-opencv.sh` built is taken before that of the system.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
for folder in "$here"/.deps/opencv-*/lib/pkgconfig; do
  [ -d "$folder" ] && export PKG_CONFIG_PATH="$folder:${PKG_CONFIG_PATH:-}"
done
for pome in "$@"; do
  case $pome in
    ffmpeg)
      flags=$(pkg-config --cflags --libs libavdevice libavformat libavcodec libswscale libavutil)
      flags="-DEMELA_FFMPEG $flags"
      # For the run loop in which FFmpeg waits for a camera.
      if [ "$(uname)" = Darwin ]; then flags="$flags -framework CoreFoundation"; fi
      ;;
    opencv) flags=$("$here/opencv/flags.sh") ;;
    *) echo "usage: flags.sh [ffmpeg] [opencv]" >&2; exit 2 ;;
  esac
  printf '%s ' "$flags"
done
echo
