#!/bin/bash
# Compares the `ffmpeg` Pome with the `ffmpeg` command. What it reads must have the same pixels at
# the same times, and what it writes must give the same video back. Prints a line for each case,
# and fails if one of them differs.
#
#     check/ffmpeg/build.sh && check/ffmpeg/run.sh [CASE ...]
#
# `OUT` is that of `build.sh`. A case that failed leaves its files in `target/check/CASE`.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=$here/target/check${OUT:+.$OUT}
main=$here/target/${OUT:-native}/main
ff() { ffmpeg -nostdin -hide_banner -loglevel error -y "$@"; }
# Every frame as it is. The command before 5.1 has another name for it.
sync=${sync:-$(ffmpeg -hide_banner -h full 2>/dev/null | grep -q -e -fps_mode && echo -fps_mode || echo -vsync)}
display=${display-$(ffmpeg -hide_banner -h full 2>/dev/null | grep -o -m 1 -e -display_rotation)}
export sync display

# ---- The videos: all of them are short and small ----

picture="testsrc2=size=320x180:rate=30:duration=1.2"
# Both sides are multiples of 16, so that FFmpeg converts both ways with the same code.
turned="testsrc2=size=320x192:rate=30:duration=1.2"
make() {
  local out=$1
  case $2 in
    h264)     ff -f lavfi -i "$picture" -c:v libx264 -bf 3 -pix_fmt yuv420p "$out.mp4" ;;
    ts)       ff -f lavfi -i "$picture" -c:v libx264 -bf 2 -pix_fmt yuv420p "$out.ts" ;;
    # The test picture itself is only made in even sizes.
    odd)      ff -f lavfi -i "testsrc2=size=320x180:rate=25:duration=1" -vf scale=321:181 -c:v ffv1 -pix_fmt yuv420p "$out.mkv" ;;
    rgb)      ff -f lavfi -i "$picture" -c:v ffv1 -pix_fmt gbrp "$out.mkv" ;;
    gray)     ff -f lavfi -i "$picture" -vf format=gray -c:v ffv1 "$out.mkv" ;;
    gray10)   ff -f lavfi -i "$picture" -vf format=gray10le -c:v ffv1 "$out.mkv" ;;
    gray16)   ff -f lavfi -i "$picture" -vf format=gray16le -c:v ffv1 "$out.mkv" ;;
    alpha)    ff -f lavfi -i "$picture" -vf format=yuva420p -c:v ffv1 "$out.mkv" ;;
    deep)     ff -f lavfi -i "$picture" -vf format=yuv420p10le -c:v ffv1 "$out.mkv" ;;
    deep.full) ff -f lavfi -i "$picture" -vf "scale=out_range=pc,format=yuv420p10le" -color_range pc -c:v ffv1 "$out.mkv" ;;
    mpeg4)    ff -f lavfi -i "$picture" -c:v mpeg4 -bf 2 "$out.avi" ;;
    mjpeg)    ff -f lavfi -i "$picture" -vf format=yuvj420p -c:v mjpeg "$out.avi" ;;
    vp9)      ff -f lavfi -i "$picture" -c:v libvpx-vp9 -deadline realtime -cpu-used 8 "$out.webm" ;;
    hevc)     ff -f lavfi -i "$picture" -c:v libx265 -x265-params log-level=none "$out.mkv" ;;
    bt709)    ff -f lavfi -i "$picture" -vf "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p" -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -c:v libx264 "$out.mp4" ;;
    full)     ff -f lavfi -i "$picture" -vf "scale=out_range=pc,format=yuv420p" -color_range pc -c:v libx264 "$out.mp4" ;;
    bt2020)   ff -f lavfi -i "$picture" -vf "scale=out_color_matrix=bt2020:out_range=tv,format=yuv420p10le" -colorspace bt2020nc -color_range tv -c:v ffv1 "$out.mkv" ;;
    vfr)      ff -f lavfi -i "$picture" -vf "select='not(mod(n,3)*mod(n,7))',settb=1/90000" $sync vfr -c:v libx264 -bf 2 "$out.mp4" ;;
    late)     ff -f lavfi -i "$picture" -c:v libx264 -output_ts_offset 5 "$out.ts" ;;
    turn90|turn180|turn270)
              ff -f lavfi -i "$turned" -c:v libx264 "$out.flat.mp4"
              # The command before 6.0 takes it the other way around, and has no flips.
              if [ -n "$display" ]; then ff -display_rotation "${2#turn}" -i "$out.flat.mp4" -c copy "$out.mp4"
              else ff -i "$out.flat.mp4" -c copy -metadata:s:v "rotate=$((360 - ${2#turn}))" "$out.mp4"; fi ;;
    flip)     ff -f lavfi -i "$turned" -c:v libx264 "$out.flat.mp4"
              ff -display_hflip -i "$out.flat.mp4" -c copy "$out.mp4" ;;
    flip90)   ff -f lavfi -i "$turned" -c:v libx264 "$out.flat.mp4"
              ff -display_rotation 90 -display_vflip -i "$out.flat.mp4" -c copy "$out.mp4" ;;
    interlaced) ff -f lavfi -i "$picture" -vf format=yuv420p -c:v libx264 -flags +ildct+ilme "$out.ts" ;;
    sound)    ff -f lavfi -i sine=duration=1 -f lavfi -i "$picture" -map 0:a -map 1:v -c:v libx264 -c:a aac "$out.mp4" ;;
  esac
}

