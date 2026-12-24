#!/bin/bash
# Checks what `run.sh` does not: fibers that stop waiting, damaged files, times that do not fit,
# options, and names. Prints a line for each case, and fails if one of them is not as it should be.
#
#     check/ffmpeg/build.sh && check/ffmpeg/edges.sh [CASE ...]
#
# `OUT` is that of `build.sh`. A case that failed leaves its files in `target/edges/CASE`.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=$here/target/edges${OUT:+.$OUT}
export EMELA_LEAK_CHECK=1
# The program, which has a minute (or `LIMIT` seconds): one that hangs must not stop the others.
main() { PERL_BADLANG=0 perl -e 'alarm shift; exec @ARGV; exit 127' "${LIMIT:-60}" "$here/target/${OUT:-native}/main" "$@"; }
ff() { ffmpeg -nostdin -hide_banner -loglevel error -y "$@"; }
# Every frame as it is. The command before 5.1 has another name for it.
sync=${sync:-$(ffmpeg -hide_banner -h full 2>/dev/null | grep -q -e -fps_mode && echo -fps_mode || echo -vsync)}
export sync

picture="testsrc2=size=320x180:rate=30:duration=2"
live="lavfi@@testsrc2=size=160x90:rate=30:duration=2,realtime"
fast="lavfi@@testsrc2=size=64x48:rate=60:duration=2"

