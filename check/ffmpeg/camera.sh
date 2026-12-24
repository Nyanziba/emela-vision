#!/bin/bash
# Reads a real camera with the `ffmpeg` Pome. No other script calls this one, because the camera may
# be switched on only by somebody who knows whom it sees. Prints a line for each case, and fails if
# one of them is not as it should be. It takes a minute, and nothing may move much in the picture.
#
#     check/ffmpeg/build.sh && check/ffmpeg/camera.sh NAME [CASE ...]
#
# NAME is what `Camera` gets: `/dev/video0` on Linux, and `0` or a name on macOS. The settings in
# `CAMERA`, such as `in.video_size=640x480`, are added to those of each case. The pictures are only
# compared by the colors of 32x24 fields, and they are deleted in the end.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=$here/target/camera
export EMELA_LEAK_CHECK=1 PERL_BADLANG=0
# Every frame as it is. The command before 5.1 has another name for it.
sync=${sync:-$(ffmpeg -hide_banner -h full 2>/dev/null | grep -q -e -fps_mode && echo -fps_mode || echo -vsync)}
limited() { perl -e 'alarm shift; exec @ARGV; exit 127' "${LIMIT:-20}" "$@"; }
main() { limited "$here/target/${OUT:-native}/main" "$@"; }
bad() { echo "BAD $name: $(echo "$*" | tr '\n' ' ' | cut -c1-600)"; exit 1; }
has() { case $1 in *"$2"*) ;; *) bad "\`$2\` is not in: $1" ;; esac }

# Puts $2 frames into the file $1 as 32x24 fields, with the settings that follow. To make a picture
# more than 64 times smaller, FFmpeg takes two steps, and gray gets too much contrast in the second.
take() {
  local file=$1 count=$2
  shift 2
  main take "$count" "camera@@$camera" size=32x24 ${CAMERA:-} "$@" >"$file" 2>&1 || bad "$(tail -1 "$file")"
}
# Puts frames into the file `rgb` and runs the command $1 ... , which takes others. On macOS this is
# at the same time, since two programs can read a camera there. Elsewhere it is one after the other.
beside() {
  if [ "$(uname)" = Darwin ]; then
    take rgb 90 &
    sleep 1.5
    "$@" && wait $! || exit 1
  else
    take rgb 45 && "$@" || exit 1
  fi
}
command_takes() {
  local input=(-f v4l2 -i "$camera")
  # What `Camera` chooses.
  [ "$(uname)" = Darwin ] && input=(-f avfoundation -framerate 30 -video_size 1280x720 -pixel_format bgr0 -i "$camera")
  limited ffmpeg -nostdin -hide_banner -loglevel error "${input[@]}" $sync passthrough -frames:v 45 \
    -vf scale=32:24 -pix_fmt rgb24 -f rawvideo raw 2>command.error || bad "$(tail -3 command.error)"
  python3 -c 'data = open("raw", "rb").read()
print("rate: 1")
for i in range(0, len(data), 2304): print(0, 0, data[i:i + 2304].hex())' >want
}
# What the frames in the files $2 ... are like. $1 is `times`, `late` or `same`.
judge() {
  python3 - "$@" <<'P' || bad "$(cat judged)"
import re, sys
what, *files = sys.argv[1:]
def check(right, text):
    with open("judged", "w") as out: print(text, file=out)
    if not right: sys.exit(1)
def read(path):
    lines = open(path).read().splitlines()
    return lines[0], [(int(came), int(at), bytes.fromhex(data)) for came, at, data in
                      (l.split() for l in lines[1:] if re.fullmatch(r"\d+ \d+ [0-9a-f]+", l))]
head, frames = read(files[0])
rate = float(re.search(r"rate: ([0-9.]+)", head)[1])
if what == "same":
    # The mean of the last 20 frames: the camera first has to get used to the light.
    def fields(path):
        last = [data for _, _, data in read(path)[1][-20:]]
        return [sum(column) / len(last) for column in zip(*last)]
    a, b = fields(files[0]), fields(files[1])
    off = sum(abs(x - y) for x, y in zip(a, b)) / len(a)
    check(len(a) == len(b) and off < 8, f"the colors differ by {off:.1f} of 255 in the mean")
    sys.exit()
check(1 <= rate <= 240, f"the rate is {rate}")
# The first frames were taken while the video was opened.
steps = [(b[1] - a[1]) / 1000 for a, b in zip(frames[5:], frames[6:])]
late = [came - at / 1000 for came, at, _ in frames]
late = [ms - min(late) for ms in late][5:]
check(all(b[1] > a[1] for a, b in zip(frames, frames[1:])), "a time does not come after the last one")
middle = sorted(steps)[len(steps) // 2]
text = f"{len(frames)} frames, {middle:.1f} ms apart, at most {max(steps):.1f} ms, and at most {max(late):.0f} ms late"
if what == "times":
    check(abs(middle - 1000 / rate) < 0.2 * 1000 / rate, f"{text}, but the rate is {rate}")
    check(max(steps) < 5 * middle, text)
check(max(late) < 100, text)
P
}

check() {
  case $name in
    info) said=$(main info "camera@@$camera" ${CAMERA:-} 2>&1) || bad "$said"
      echo "$said" ;;
    times)  take got 90; judge times got; cat judged ;;
    # Who is slow gets the newest frame.
    latest) take got 25 latest=yes rest=150; judge late got; cat judged ;;
    gray)
      beside take got 45 pixels=gray
      python3 - <<'P' || bad "cannot read the frames"