# The sums of the frames of the file $1 in the pixels $2, after the options that follow. With more
# threads, the command cuts the pictures into parts, and gray of 16 bits then has other pixels.
sums() {
  local file=$1 pixels=$2
  shift 2
  ff -filter_threads 1 -i "$file" -map 0:v "$@" $sync passthrough -pix_fmt "$pixels" -f framecrc - |
    awk -F, '!/^#/ { print tolower(substr($6, 4)) }'
}

# The times of the frames of the file $1 in seconds from the first, and `-` for one without a time.
times() {
  ffprobe -loglevel error -select_streams v -show_entries frame=best_effort_timestamp_time -of csv=p=0 "$1" |
    tr -d ',' | awk '$1 ~ /N/ { print "-"; next } NF { if (first == "") first = $1; printf "%.4f\n", $1 - first }'
}

# Whether the times in $1 and $2 differ by at most $3 seconds.
same_times() {
  [ "$(wc -l <"$1")" -eq "$(wc -l <"$2")" ] && [ -z "$(paste -d' ' "$1" "$2" |
    awk -v most="$3" '$1 != "-" && $2 != "-" && ($1 - $2 > most || $2 - $1 > most)')" ]
}

# ---- Reading: the name is `VIDEO` or `VIDEO+HOW` ----

reads() {
  local name=$1 how=${1%%+*} asked=${1#*+} pixels=rgb24 settings=() filter=()
  make in "$how" || { echo "BAD $name: cannot make the video"; return 1; }
  [ -e in.flat.mp4 ] && mv in.flat.mp4 flat
  local file=$(ls in.*)
  case $asked in
    gray) pixels=gray settings=(pixels=gray) ;;
    bgr)  pixels=bgr24 settings=(pixels=bgr) ;;
    size) settings=(size=200x100) filter=(-vf "scale=200:100:flags=bicubic") ;;
  esac
  # The command of version 9.0 makes gray out of the red, green and blue of a BT.709 video. The
  # Pome, and the command of 6.1 or without this mark, take the brightness that the video has.
  [ "$name" = bt709+gray ] && filter=(-vf setparams=colorspace=smpte170m)
  sums "$file" $pixels ${filter[@]+"${filter[@]}"} >want.sums
  "$main" frames "$file" ${settings[@]+"${settings[@]}"} >got 2>got.error ||
    { echo "BAD $name: $(cat got.error)"; return 1; }
  cut -d' ' -f3 got >got.sums
  cmp -s want.sums got.sums ||
    { echo "BAD $name: pixels ($(diff want.sums got.sums | grep -c '^<') of $(grep -c . want.sums))"; return 1; }
  times "$file" >want.times
  awk '{ printf "%.4f\n", $1 / 1000000 }' got >got.times
  same_times want.times got.times 0.0011 || { echo "BAD $name: times"; return 1; }
  echo "ok $name: $(grep -c . got) frames"
}

# ---- Writing: the name is `to-KIND` ----