bad() { echo "BAD $name: $(echo "$*" | tr '\n' ' ')"; exit 1; }
# Whether the text $1 has the words $2.
has() { case $1 in *"$2"*) ;; *) bad "\`$2\` is not in: $1" ;; esac }
# Runs the program, which must fail with the error $1 and the words $2.
refuses() {
  local error=$1 words=$2 said
  shift 2
  said=$(main "$@" 2>&1) && bad "no failure: $said"
  has "$said" "error: $error("
  has "$said" "$words"
}
# The number of frames that the command finds in the file $1. For MPEG-TS, it says it twice.
count() {
  ffprobe -loglevel error -select_streams v -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$1" |
    tr -d ',' | head -1
}
# Where the times in the file `got` do not increase, or by more than $1.
breaks() { awk -v most="$1" 'NR > 1 && ($1 <= last || $1 - last > most) { print last, $1 } { last = $1 }' got; }
same() { cmp -s "$1" "$2" || bad "$3: $(diff "$1" "$2" | head -3 | tr '\n' ' ')"; }
av1=$(ffmpeg -hide_banner -encoders 2>/dev/null | grep -o 'libsvtav1\|libaom-av1' | sort | tail -1)
export SVT_LOG=1
av1_video() { ff -f lavfi -i "$picture" -c:v "$av1" -g 15 "$@" good.mkv; }
video() { ff -f lavfi -i "$picture" -c:v libx264 -bf 2 -g 15 -pix_fmt yuv420p "$@"; }
# Whether `X after 302ms` in $1 is X, and between $3 and $4 ms.
after() {
  has "$1" "$2 after"
  local ms=${1##* }; ms=${ms%ms}
  [ "$ms" -ge "$3" ] && [ "$ms" -le "$4" ] || bad "$1"
}
# Whether nothing was read or opened in 300 ms, both times. The timers of Emela count whole
# milliseconds, so they can end a little early.
gave_up() {
  [ "$(echo "$1" | grep -c .)" -eq 2 ] || bad "$1"
  after "$(echo "$1" | head -1)" None 295 1500
  after "$(echo "$1" | tail -1)" None 295 1500
}
# Whether the frames of each fiber in `got` came in their order.
in_order() {
  awk '($1 $2) in last && $3 <= last[$1 $2] { wrong = 1 } { last[$1 $2] = $3 } END { exit wrong }' got ||
    bad "the frames of a fiber are not in their order"
}
# Reads the file $1 to its end: it must give as many frames as the command finds, then end 3 times.
ends() {
  local want=$(ff -i "$1" -map 0:v $sync passthrough -f framecrc - 2>command.error | grep -vc '^#')
  main again "$1" >got 2>&1 || bad "$(cat got)"
  [ "$(sort -u got)" = "$want the end" ] && [ "$(grep -c . got)" -eq 3 ] || bad "$want frames, but $(head -1 got)"
  [ "$want" -gt 10 ] && [ "$want" -lt "$2" ] || bad "$want frames say nothing"
}
# Keeps 6 tenths of the file $1.
cut_off() { python3 -c 'import sys; d = open(sys.argv[1], "rb").read(); open(sys.argv[2], "wb").write(d[:len(d) * 6 // 10])' "$1" "$2"; }
# Changes $2 bytes of the file $1, by default 60. Which ones depends on $3.
damage() { python3 - "$1" "${2:-60}" "${3:-1}" <<'P'
import random, sys
data, r = bytearray(open(sys.argv[1], "rb").read()), random.Random(int(sys.argv[3]))
for _ in range(int(sys.argv[2])): data[r.randrange(len(data) // 10, len(data) * 9 // 10)] = r.randrange(256)
open(sys.argv[1], "wb").write(data)
P
}
# A video with uneven times that says nothing about its rate.
uneven() {
  ff -f lavfi -i "testsrc2=size=160x90:rate=30:duration=2" -vf "settb=1/1000,setpts='N*47+mod(N*N,29)'" $sync passthrough \
    -enc_time_base 1/1000 -c:v libvpx -deadline realtime -cpu-used 8 even.webm
  # The rate is an element of 8 bytes. An empty one (EC) takes its place.
  python3 - <<'P' || bad "even.webm says no rate"
d = open("even.webm", "rb").read()
at = d.index(b"\x23\xe3\x83\x84")
open("uneven.webm", "wb").write(d[:at] + b"\xec\x86" + bytes(6) + d[at + 8:])
P
}
# The times of the frames in the file $1, which must be $3, each to $2 microseconds.
times_are() {
  local file=$1 most=$2 want=$3
  shift 3
  main frames "$file" "$@" 2>&1 | cut -d' ' -f1 >got
  python3 - "$most" "$want" <<'P' || bad "$file: $(tr '\n' ' ' <got | cut -c1-300)"
import sys
want, got = sys.argv[2].split(","), open("got").read().split()
exit(len(want) != len(got) or any(abs(int(a) - int(b)) > int(sys.argv[1]) for a, b in zip(want, got)))
P
}
port() { python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'; }

check() {
  case $name in
    # ---- Fibers that stop waiting ----
    stop.next.*)
      # Every frame still comes once and in its order. 33 ms is the time between two of them, so
      # that the end of the waiting meets the frame.
      main frames "$live" >want && main patient "${name##*.}" "$live" >got 2>late || bad "$(cat late)"
      same want got frames
      [ "${name##*.}" -gt 30 ] || grep -q '^[1-9]' late || bad "nobody stopped waiting"
      echo "$(grep -c . got) frames, $(cat late)"; return ;;
    stop.both.*)
      # A frame comes every 5 ms. Each of them goes to one fiber, and none is lost.
      local from="lavfi@@testsrc2=size=64x48:rate=200:duration=2,realtime"
      main frames "$from" >want && main rush "${name##*.}" "$from" >got 2>rounds || bad "$(cat rounds)"
      in_order
      cut -d' ' -f3- got | sort -n >got.sorted
      same want got.sorted frames
      echo "$(grep -c . got) frames, $(cat rounds)"; return ;;
    stop.latest)
      main rush 12 "lavfi@@testsrc2=size=64x48:rate=200:duration=2,realtime" latest=yes >got 2>rounds || bad "$(cat rounds)"
      in_order
      [ "$(cut -d' ' -f3 got | sort | uniq -d | grep -c .)" -eq 0 ] || bad "a frame came twice"
      [ "$(cut -d' ' -f3 got | sort -n | tail -1)" -eq 1995000 ] || bad "the last frame did not come"
      # While the program computes, 2 or more frames come. Only the newest one may be left for the
      # next round, which so rarely starts with the frame that follows the last one.
      awk '$1 != round { rounds++; if ($3 - last == 5000) old++ } { round = $1; last = $3 } END { exit old * 2 > rounds }' got ||
        bad "$(grep -c . got) frames in $(cat rounds): old ones came first"
      echo "$(grep -c . got) of 400 frames, $(cat rounds)"; return ;;
    stop.newest)
      # The last two frames are on their way to the two fibers when these are stopped. Only the
      # newer one may come back.
      main rush 1000 "lavfi@@testsrc2=size=64x48:rate=5:duration=0.6,realtime" latest=yes >got 2>&1 || bad "$(cat got)"
      [ "$(grep x got | cut -d' ' -f3 | tr '\n' ' ')" = "0 400000 " ] || bad "$(cat got)" ;;
    stop.one)
      # A frame comes every second. The next one after it would be late. FFmpeg 4 would read some of
      # them before, to find out the rate.
      local said=$(main pass 1200 "lavfi@@testsrc2=size=64x48:rate=1:duration=4,realtime" in.fpsprobesize=0)
      after "$said" 1000000 0 1700
      echo "$said"; return ;;
    stop.open)  gave_up "$(main timeout 300 "tcp://127.0.0.1:$(port)?listen=1" 2>&1)" ;;
    stop.read)  gave_up "$(main timeout 300 "$live" 2>&1)" ;;
    stop.open.out) gave_up "$(main opening 300 "tcp://127.0.0.1:$(port)?listen=1" format=mpegts 2>&1)" ;;
    stop.write)
      # A write that has begun goes on, and one that has not is left out.
      video in.mp4
      local said=$(main hasty 1 in.mp4 out.mp4 out_size=1280x720 out.preset=slow)
      local written=${said%% *} late=${said#*, }; late=${late%% *}
      [ "$late" -gt 0 ] || bad "nobody stopped waiting: $said"
      local frames=$(count out.mp4)
      [ "$frames" -ge "$written" ] && [ "$frames" -le $((written + late)) ] || bad "$said, but $frames frames"
      echo "$said, $frames frames"; return ;;

    # ---- Files that cannot be read, or not to their end ----
    no.file)    refuses CannotOpen 'target: "no.mp4", message: "cannot open: No such file' frames no.mp4 ;;
    no.bytes)   : >in.mp4; refuses CannotOpen "Invalid data" frames in.mp4 ;;
    no.text)    echo "this is no video" >in.mp4; refuses CannotOpen "Invalid data" frames in.mp4 ;;
    no.folder)  mkdir in.mp4; refuses CannotOpen "Is a directory" frames in.mp4 ;;
    no.picture) ff -f lavfi -i sine=duration=1 in.wav; refuses CannotOpen "there is no video in it" frames in.wav ;;
    no.index)   video all.mp4; cut_off all.mp4 in.mp4; refuses CannotOpen "moov atom not found" frames in.mp4 ;;
    no.frame)
      # A picture that no byte is left of.
      ff -f lavfi -i "$picture" -frames:v 3 -c:v png all.mkv
      python3 -c 'd = open("all.mkv", "rb").read(); open("in.mkv", "wb").write(d.replace(b"\x89PNG", b"\0\0\0\0"))'
      main again in.mkv >got 2>&1 || bad "$(cat got)"
      [ "$(grep -c '^0 failed: no frame of it can be decoded' got)" -eq 3 ] || bad "$(cat got)" ;;
    # The 20th frame has no bytes, as after a fault of the recorder. It is not the end.
    empty.mp4)
      ff -f lavfi -i "$picture" -c:v mjpeg all.mp4
      python3 - <<'P' || bad "no empty frame"
