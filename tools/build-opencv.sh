#!/bin/bash
# Builds the parts of OpenCV 5.1.0 that the `opencv` Pome needs into `.deps/opencv-5.1.0`, where
# `flags.sh` finds them, or into the folder that is given. Nothing of the system changes.
#
#     tools/build-opencv.sh [FOLDER]
#
# It needs cmake and ninja, and takes about 10 minutes.
set -eu
version=5.1.0
sum=638c1dae7e37e45afea21aa217dc667ad7cf57acc66cdf652c074f1e0e5ad6d2
root=$(cd "$(dirname "$0")/.." && pwd)
to=${1:-$root/.deps/opencv-$version}
mkdir -p "$to"
to=$(cd "$to" && pwd)

work=$(mktemp -d)
trap 'rm -rf "${work:?}"' EXIT
curl -fsSL -o "$work/opencv.tar.gz" "https://github.com/opencv/opencv/archive/refs/tags/$version.tar.gz"
echo "$sum  $work/opencv.tar.gz" | shasum -a 256 -c -
mkdir "$work/source"
tar -xzf "$work/opencv.tar.gz" -C "$work/source" --strip-components 1

cmake -G Ninja -S "$work/source" -B "$work/build" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$to" -DCMAKE_INSTALL_NAME_DIR="$to/lib" -DCMAKE_INSTALL_RPATH="$to/lib" \
  -DOPENCV_GENERATE_PKGCONFIG=ON -DBUILD_LIST=core,imgproc,imgcodecs,geometry,flann,features,video \
  -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_opencv_apps=OFF -DBUILD_JAVA=OFF \
  -DBUILD_opencv_python3=OFF -DBUILD_opencv_python2=OFF -DWITH_FFMPEG=OFF -DWITH_ITT=OFF \
  -DWITH_PROTOBUF=OFF -DWITH_OPENCL=OFF -DBUILD_JPEG=ON -DBUILD_PNG=ON -DBUILD_ZLIB=ON -DBUILD_WEBP=ON \
  -DWITH_TIFF=OFF -DWITH_OPENEXR=OFF -DWITH_OPENJPEG=OFF -DWITH_JASPER=OFF -DWITH_AVIF=OFF \
  -DWITH_JPEGXL=OFF -DWITH_OBJC_ARC=OFF
nice -n 10 ninja -C "$work/build" -j "${JOBS:-6}" install
