#!/bin/bash
# Reads a camera of Linux that exists only in the program: `v4l2.c` answers in place of its driver.
# So this needs no camera, but the FFmpeg of the system. Prints a line for each case, and fails if
# one of them is not as it should be. `camera.sh` is for real cameras.
#
#     check/ffmpeg/build.sh && check/ffmpeg/v4l2.sh [CASE ...]
#
# `OUT` is that of `build.sh`. A case that failed leaves its files in `target/v4l2/CASE`.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=$here/target/v4l2${OUT:+.$OUT}
program=$here/target/${OUT:-native}/main
export EMELA_LEAK_CHECK=1 PERL_BADLANG=0
none=camera@@/dev/video-none
# What the README says for USB cameras.
jpeg="in.input_format=mjpeg in.video_size=1280x720 in.framerate=30"
# The library of a sanitizer has to come before `v4l2.c`.
before="$(ldd "$program" | grep -oE '/\S*lib[at]san\S*' | head -1) $here/target/v4l2.so"
main() {
  perl -e 'alarm shift; $ENV{LD_PRELOAD} = shift; exec @ARGV; exit 127' "${LIMIT:-40}" "$before" "$program" "$@"
}

bad() { echo "BAD $name: $(echo "$*" | tr '\n' ' ' | cut -c1-600)"; exit 1; }
has() { case $1 in *"$2"*) ;; *) bad "\`$2\` is not in: $1" ;; esac }
refuses() {
  local error=$1 words=$2 said
  shift 2
  said=$(main "$@" 2>&1) && bad "no failure: $said"
  has "$said" "error: $error("
  has "$said" "$words"
}
is() { local got; got=$(main info "${@:4}" 2>&1); has "$got" "Info(width: $1, height: $2, rate: $3,"; }
# Whether both lines `None after 1502ms` say that it took from $1 to $2 ms.
gave_up() {
  [ "$(grep -c "^None after" got)" -eq 2 ] || bad "$(cat got)"
  awk -v least="$1" -v most="$2" '{ sub("ms", "", $3); if ($3 < least || $3 > most) exit 1 }' got || bad "$(cat got)"
}
# The numbers of the pictures that `take ... size=16x12 pixels=gray` printed, by their brightness,
# their times in ms, and when they came. The steps of the brightness are large, because FFmpeg 6 does
# not keep it to better than 10 when it makes a picture so small, in its command neither.
numbers() {
  python3 -c '
next = 0
for line in open("got"):
    words = line.split()
    if len(words) == 3 and len(words[2]) == 2 * 16 * 12:
        next += (round(bytes.fromhex(words[2])[96] * 219 / 255 / 20) - next) % 10
        print(next, int(words[1]) / 1000, words[0])
        next += 1'
}
# Whether the program used less than $1 s of the processors. `TIMEFORMAT` is that of the shell.
cheap() {
  local most=$1 TIMEFORMAT=%U used; shift
  used=$( { time main "$@" >got 2>&1; } 2>&1 )
  awk -v used="$used" -v most="$most" 'BEGIN { exit !(used < most) }' || bad "$used s of a processor"
  echo "$used s of a processor"
}