import struct
d = bytearray(open("all.mp4", "rb").read())
number = lambda at: struct.unpack_from(">I", d, at)[0]
# All frames lie one after the other. `moov` with the tables is behind them.
sizes, places = d.index(b"stsz") + 16, d.index(b"stco") + 8
assert number(places) == 1 and sizes > number(places + 4)
start, size = number(places + 4) + sum(number(sizes + 4 * i) for i in range(20)), number(sizes + 80)
struct.pack_into(">I", d, sizes + 80, 0)
data = d.index(b"mdat") - 4
struct.pack_into(">I", d, data, number(data) - size)
del d[start:start + size]
open("in.mp4", "wb").write(d)
P
      ends in.mp4 60 ;;
    cut.mp4)    video -movflags +faststart all.mp4; cut_off all.mp4 in.mp4; ends in.mp4 60 ;;
    cut.avi)    ff -f lavfi -i "$picture" -c:v mjpeg all.avi; cut_off all.avi in.avi; ends in.avi 60 ;;
    cut.*)      video "all.${name#*.}"; cut_off "all.${name#*.}" "in.${name#*.}"; ends "in.${name#*.}" 60 ;;
    bad.jpeg)
      # In the head of 120 of 160 pictures is something that the decoder does not have. They are not the
      # end. When all are like that, nothing comes, and what it lacks is the reason.
      ff -f lavfi -i "testsrc2=size=320x180:rate=30" -frames:v 160 -c:v mjpeg good.mjpeg
      local from
      for from in 20 0; do
        python3 - "$from" <<'P'
import sys
d, at = bytearray(open("good.mjpeg", "rb").read()), 0
for i in range(160):
    at = d.index(b"\xff\xc0", at + 1)
    assert d[at + 11] == 0x22
    if i >= int(sys.argv[1]) and (i < 140 or sys.argv[1] == "0"): d[at + 11] = 0x32
open("in.mjpeg", "wb").write(d)
P
        [ "$from" = 0 ] || ends in.mjpeg 160
      done
      refuses ReadFailed "cannot decode a frame: Not yet implemented" take 1 in.mjpeg ;;
    bad.av1)
      # Of damaged frames, the decoder says that there is no memory. How many it finds all the same
      # differs a little each time.
      local seed want
      case $av1 in *svt*) av1_video -preset 10 ;; *) av1_video -cpu-used 8 ;; esac
      for seed in 1 2 3 4 5 6 7 8; do
        cp good.mkv in.mkv; damage in.mkv 6 "$seed"
        want=$(ff -i in.mkv $sync passthrough -f framecrc - 2>command.error | grep -vc '^#')
        main again in.mkv 2>&1 | head -1 >got
        has "$(cat got)" " the end"
        [ "$(cut -d' ' -f1 got)" -ge $((want - 3)) ] || bad "$want frames, but $(cat got)"
      done ;;
    bad.png)
      # The decoder works on several pictures at a time, on one for each processor. Of these, it says
      # only at the end that they are damaged. FFmpeg 4 says it of the first one in another way.
      ff -f lavfi -i "$picture" -frames:v 40 -c:v png all.mkv
      local first
      for first in 24 25; do
        python3 - $first <<'P' || bad "all.mkv has not 40 pictures"
import re, sys
d = bytearray(open("all.mkv", "rb").read())
starts = [m.start() for m in re.finditer(b"\x89PNG", d)]
for at in starts[int(sys.argv[1]):39:2]:
    for i in range(at + 3000, at + 3040): d[i] ^= 0x5a
open("in.mkv", "wb").write(d)
sys.exit(len(starts) != 40)
P
        main again in.mkv >got 2>&1 || bad "$(cat got)"
        [ "$(sort -u got)" = "$(ff -i in.mkv $sync passthrough -f framecrc - 2>command.error | grep -vc '^#') the end" ] ||
          bad "$(cat got)"
      done ;;
    bad.avi)    ff -f lavfi -i "$picture" -c:v mjpeg in.avi; damage in.avi; ends in.avi 61 ;;
    bad.*)      video "in.${name#*.}"; damage "in.${name#*.}"; ends "in.${name#*.}" 61 ;;
    lost)
      # A connection that breaks: the frames that came, and then the same failure each time.
      video in.ts
      python3 - >port <<'P' &