writes() {
  local name=$1 kind=${1#to-} from=in.mkv file settings=() least=30 slack=0.0011 exact= check= filter=()
  # Without sharp edges, which 4:2:0 and the codecs smear: then a wrong mark of the colors or of
  # the range stands out.
  ff -f lavfi -i "$picture" -vf gblur=sigma=4 -c:v ffv1 -pix_fmt gbrp in.mkv
  case $kind in
    mp4|mkv|mov|ts|webm|flv|wmv|m4v|3gp|nut|avi|mpg|vob|mxf|ogv|y4m) file=out.$kind ;;
    gif)      file=out.gif least=22 slack=0.02 ;;
    h264|hevc) file=out.$kind slack=9 ;;
    mjpeg)    file=out.avi settings=(codec=mjpeg) ;;
    ffv1)     file=out.mkv settings=(codec=ffv1) exact=rgb24 ;;
    raw)      file=out.nut settings=(codec=rawvideo) exact=rgb24 ;;
    png)      file=out.mkv settings=(codec=png) exact=rgb24 ;;
    # H.264 without a loss gives back what the encoder got: the same as from the command.
    x264)     file=out.mkv settings=(out.qp=0) exact=yuv420p
              filter=(-vf scale=flags=bicubic:out_color_matrix=smpte170m:out_range=tv) ;;
    x264.hd)  file=out.mkv settings=(out.qp=0 out_size=1280x720) exact=yuv420p
              filter=(-vf scale=1280:720:flags=bicubic:out_color_matrix=bt709:out_range=tv) ;;
    x264.gray) file=out.mkv settings=(pixels=gray out.qp=0 out_size=1280x720) exact=gray
              filter=(-vf format=gray,scale=1280:720:flags=bicubic:out_color_matrix=smpte170m:out_range=tv,format=yuv420p,extractplanes=y) ;;
    hevc.mp4) file=out.mp4 settings=(codec=libx265) ;;
    hd)       file=out.mp4 settings=(out_size=1280x720) check=bt709 ;;
    small)    file=out.mp4 settings=(out_size=160x90) check=smpte170m ;;
    named)    file=out.bin settings=(format=mp4) ;;
    rate)     file=out.mp4 settings=(rate=5) ;;
    rate.ts)  file=out.ts settings=(rate=5) ;;
    bits)     file=out.mp4 settings=(bit_rate=100000) least=24 ;;
    preset)   file=out.mp4 settings=(out.preset=ultrafast out.crf=10) ;;
    vfr.*)    make in vfr; from=in.mp4 file=out.${kind#vfr.} ;;
    gray)     file=out.mp4 settings=(pixels=gray) ;;
  esac
  local count
  count=$("$main" copy $from "$file" ${settings[@]+"${settings[@]}"} 2>&1) || { echo "BAD $name: $count"; return 1; }
  if [ -n "$exact" ]; then
    sums $from $exact ${filter[@]+"${filter[@]}"} >want.sums
    if [ $exact = gray ]; then sums "$file" gray -vf extractplanes=y >got.sums; else sums "$file" $exact >got.sums; fi
    cmp -s want.sums got.sums || { echo "BAD $name: pixels"; return 1; }
  else
    # What the command sees in both files, in red, green and blue.
    local gray=; [ "$kind" = gray ] && gray=format=gray,
    ff -i "$file" -i $from $sync passthrough -lavfi \
      "[0:v]settb=1/30,setpts=N,scale=320:180:flags=bicubic,format=gbrp[a];[1:v]settb=1/30,setpts=N,${gray}format=gbrp[b];[a][b]psnr=stats_file=psnr" -f null - ||
      { echo "BAD $name: cannot compare"; return 1; }
    local worst=$(sed 's/.*psnr_avg:\([^ ]*\).*/\1/' psnr | sed 's/inf/99/' | sort -n | head -1)
    awk -v worst="$worst" -v least=$least 'BEGIN { exit !(worst >= least) }' ||
      { echo "BAD $name: $worst dB"; return 1; }
  fi
  times $from >want.times
  times "$file" >got.times
  same_times want.times got.times $slack || { echo "BAD $name: times"; return 1; }
  if [ -n "$check" ]; then
    local mark=$(ffprobe -loglevel error -show_entries stream=color_space -of csv=p=0 "$file")
    [ "$mark" = "$check" ] || { echo "BAD $name: marked as $mark"; return 1; }
  fi
  echo "ok $name: $count frames${worst:+, $worst dB or more}"
}

one() {
  rm -rf "${work:?}/$1" && mkdir -p "$work/$1" && cd "$work/$1" || return 1
  case $1 in
    to-*) writes "$1" ;;
    *)    reads "$1" ;;
  esac && rm -rf "${work:?}/$1"
}

if [ "${1:-}" = "--one" ]; then one "$2"; exit; fi
mkdir -p "$work"
flips="flip flip90"
[ -n "$display" ] || { flips= && echo "no flip and flip90: this command cannot make them"; }
cases=${*:-h264 h264+gray h264+bgr h264+size ts odd odd+gray odd+size rgb rgb+gray gray gray+gray gray10 gray16 gray16+gray alpha
  deep deep.full mpeg4 mjpeg mjpeg+gray vp9 hevc bt709 bt709+gray full full+gray bt2020 vfr late turn90 turn180 turn270
  turn90+gray turn90+bgr $flips interlaced sound
  to-mp4 to-mkv to-mov to-ts to-webm to-flv to-wmv to-m4v to-3gp to-nut to-avi to-mpg to-vob to-mxf to-ogv
  to-y4m to-gif to-h264 to-hevc to-mjpeg to-ffv1 to-raw to-png to-x264 to-x264.hd to-x264.gray to-hevc.mp4 to-hd to-small to-named to-rate
  to-rate.ts to-bits to-preset to-gray to-vfr.mp4 to-vfr.mkv to-vfr.ts to-vfr.webm to-vfr.mov}
printf '%s\n' $cases | xargs -P "${JOBS:-4}" -n 1 "$0" --one | sort | tee "$work/result"
echo "$(grep -c '^ok' "$work/result") ok, $(grep -vc '^ok' "$work/result") not"
! grep -vq '^ok' "$work/result"