check() {
  case $name in
    info.plain) is 640 480 30.0 $none ;;
    info.readme)
      is 1280 720 30.0 $none $jpeg
      is 1280 720 10.0 $none in.video_size=1280x720 in.framerate=10
      # A rate that is as good as the same.
      is 640 480 30.0 $none in.framerate=30000/1001 ;;
    info.other)
      refuses CannotOpen "gives 1280x720 as \`yuyv422\`, 10 times a second, and not what was asked for; with the option" \
        info $none in.video_size=1280x720 in.framerate=30
      refuses CannotOpen "gives 640x480 as \`yuyv422\`, 30 times" info $none in.video_size=800x600
      refuses CannotOpen "gives 640x480 as \`yuyv422\`, 30 times a second, and not what was asked for\"" \
        info $none in.pixel_format=nv12
      refuses CannotOpen "gives 1280x720 as \`mjpeg\`, 30 times a second, and not what was asked for\"" \
        info $none in.input_format=mjpeg in.framerate=60 ;;
    info.no.rate) CAMERA_NO_RATE=1 is 640 480 0.0 $none ;;
    option)
      refuses CannotOpen "FFmpeg has no option \`video_sise\` for this" info $none in.video_sise=1x1
      CAMERA_NO_RATE=1 refuses CannotOpen "FFmpeg has no option \`video_sise\` for this" info $none in.video_sise=1x1 ;;
    close)
      local n
      for n in 0 1 5; do CAMERA_NO_RATE=1 main take $n $none >got 2>&1 || bad "$n: $(cat got)"; done ;;
    times)
      main take 60 $none pixels=gray size=16x12 >got 2>&1 || bad "$(cat got)"
      numbers | awk '$1 != NR - 1 || $2 < $1 * 33.332 || $2 > $1 * 33.334 { wrong = 1 }
        END { exit wrong || NR != 60 }' || bad "$(numbers | head -5)" ;;
    # FFmpeg does not know the time of the first one. The clock of a camera starts with the computer.
    h264)
      ffmpeg -nostdin -hide_banner -loglevel error -y -f lavfi \
        -i "color=size=640x480:rate=30,format=yuv420p,geq=lum='16+20*mod(N\,10)':cb=128:cr=128" -frames:v 30 \
        -c:v libx264 -preset ultrafast -tune zerolatency -bsf:v h264_metadata=aud=insert frames.h264 || bad "no video"
      CAMERA_H264=$PWD/frames.h264 main take 60 $none in.input_format=h264 pixels=gray size=16x12 >got 2>&1 || bad "$(cat got)"
      numbers | awk '$1 != NR - 1 || $2 < $1 * 33.332 || $2 > $1 * 33.334 { wrong = 1 }
        END { exit wrong || NR != 60 }' || bad "$(numbers | head -5)" ;;
    damaged)
      # Every seventh, and the first.
      CAMERA_DAMAGED=7 main take 60 $none pixels=gray size=16x12 >got 2>&1 || bad "$(cat got)"
      numbers | awk '$1 % 7 == 0 { wrong = 1 } { last = $1 } END { exit wrong || NR != 60 || last != 69 }' ||
        bad "$(numbers | head)" ;;
    # More than 100 of them, but never one after the other.
    damaged.half) CAMERA_DAMAGED=2 main take 105 $none >got 2>&1 || bad "$(tail -1 got)" ;;
    damaged.all)
      CAMERA_DAMAGED=1 refuses ReadFailed "the camera gives only damaged pictures" take 1 $none ;;
    damaged.jpeg)
      # The lower half of the picture is missing.
      head -c $(($(wc -c <picture.jpg) / 2)) picture.jpg >cut.jpg; mv cut.jpg picture.jpg
      main take 30 $none $jpeg >got 2>&1 || bad "$(cat got)"
      { head -c 700 picture.jpg; echo "and then nothing"; } >cut.jpg; mv cut.jpg picture.jpg
      refuses ReadFailed "cannot decode a frame: Invalid data" take 1 $none $jpeg ;;
    unplugged)
      CAMERA_UNPLUGGED=20 main again $none >got 2>&1
      [ "$(sort -u got | grep -c .)" -eq 1 ] || bad "$(cat got)"
      has "$(cat got)" "20 failed: cannot read on: No such device" ;;
    # A camera that gives nothing more. Whatever name and options it was opened with, it can be closed.
    stops)
      local from
      for from in "$none" "$none in.fflags=nobuffer" "$none $jpeg" v4l2@@/dev/video-none \
        video4linux2@@/dev/video-none url@@/dev/video-none; do
        CAMERA_STOPS=20 main timeout 1200 $from >got 2>&1 || bad "$from: $(cat got)"
        gave_up 1195 1500
      done ;;
    # One that gives nothing at all is open at once. So `Task.timeout` around `next` is enough.
    nothing)
      CAMERA_STOPS=0 cheap 0.4 timeout 1500 $none $jpeg; gave_up 1495 1800
      CAMERA_STOPS=0 main take 0 $none $jpeg >got 2>&1
      awk '$1 > 500 { wrong = 1 } END { exit wrong || NR != 2 }' got || bad "$(cat got)" ;;
    late)
      CAMERA_FIRST=1500 cheap 0.4 take 1 $none $jpeg
      awk 'NR == 2 { came = $1 } END { exit !(NR == 3 && came > 1495 && came < 1900) }' got || bad "$(cat got)" ;;
    busy) refuses CannotOpen "Device or resource busy" both $none $none ;;
    # A slow program gets every picture, but late, until the driver has no buffers any more.
    slow)
      main take 60 $none pixels=gray size=16x12 rest=100 >got 2>&1 || bad "$(cat got)"
      numbers | awk 'NR == 1 { start = $3 } { late = $3 - start - $2; if (late > most) most = late }
          $1 != NR - 1 && !lost { lost = NR - 1 }
        END { print "at most " int(most) " ms late, and the first one was lost after " lost
              exit !(most > 2800 && most < 3800 && lost > 40) }' || bad "$(numbers | tail -3)" ;;
    # The same program, but only with the newest picture.
    latest)
      main take 30 $none pixels=gray size=16x12 rest=100 latest=yes >got 2>&1 || bad "$(cat got)"
      numbers | awk 'NR == 1 { start = $3 } { late = $3 - start - $2; if (late > most) most = late }
        END { print "at most " int(most) " ms late"; exit !(NR == 30 && most < 80) }' || bad "$(numbers | tail -3)" ;;
    # The pictures take longer to decode than to come. If all of them were decoded, the driver would
    # soon hold 32 of them, and the newest one would be more than a second old.
    latest.big)
      ffmpeg -nostdin -hide_banner -loglevel error -y -f rawvideo -video_size 3840x2160 -pixel_format gray \
        -i /dev/urandom -frames:v 1 -pix_fmt yuvj420p -q:v 6 picture.jpg || bad "no picture"
      main take 25 $none in.input_format=mjpeg in.video_size=3840x2160 in.framerate=30 in.threads=1 \
        latest=yes size=16x12 pixels=gray >got 2>&1 || bad "$(tail -1 got)"
      awk 'NF == 3 { if (!n++) start = $1; late = $1 - start - $2 / 1000; step = $2 / n / 1000 }
        END { print "a picture every " int(step) " ms, the last one " int(late) " ms late"
              exit !(n == 25 && step > 60 && late < 2 * step) }' got || bad "$(cut -c1-60 got | tail -4)" ;;
    *) bad "there is no such case" ;;
  esac
  echo as it should be
}