import socket, struct, time
s = socket.socket(); s.bind(("127.0.0.1", 0)); s.listen(1); print(s.getsockname()[1], flush=True)
c, _ = s.accept(); d = open("in.ts", "rb").read(); c.sendall(d[:len(d) * 8 // 10]); time.sleep(1)
c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); c.close()
P
      while [ ! -s port ]; do sleep 0.05; done
      main again "tcp://127.0.0.1:$(cat port)" >got 2>&1 || bad "$(cat got)"
      [ "$(sort -u got | grep -c 'failed: cannot read on: Connection reset by peer')" -eq 1 ] &&
        [ "$(grep -c . got)" -eq 3 ] || bad "$(cat got)"
      [ "$(cut -d' ' -f1 got | head -1)" -gt 30 ] || bad "$(cat got)" ;;

    # ---- Times ----
    # A signal ends the program in the middle of a recording. The encoder has kept back 2 s.
    killed.mkv|killed.ts)
      LIMIT=5 main copy "lavfi@@testsrc2=size=160x90:rate=30:duration=60,realtime" "out.${name#*.}" >got 2>&1 && bad "it was not killed"
      [ "$(count "out.${name#*.}" 2>&1 | head -1)" -ge 20 ] 2>/dev/null || bad "$(count "out.${name#*.}" 2>&1) frames can be read" ;;
    time.back)
      main times out.mp4 0,1000,1000,500,-5,40000 >got 2>&1 || bad "$(cat got)"
      [ "$(grep -c written got)" -eq 3 ] || bad "$(cat got)"
      has "$(cat got)" "its time 1000 is not after 1000"
      has "$(cat got)" "its time 500 is not after 1000"
      has "$(cat got)" "its time is -5, before the start"
      [ "$(count out.mp4)" -eq 3 ] || bad "$(count out.mp4) frames" ;;
    time.dense)
      refuses WriteFailed "more than 30 frames in a second, the rate of the video" copy "$fast" out.avi
      refuses WriteFailed "more than 100 frames in a second" copy "lavfi@@testsrc2=size=64x48:rate=1000:duration=2" out.gif ;;
    # Pictures have no times, so there is room for any number of them.
    time.dense.png) main copy "$fast" "%03d.png" >got 2>&1; [ "$(ls ./*.png | grep -c .)" = 120 ] || bad "$(cat got)" ;;
    # These count in larger steps than the times that are given.
    time.dense.wmv|time.dense.asf|time.dense.gif)
      main times "out.${name##*.}" 0,100000,100200,100400,200000,300000 >got 2>&1 || bad "$(cat got)"
      [ "$(grep -c written got)" = 6 ] || bad "$(cat got)"
      local step=1000 with=
      # As browsers do, FFmpeg 4 shows a picture of a GIF for 1/10 s if it should be only 1/100 s.
      [ "$name" != time.dense.gif ] || step=10000 with=in.min_delay=0
      times_are "out.${name##*.}" 0 "0,100000,$((100000 + step)),$((100000 + 2 * step)),200000,300000" $with ;;
    time.dense.mp4) main copy "$fast" out.mp4 >got 2>&1; [ "$(count out.mp4)" = 120 ] || bad "$(cat got)" ;;
    time.dense.60)  main copy "$fast" out.avi rate=60 >got 2>&1; [ "$(count out.avi)" = 120 ] || bad "$(cat got)" ;;
    time.far)
      # An AVI starts with its first frame. Then come more empty places than FFmpeg leaves at once.
      local codec rate
      for codec in libx264 mjpeg; do for rate in 0 30; do
        main times out.avi 10000000,10033333,2100000000,2100033333 rate=$rate codec=$codec >got 2>&1 || bad "$(cat got)"
        [ "$(grep -c written got)" -eq 4 ] || bad "$(cat got)"
        main frames out.avi | cut -d' ' -f1 >got
        awk 'NR == 2 { want = 33333 } NR == 3 { want = 2090000000 } NR == 4 { want = 2090033333 }
          $1 - want > 8400 || want - $1 > 8400 { wrong = 1 } END { exit wrong || NR != 4 }' got ||
          bad "$codec $rate: $(tr '\n' ' ' <got)"
      done; done ;;
    # A pause of 8 hours. An MP4 has no place for it, so the picture before it is there every 2 minutes.
    time.gap.*)
      local again=
      case $name in *.mp4 | *.mov) again=$(for i in $(seq 239); do echo $((66667 + i * 120000000)); done | tr '\n' ,) ;; esac
      main times "out.${name##*.}" 0,33333,66667,28800s0,28800s33333 >got 2>&1 || bad "$(cat got)"
      [ "$(grep -c written got)" = 5 ] || bad "$(cat got)"
      times_are "out.${name##*.}" 1000 "0,33333,66667,${again}28800000000,28800033333" ;;
    # A time from another clock would fill the disk.
    time.wrong)
      local kind
      for kind in mp4 avi; do
        main times out.$kind 0,33333,1770000000s0,66667 >got 2>&1 || bad "$(cat got)"
        [ "$(grep -c written got)" = 3 ] || bad "$(cat got)"
        has "$(cat got)" "its time is 20486 days after the one before"
        times_are out.$kind 1 0,33333,66667
      done ;;
    # It has one time for each frame, also with a codec that could show them in another order.
    time.mxf)
      main times out.mxf 0,33333,66667,100000,133333,166667,200000 codec=libx264 >got 2>&1 || bad "$(cat got)"
      times_are out.mxf 1 0,33333,66667,100000,133333,166667,200000 ;;
    # A list says how long each of its files is.
    time.list)
      main copy "lavfi@@testsrc2=size=64x48:rate=1:duration=20" out.m3u8 >got 2>&1 || bad "$(cat got)"
      sed -n 's/^#EXTINF:\([0-9.]*\),/\1/p' out.m3u8 | awk '{ all += $1 } END { exit all < 16 || all > 20 }' || bad "$(cat out.m3u8)" ;;
    # The sender was switched off and on. FFmpeg takes its new clock for one that ran over the end, and
    # adds all that such a clock can count: 26 hours, and 49 days in an FLV.
    clock.again)
      local part
      for part in 0:a 5000:b; do
        video -output_ts_offset "${part%:*}" "${part#*:}.ts"
        video -output_ts_offset "${part%:*}" -flvflags no_duration_filesize "${part#*:}.flv"
      done
      cat b.ts a.ts >in.ts
      python3 -c 'a, b = (open(n, "rb").read() for n in ("a.flv", "b.flv")); open("in.flv", "wb").write(b + a[13:])'
      printf '%s\n' '#EXTM3U' '#EXT-X-VERSION:3' '#EXT-X-TARGETDURATION:2' '#EXTINF:2.0,' b.ts '#EXT-X-DISCONTINUITY' \
        '#EXTINF:2.0,' a.ts '#EXT-X-ENDLIST' >in.m3u8
      local kind
      for kind in ts flv m3u8; do
        main frames in.$kind 2>&1 | cut -d' ' -f1 >got
        [ -z "$(breaks 200000)" ] && [ "$(grep -c . got)" -ge 115 ] && [ "$(grep -c . got)" -le 120 ] ||
          bad "$kind: $(grep -c . got) frames, $(breaks 200000 | head -3 | tr '\n' ' ')"
      done ;;
    # A clock that really runs over its end, in a pause of 4.5 s.
    clock.over)
      local part
      for part in 95439:a 95445.5:b; do video -output_ts_offset "${part%:*}" "${part#*:}.ts"; done
      cat a.ts b.ts >in.ts
      main frames in.ts 2>&1 | cut -d' ' -f1 >got
      breaks 40000 | awk '{ pause = $2 - $1 } END { exit NR != 1 || pause < 4400000 || pause > 4700000 }' &&
        [ "$(grep -c . got)" -ge 115 ] || bad "$(grep -c . got) frames, $(breaks 40000 | head -3 | tr '\n' ' ')" ;;
    time.none)
      video in.h264
      main frames in.h264 | cut -d' ' -f1 >got
      awk 'NR > 1 && ($1 - last < 33332 || $1 - last > 33334) { wrong = 1 } { last = $1 } END { exit wrong || NR != 60 }' got ||
        bad "$(head -4 got | tr '\n' ' ')" ;;

    # ---- Rates ----
    rate.none)
      # Browsers write WebM without a rate and with a clock of 1/1000 s, which is not the rate.
      uneven
      has "$(main info uneven.webm)" "rate: 0.0" ;;
    rate.clock)
      # What raw H.264 says of itself is here the clock of QuickTime, and not its rate.
      ff -f lavfi -i "$picture" $sync passthrough -enc_time_base 1/600 -c:v libx264 -bf 0 in.h264
      # FFmpeg 4 counts its frames by it.
      has "$(main info in.h264)" "rate: $([ "$sync" = -vsync ] && echo 600.0 || echo 25.0)"
      # But there are fast cameras, too.
      ff -f lavfi -i "testsrc2=size=320x180:rate=500:duration=0.2" -c:v libx264 in.h264
      has "$(main info in.h264)" "rate: 500.0" ;;
    rate.zero)
      # With the rate that nobody knows, every frame still keeps its time, in an AVI to 1/120 s.
      uneven
      main frames uneven.webm | cut -d' ' -f1 >want
      local kind
      for kind in mp4:1 avi:8400 wmv:1000; do
        main copy uneven.webm "out.${kind%:*}" rate=0 >got 2>&1 || bad "$(cat got)"
        main frames "out.${kind%:*}" | cut -d' ' -f1 | paste -d' ' want - >got
        awk -v most="${kind#*:}" '$1 - $2 > most || $2 - $1 > most || NF != 2 { wrong = 1 } END { exit wrong || NR != 60 }' got ||
          bad "$kind: $(tr '\n' ';' <got)"
      done ;;
    # What is called 29.97 is 30000/1001. MPEG and MXF have nothing else that is near.
    rate.ntsc)
      video in.mp4
      local kind
      for kind in mpg mxf; do
        main copy in.mp4 out.$kind rate=29.97 >got 2>&1 || bad "$(cat got)"
        has "$(ffprobe -loglevel error -select_streams v -show_entries stream=avg_frame_rate -of csv=p=0 out.$kind | head -1)" 30000/1001
      done ;;
    rate.most)
      # The ticks of a clock, taken for a rate.
      video in.mp4
      refuses CannotOpen "the rate of the video is 1200, more than 1000 frames in a second" copy in.mp4 out.avi rate=1200
      refuses CannotOpen "the rate of the video is 90000, more than 10000 frames" copy in.mp4 out.mkv rate=90000
      [ ! -e out.avi ] && [ ! -e out.mkv ] || bad "$(ls)" ;;

    # ---- Pixels ----
    unmarked)
      # Values from 0 to the greatest one that nobody marks as such, from the camera or a file. The
      # command knows them by the name of the format.
      local format as
      for format in yuvj420p yuvj422p gray16le gray10le ya8 yuv420p; do
        ff -f lavfi -i "$picture" -frames:v 5 -vf "format=$format" -f rawvideo in.raw
        as="-f rawvideo -pixel_format $format -video_size 320x180"
        ff $as -i in.raw -pix_fmt rgb24 -f framecrc - | awk -F, '!/^#/ { print tolower(substr($6, 4)) }' >want
        main frames "rawvideo@@$PWD/in.raw" in.pixel_format=$format in.video_size=320x180 | cut -d' ' -f3 >got
        [ "$(grep -c . want)" -eq 5 ] || bad "$format: the command gives $(grep -c . want)"
        same want got "$format"
      done ;;

    # The command takes the largest video as well, but not the cover of a song.
    many)
      local two="-f lavfi -i testsrc2=size=160x120:rate=30:duration=1 -f lavfi -i testsrc2=size=320x240:rate=30:duration=1"
      ff $two -map 0 -map 1 -c:v libx264 -pix_fmt yuv420p in.ts
      has "$(main info in.ts)" "width: 320, height: 240"
      ff $two -map 0 -map 1 -c:v libx264 -pix_fmt yuv420p -disposition:0 default -disposition:1 0 in.mkv
      has "$(main info in.mkv)" "width: 160, height: 120"
      ff -f lavfi -i testsrc2=size=320x240 -frames:v 1 cover.png
      ff -f lavfi -i testsrc2=size=160x120:rate=30:duration=1 -c:v libx264 -pix_fmt yuv420p -disposition:0 0 -attach cover.png \
        -metadata:s:t mimetype=image/png -default_mode passthrough in.mkv
      has "$(main info in.mkv)" "width: 160, height: 120" ;;
    colors.*)
      # Plain colours come back as they were, with this Pome and with the command. What says nothing of
      # its colours is taken for BT.601, also in HD.
      local size=64x480 pair file codec color frames ours theirs
      [ "$name" = colors.sd ] || size=64x720
      for pair in out.mp4:libx264 out.mp4:mpeg4 out.mkv:libx265 out.mov:prores_ks out.mov:rawvideo \
        out.webm:libvpx-vp9 out.webm:libvpx out.ogv: out.ogv:libtheora out.mpg: out.vob: out.mxf: out.mxf:libx264 \
        out.avi: out.avi:mpeg4 out.avi:mjpeg out.avi:rawvideo out.avi:ffv1 out.wmv: out.wmv:wmv2 out.flv: out.flv:flv \
        out.y4m: out.nut:rawvideo out.gif: out.png: out.jpg: \
        out.mov:h264_videotoolbox out.mp4:hevc_videotoolbox out.mov:prores_videotoolbox; do
        file=${pair%:*} codec=${pair#*:}
        [ -z "$codec" ] || ffmpeg -hide_banner -encoders 2>/dev/null | grep -q " $codec " || continue
        case $file in *.png | *.jpg) frames=1 ;; *) frames=3 ;; esac
        for color in FF0000 00A000 FFCC00; do
          rm -f "$file"
          main copy "lavfi@@color=0x$color:size=$size:rate=30:duration=0.1" "$file" ${codec:+codec=$codec} \
            count=$frames >said 2>&1 || bad "$pair: $(cat said)"
          ours=$(main take 1 "$file" size=32x32 2>&1 | sed -n 's/^[0-9]* [0-9]* \([0-9a-f]*\)$/\1/p' | cut -c1-6)
          ff -i "$file" -frames:v 1 -pix_fmt rgb24 -f rawvideo theirs.rgb
          # A GIF has other dots next to each other.
          theirs=$(python3 -c 'd = open("theirs.rgb", "rb").read()
print(bytes(round(sum(d[i::3]) * 3 / len(d)) for i in range(3)).hex())')
          echo "$pair $color $ours $theirs"
        done
      done >got
      python3 - <<'P' || bad "$(cat wrong)"
wrong = []
for line in open("got"):
    pair, color, *read = line.split()
    parts = lambda text: bytes.fromhex(text)
    if len(read) != 2 or any(max(abs(a - b) for a, b in zip(parts(color), parts(r))) > 6 for r in read): wrong.append(line.strip())
open("wrong", "w").write("; ".join(wrong))
exit(bool(wrong) or not open("got").read())
P
      echo "$(($(grep -c . got) / 3)) kinds of files"; return ;;
    quality)
      # Without a bit rate, the last pictures are as good as the first ones. FFmpeg's own 200 kbit/s
      # would leave nothing of them. The numbers are decibels, for the brightness.
      local pair file codec order="settb=1/30,setpts=N"
      ff -f lavfi -i "testsrc2=size=640x360:rate=30:duration=2,noise=alls=12:allf=t,gblur=sigma=1" -c:v ffv1 -pix_fmt gbrp in.mkv
      for pair in out.mp4:libx264 out.webm: out.%03d.jpg: out.mpg: out.vob: out.mxf: out.avi:mpeg4 out.avi:mjpeg \
        out.wmv:wmv2 out.wmv:msmpeg4 out.flv:flv out.mkv:libvpx out.ogv: out.ogv:libtheora; do
        file=${pair%:*} codec=${pair#*:}
        [ -z "$codec" ] || ffmpeg -hide_banner -encoders 2>/dev/null | grep -q " $codec " || continue
        main copy in.mkv "$file" ${codec:+codec=$codec} >said 2>&1 || bad "$pair: $(cat said)"
        ff -i "$file" -i in.mkv -f null -lavfi "[0:v]$order,scale,format=gray[a];
          [1:v]$order,scale=out_color_matrix=bt601,format=gray[b]; [a][b]psnr=stats_file=stats" - 2>/dev/null
        echo "$pair $(sed 's/.*psnr_avg:\([0-9.]*\).*/\1/' stats | sed -n '1p;30p;60p' | tr '\n' ' ')$(cat ${file/\%03d/*} | wc -c)"
        rm -f out.*
      done >got
      cp got "$work/quality.txt"
      awk 'NF != 5 || $2 < 38 || $3 < 38 || $4 < 38' got | grep . && bad "$(cat got)"
      # The caller can still say it: twice, by the quality of FFmpeg and by the bits.
      main copy in.mkv usual.avi codec=mpeg4 >said 2>&1 && main copy in.mkv worse.avi codec=mpeg4 out.global_quality=1180 >said 2>&1 &&
        main copy in.mkv small.avi codec=mpeg4 bit_rate=300000 >said 2>&1 || bad "$(cat said)"
      [ $(($(wc -c <worse.avi) * 2)) -lt "$(wc -c <usual.avi)" ] && [ $(($(wc -c <small.avi) * 2)) -lt "$(wc -c <usual.avi)" ] ||
        bad "$(ls -l ./*.avi)"
      echo "$(grep -c . got) kinds of files"; return ;;

    # ---- Settings ----
    latest)
      # Who sleeps for 100 ms sees every third frame: a late one, but never an old one.
      main slow 100 "$live" latest=yes | cut -d' ' -f1 >got
      awk 'NR > 1 && ($1 <= last) { wrong = 1 } { last = $1 } END { exit wrong || NR < 12 || NR > 24 || last < 1900000 }' got ||
        bad "$(tr '\n' ' ' <got)" ;;
    info)
      video in.mp4
      [ "$(main info in.mp4)" = 'Info(width: 320, height: 180, rate: 30.0, codec: "h264")' ] || bad "$(main info in.mp4)"
      has "$(main info in.mp4 size=100x50)" "width: 100, height: 50" ;;
    option.in)  video in.mp4; refuses CannotOpen "no option \`nonsense\`" info in.mp4 in.nonsense=1 ;;
    option.device) refuses CannotOpen "" info nonsense@@x ;;
    option.out)
      # A mistake must not cost the video that was there.
      video in.mp4; echo precious >out.mp4; echo precious >want
      refuses CannotOpen "no option \`nonsense\`" copy in.mp4 out.mp4 out.nonsense=1
      refuses CannotOpen "movflags" copy in.mp4 out.mp4 out.movflags=nonsense
      refuses CannotOpen "preset" copy in.mp4 out.mp4 out.preset=nonsense
      refuses CannotOpen "no video encoder \`nonsense\`" copy in.mp4 out.mp4 codec=nonsense
      refuses CannotOpen "the size of the video is 0x0" copy in.mp4 out.mp4 out_size=0x0
      refuses CannotOpen "the rate of the video is not a positive number" copy in.mp4 out.mp4 rate=-1
      same want out.mp4 "the video is gone"
      # Those of the container and of the protocol still arrive.
      main copy in.mp4 out.mp4 out.movflags=+faststart out.blocksize=4096 >got 2>&1 || bad "$(cat got)"
      python3 -c 'd = open("out.mp4", "rb").read(); exit(d.find(b"moov") > d.find(b"mdat"))' || bad "no faststart" ;;

    # The encoder has this option too. It must not keep it from the container.
    option.strict)
      echo precious >out.mxf
      refuses CannotOpen "Set -strict option" copy "lavfi@@testsrc2=size=320x180:rate=15:duration=2" out.mxf rate=15
      [ "$(cat out.mxf)" = precious ] || bad "the video is gone"
      main copy "lavfi@@testsrc2=size=320x180:rate=15:duration=2" out.mxf rate=15 out.strict=unofficial >got 2>&1 || bad "$(cat got)"
      [ "$(count out.mxf)" = 30 ] || bad "$(count out.mxf) frames" ;;

    # What is written can be read, and what cannot be written leaves the file that was there. FFmpeg
    # also writes what nobody can read, and of the rest it refuses some only when the file is empty.
    pairs.*)
      local end=${name#*.} codec most said
      case $end in
        avi) most="libx264 mpeg2video mpeg4 mjpeg ffv1 png rawvideo prores_ks" ;;
        ts | mpg) most="libx264 libx265 mpeg2video mpeg4" ;;
        m3u8) most="libx264 libx265 mpeg2video" ;;
        mkv) most="libx264 libx265 mpeg2video mpeg4 mjpeg ffv1 png prores_ks libvpx libvpx-vp9 $av1" ;;
        mov) most="libx264 libx265 mpeg2video mpeg4 mjpeg png rawvideo prores_ks" ;;
        mp4) most="libx264 libx265 mpeg2video mpeg4 mjpeg png libvpx-vp9 $av1" ;;
        webm) most="libvpx libvpx-vp9 $av1" ;;
        wmv) most="libx264 mpeg4 mjpeg" ;;
        mxf) most="libx264 mpeg2video prores_ks" ;;
        gif) most= ;;
      esac
      for codec in libx264 libx265 mpeg2video mpeg4 mjpeg ffv1 png rawvideo prores_ks libvpx libvpx-vp9 $av1; do
        # With an MXF, FFmpeg 4 looks for the profile of ProRes only when the first frame comes.
        [ "$end$sync$codec" != mxf-vsyncprores_ks ] || continue
        echo kept >"out.$end"
        if said=$(main copy "lavfi@@testsrc2=size=352x288:rate=30:duration=0.4" "out.$end" "codec=$codec" 2>&1); then
          [ "$(count "out.$end" 2>/dev/null)" = 12 ] || bad "nobody can read $codec"
        else
          has "$said" "error: CannotOpen("
          case $end in avi | ts | mpg | m3u8) has "$said" "nobody could read it" ;; esac
          case " $most " in *" $codec "*) bad "$said" ;; esac
          [ "$(cat "out.$end")" = kept ] || bad "the file was emptied for $codec"
        fi
      done ;;

    # ---- Files that cannot be written ----
    full.*)
      # No file may be larger than 16 KB, as on a disk that is full.
      local said
      said=$(trap '' XFSZ; ulimit -f 16; main copy "lavfi@@$picture" "out.${name#*.}" 2>&1) && bad "no failure: $said"
      has "$said" "File too large" ;;
    # An HLS list opens its files itself.
    gone.m3u8)
      local out
      for out in no/out.m3u8 12:30.m3u8; do
        video in.mp4
        main copy in.mp4 "$out" >got 2>&1 && bad "$out: no failure: $(cat got)"
        grep -q "No such file\|Protocol not found" got || bad "$out: $(cat got)"
      done
      main copy in.mp4 no/out.m3u8 out.ignore_io_errors=1 >got 2>&1 || bad "$(cat got)" ;;

    # ---- Names ----
    name.*)
      video in.mp4
      local out
      for out in 12:30.mp4 "$PWD/1:2.mp4" file:3:4.mp4 "a b.mp4" 映像.mp4 data:5.mp4; do
        main copy in.mp4 "$out" out.movflags=+faststart >got 2>&1 || bad "$out: $(cat got)"
        [ -e "${out#file:}" ] || bad "there is no ${out#file:}"
        [ "$(main frames "${out#file:}" | grep -c .)" -eq 60 ] || bad "$out: not 60 frames"
      done
      main copy in.mp4 pipe:1 format=mpegts 2>/dev/null | head -c 1 | grep -q G || bad "nothing in the pipe"
      main copy in.mp4 "1:%03d.png" >got 2>&1 || bad "$(cat got)"
      [ "$(ls 1:*.png | grep -c .)" -eq 60 ] || bad "not 60 pictures"
      main times 12:31.png 0 >got 2>&1 || bad "$(cat got)"
      [ -s 12:31.png ] || bad "there is no 12:31.png"
      refuses CannotOpen "No such file or directory" copy in.mp4 no/out.mp4
      refuses CannotOpen "cannot tell the container" copy in.mp4 out ;;
    *) bad "there is no such case" ;;
  esac
  echo as it should be
}