with open("light", "w") as out:
    for line in open("rgb").read().splitlines():
        *front, last = line.split(" ")
        if len(last) == 4608:
            data = bytes.fromhex(last)
            last = bytes(round(.299 * r + .587 * g + .114 * b) for r, g, b in zip(data[::3], data[1::3], data[2::3])).hex()
        print(*front, last, file=out)
P
      judge same light got; cat judged ;;
    # The `ffmpeg` command sees the same.
    command) beside command_takes; judge same rgb want; cat judged ;;
    record)
      said=$(main copy "camera@@$camera" out.mkv size=32x32 count=60 ${CAMERA:-} 2>&1) || bad "$said"
      said=$(ffprobe -loglevel error -count_frames -show_entries stream=nb_read_frames:format=duration -of csv=p=0 out.mkv | tr -d ',' | tr '\n' ' ')
      has "$said" "60 "
      echo "frames and seconds: $said" ;;
    # Whoever gives up twice must be able to open the camera again.
    stop.open)
      said=$(main timeout 100 "camera@@$camera" ${CAMERA:-} 2>&1) || bad "$said"
      [ "$(echo "$said" | grep -c "^None after")" -eq 2 ] || bad "$said"
      take got 10; echo "$said" | tr '\n' ' '; echo ;;
    stop.read)
      said=$(main timeout 2500 "camera@@$camera" ${CAMERA:-} 2>&1) || bad "$said"
      [ "$(echo "$said" | grep -c "^None after")" -eq 2 ] || bad "$said"
      take got 10; echo "$said" | tr '\n' ' '; echo ;;
    no.name)
      said=$(main info "camera@@no such camera" 2>&1) && bad "$said"
      has "$said" "error: CannotOpen("; echo "$said" ;;
    # On macOS nobody else can open the camera while a program opens it. The second one must wait.
    together)
      take got 5 &
      take other 5 && wait $! || exit 1
      [ "$(cat got other | grep -c '^[0-9]* [0-9]* [0-9a-f]*$')" -eq 10 ] || bad "$(tail -1 got) $(tail -1 other)"
      echo "both got 5 frames" ;;
    # On macOS another program can change the size. That must not give torn pictures.
    size.*)
      local first=1280x720 second=${name#size.}
      main take 150 "camera@@$camera" size=32x24 in.video_size=$first >got 2>&1 &
      sleep 2.5
      main take 5 "camera@@$camera" size=32x24 in.video_size=$second >other 2>&1 || bad "$(tail -1 other)"
      wait $! && bad "it went on"
      said=$(tail -1 got); has "$said" "the size of the camera has changed"
      echo "$(($(grep -c . got) - 2)) frames, then: $said" ;;
    *) bad "there is no such case" ;;
  esac
}

one() {
  name=$1
  rm -rf "${work:?}/$name" && mkdir -p "$work/$name" && cd "$work/$name" || exit 1
  local said
  said=$(check) && echo "ok $name: $said" || { echo "$said" | grep "^BAD" | tail -1; false; }
  local result=$?
  rm -rf "${work:?}/$name"
  return $result
}

[ $# -gt 0 ] || { echo "the name of the camera is missing" >&2; exit 2; }
camera=$1
shift
cases=${*:-info times latest gray command record stop.open stop.read no.name}
[ $# -gt 0 ] || [ "$(uname)" != Darwin ] || cases="$cases together size.1920x1080 size.640x480"
failed=0
for case in $cases; do (one "$case") || failed=$((failed + 1)); done
rm -rf "${work:?}"
echo "$(($(echo $cases | wc -w) - failed)) ok, $failed not"
[ "$failed" -eq 0 ]