one() {
  name=$1
  rm -rf "${work:?}/$name" && mkdir -p "$work/$name" && cd "$work/$name" || exit 1
  cp ../../picture.jpg . && export CAMERA_JPEG=$PWD/picture.jpg
  local said
  said=$(check) || { echo "$said" | tail -1; exit 1; }
  echo "ok $name: $(echo "$said" | tail -2 | tr '\n' ' ')"
  rm -rf "${work:?}/$name"
}

if [ "${1:-}" = "--one" ]; then one "$2"; exit; fi
mkdir -p "$work"
cc -std=gnu17 -O1 -g -Wall -Wextra -shared -fPIC -o "$here/target/v4l2.so" "$here/v4l2.c" -ldl -lpthread || exit 1
ffmpeg -nostdin -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=1280x720 -frames:v 1 "$here/target/picture.jpg" || exit 1
cases=${*:-info.plain info.readme info.other info.no.rate option close times h264 damaged damaged.half damaged.all damaged.jpeg
  unplugged stops nothing late busy slow latest latest.big}
printf '%s\n' $cases | xargs -P "${JOBS:-4}" -n 1 "$0" --one | sort | tee "$work/result"
echo "$(grep -c '^ok' "$work/result") ok, $(grep -vc '^ok' "$work/result") not"
! grep -vq '^ok' "$work/result"