one() {
  name=$1
  rm -rf "${work:?}/$name" && mkdir -p "$work/$name" && cd "$work/$name" || exit 1
  local said
  said=$(check) || { echo "$said" | tail -1; exit 1; }
  echo "ok $name: $said"
  rm -rf "${work:?}/$name"
}

if [ "${1:-}" = "--one" ]; then one "$2"; exit; fi
mkdir -p "$work"
cases=${*:-stop.next.0 stop.next.1 stop.next.32 stop.next.33 stop.next.34 stop.both.0 stop.both.4 stop.both.12
  stop.latest stop.newest stop.one stop.open stop.read stop.open.out stop.write
  no.file no.bytes no.text no.folder no.picture no.index no.frame empty.mp4 cut.mp4 cut.ts cut.mkv cut.avi cut.h264
  bad.jpeg bad.av1 bad.png bad.avi bad.ts bad.mkv bad.h264 lost killed.mkv killed.ts
  time.back time.dense time.dense.mp4 time.dense.60 time.dense.png time.dense.wmv time.dense.asf time.dense.gif time.far
  time.gap.mp4 time.gap.mov time.gap.mkv time.gap.flv time.wrong time.mxf time.list time.none clock.again clock.over
  rate.none rate.clock rate.zero rate.ntsc rate.most unmarked many colors.sd colors.hd quality
  latest info option.in option.device option.out option.strict name.colon
  pairs.avi pairs.ts pairs.mpg pairs.m3u8 pairs.mkv pairs.mov pairs.mp4 pairs.webm pairs.wmv pairs.mxf pairs.gif
  full.mkv full.mp4 full.m3u8 gone.m3u8}
printf '%s\n' $cases | xargs -P "${JOBS:-4}" -n 1 "$0" --one | sort | tee "$work/result"
echo "$(grep -c '^ok' "$work/result") ok, $(grep -vc '^ok' "$work/result") not"
! grep -vq '^ok' "$work/result"
