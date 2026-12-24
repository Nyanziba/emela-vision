#!/bin/bash
# Sends and receives streams with the `ffmpeg` Pome. On the other side is the `ffmpeg` command, or
# the server MediaMTX. Prints a line for each case, and fails if frames are lost or changed.
#
#     check/ffmpeg/build.sh && MEDIAMTX=/path/to/mediamtx check/ffmpeg/net.sh [CASE ...]
#
# Without `MEDIAMTX` the cases with the server are left out, and without SRT in the command those of
# SRT. `OUT` is that of `build.sh`. A case that failed leaves its files in `target/net/CASE`.
set -u
here=$(cd "$(dirname "$0")" && pwd)
work=$here/target/net${OUT:+.$OUT}
export EMELA_LEAK_CHECK=1 PERL_BADLANG=0
# Nothing here may take longer than `LIMIT` seconds.
limited() { perl -e 'alarm shift; exec @ARGV; exit 127' "${LIMIT:-40}" "$@"; }
main() { limited "$here/target/${OUT:-native}/main" "$@"; }
ff() { limited ffmpeg -nostdin -hide_banner -loglevel error -y "$@"; }
# Every frame as it is. The command before 5.1 has another name for it.
sync=${sync:-$(ffmpeg -hide_banner -h full 2>/dev/null | grep -q -e -fps_mode && echo -fps_mode || echo -vsync)}
export sync
bad() { echo "BAD $name: $(echo "$*" | tr '\n' ' ' | cut -c1-600)"; exit 1; }

# A port that is free for TCP and for UDP, and the one after it too.
port() {
  python3 - <<'P'
import random, socket
while True:
    first = random.randrange(20000, 32000, 2)
    try:
        for number in (first, first + 1):
            for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
                s = socket.socket(socket.AF_INET, kind); s.bind(("127.0.0.1", number)); s.close()
        print(first); break
    except OSError: pass
P
}
# Waits until something listens on the port $2 of $1, `tcp` or `udp`.
listening() {
  local i
  for i in $(seq 200); do
    if command -v ss >/dev/null; then ss -Hln "--$1" | grep -q ":$2 " && return
    elif [ "$1" = tcp ]; then lsof -nP -iTCP:"$2" -sTCP:LISTEN >/dev/null && return
    else lsof -nP -iUDP:"$2" >/dev/null && return; fi
    sleep 0.05
  done
  bad "nobody listens on the port $2"
}
# Starts MediaMTX. It records what it gets if $1 is `yes`.
serve() {
  local rtp=$(port)
  rtsp=$(port) rtmp=$(port) srt=$(port)
  cat >server.yml <<Y
rtspAddress: 127.0.0.1:$rtsp
rtspTransports: [udp, tcp]
rtpAddress: 127.0.0.1:$rtp
rtcpAddress: 127.0.0.1:$((rtp + 1))
rtmpAddress: 127.0.0.1:$rtmp
srtAddress: 127.0.0.1:$srt
hls: no
webrtc: no
moq: no
pathDefaults: {record: $1, recordPath: $PWD/record/%path-%s, recordFormat: mpegts}
paths: {all_others: {}}
Y
  # Not through `limited`, whose signal it ignores. It ends with the case, however that ends.
  "$MEDIAMTX" server.yml >server.log 2>&1 &
  server=$!
  trap 'kill $server 2>/dev/null' EXIT
  listening tcp "$rtsp"; listening tcp "$rtmp"; listening udp "$srt"
}
stop_server() { kill $server; wait $server 2>/dev/null; }

# ---- Sending: all frames must arrive, with their times ----

# Sends $frames frames to the URL $1, $pace in a second, with the settings that follow. They come as
# from a camera with the $flow of the filters.
sends() {
  local count
  count=$(main copy "lavfi@@testsrc2=size=640x480:rate=$pace:duration=$((frames / pace))$flow" "$@" 2>&1) || bad "$count"
  [ "$count" = $frames ] || bad "sent $count"
}
arrived() {
  local count
  count=$(ffprobe -loglevel error -select_streams v -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$1" |
    head -1 | tr -d ',')
  [ "${count:-0}" -ge $((frames - spare)) ] && [ "$count" -le $frames ] || bad "${count:-none} of $frames frames arrived"
  ffprobe -loglevel error -select_streams v -show_entries frame=best_effort_timestamp_time -of csv=p=0 "$1" | tr -d ',' |
    awk -v from=$settled -v step=$((1000 / pace)) '
      NF && ++n > from && ($1 - last < step / 1000 - 0.001 || $1 - last > step / 1000 + 0.002) { wrong = 1 }
      NF { last = $1 } END { exit wrong }' ||
    bad "times"
}
# This Pome sends to the URL $3 with the settings that follow. The command listens there: on a port
# of $1, with the arguments $2.
to_command() {
  local kind=$1 at=$2; shift 2
  ff $at -c copy got.mkv 2>command.log &
  local command=$!
  listening "$kind" "$p"
  sends "$@"
  wait $command
  arrived got.mkv
}
# x264 writes its settings into the video. `subme` tells one preset from the other.
preset_was() { grep -a -q "subme=$2 " got.mkv || bad "the preset was not $1"; }
# Who comes late sees nothing before the next key frame. They must be $1 frames apart.
key_frames() {
  local apart=$(ffprobe -loglevel error -select_streams v -show_entries packet=flags -of csv=p=0 got.mkv |
    awk '/K/ { if (last) print NR - last; last = NR }' | sort -u | tr '\n' ' ')
  [ "$apart" = "$1 " ] || bad "the frames between two key frames: ${apart:-there are not two}"
}
to_server() {
  sends "$@"
  sleep 0.5
  stop_server
  arrived record/live*
}

# ---- Receiving: what comes must be the pictures that were sent ----

# Makes a video of $1 seconds, and the sums of its frames. $grain is a filter on the picture, and
# every one of $keys frames is a key frame.
sample() {
  ff -f lavfi -i "testsrc2=size=640x480:rate=30:duration=$1$grain" -c:v libx264 -bf 0 -g $keys -pix_fmt yuv420p in.ts
  ff -i in.ts -map 0:v $sync passthrough -pix_fmt rgb24 -f framecrc - | awk -F, '!/^#/ { print tolower(substr($6, 4)) }' >want
}
# Whether `got` has at least $1 frames, which stand one after the other in `want`, at their times. The
# last $torn of them can be other pictures. With $rest, some between them can be missing.
came() {
  cut -d' ' -f3 got >got.sums
  python3 - "$1" $torn $rest <<'P' || bad "$(grep -c . got) frames came, or others: $(cat got.error)"
import sys
want, got = open("want").read().split(), open("got.sums").read().split()
least, torn, rest = map(int, sys.argv[1:])
places = [want.index(sum) if sum in want else -1 for sum in got[:len(got) - torn]]
steps = [b - a for a, b in zip(places, places[1:])]
sys.exit(len(got) < least or -1 in places or any(s < 1 or s > 1 and not rest for s in steps))
P
  [ $rest -gt 0 ] ||
    awk -v from=$settled 'NR > from && ($1 - last < 32000 || $1 - last > 35000) { wrong = 1 } { last = $1 }
      END { exit wrong }' got ||
    bad "times: $(cut -d' ' -f1 got | tr '\n' ' ')"
}
# This Pome listens at the URL $4 with the settings that follow, on a port of $1. The command sends
# there: in the format $2, to the URL $3.
from_command() {
  local kind=$1 format=$2 to=$3; shift 3
  sample 2
  main frames "$@" >got 2>got.error &
  local reader=$!
  listening "$kind" "$p"
  ff -re -i in.ts -c copy -f "$format" "$to" 2>command.log
  wait $reader
  came $((60 - spare))
}
# Whether the times in `got`, from the frame $1 on, are $2 ms apart, but for $3 ms.
paced() {
  awk -v from="$1" -v step="$2" -v most="$3" 'NF == 5 { if (n == from) first = $2; if (n++ < from) next
      off = ($2 - first) / 1000 - step * (n - 1 - from); if (off > most || off < -most) wrong = 1 }
    END { exit wrong || n < from + 15 }' got || bad "times: $(cut -d' ' -f2 got | tr '\n' ' ') $(cat got.error)"
}
# A camera that sends 30 JPEG pictures over HTTP, 10 in a second. There are no times in this.
web_camera() {
  ff -f lavfi -i testsrc2=size=640x480 -frames:v 1 picture.jpg
  python3 - "$p" <<'P' &
import socket, sys, time
jpeg = open("picture.jpg", "rb").read()
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(1)
c, _ = s.accept(); c.recv(4096)
c.sendall(b"HTTP/1.0 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=next\r\n\r\n")
start = time.time()
try:
    for i in range(30):
        time.sleep(max(0, start + i / 10 - time.time()))
        c.sendall(b"--next\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n" % len(jpeg) + jpeg + b"\r\n")
except OSError: pass
P
  listening tcp "$p"
}
# 40 frames of H.264 as they are, and as many JPEG pictures.
raw_video() {
  ff -f lavfi -i testsrc2=size=640x480:rate=10:duration=4 -c:v libx264 -bf 0 -g 10 -pix_fmt yuv420p \
    -bsf:v h264_metadata=aud=insert in.h264
}
raw_pictures() { ff -f lavfi -i testsrc2=size=640x480:rate=10:duration=4 -c:v mjpeg in.mjpeg; }
# A camera that sends the file $1, $3 of its frames in a second. There are no times in this. Each frame
# starts with the bytes $2.
raw_camera() {
  listening tcp "$p"
  python3 - "$p" "$@" <<'P'
import socket, sys, time
mark = bytes.fromhex(sys.argv[3])
frames = open(sys.argv[2], "rb").read().split(mark)[1:]
c = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
start = time.time()
try:
    for i, frame in enumerate(frames):
        time.sleep(max(0, start + i / int(sys.argv[4]) - time.time()))
        c.sendall(mark + frame)
except OSError: pass
P
}
# The command sends to the server, and this Pome comes a little later, in the case $again for the
# second time. It rests for $rest ms after each frame.
from_server() {
  sample 5
  ff -re -i in.ts -c copy -f rtsp -rtsp_transport tcp "rtsp://127.0.0.1:$rtsp/live" 2>command.log &
  local i
  for i in $(seq 100); do grep -q "is publishing to path 'live'" server.log && break; sleep 0.05; done
  [ -z "$again" ] || main info "$@" >/dev/null
  main slow $rest "$@" >got 2>got.error
  stop_server
  came $((rest > 0 ? 40 : 60))
}

check() {
  p=$(port)
  # How many frames are sent, how many of them can be missing or torn, and the first one that has a
  # time to be compared with. Where FFmpeg listens for RTSP, it learns the times of the stream only
  # after some frames: 3 of them, and 7 before FFmpeg 5.
  frames=60 pace=30 settled=1 spare=0 torn=0 rest=0 grain= keys=15 flow=,realtime again=
  case $name in *.rtsp | *.rtsp.tcp) case $name in *.server.*) ;; *) settled=8 ;; esac ;; esac
  # The server can lose the last frame of a stream that ends. That happens to the command too.
  case $name in to.server.*) spare=1 ;; esac
  local heard="-rtsp_flags listen -listen_timeout 20"
  local wide="fifo_size=100000&overrun_nonfatal=1"
  case $name in *.server.rtsp* | *.server.rtmp | *.server.srt) case $name in to.*) serve yes ;; *) serve no ;; esac ;; esac
  case $name in
    to.tcp)       to_command tcp "-i tcp://127.0.0.1:$p?listen=1" "tcp://127.0.0.1:$p" rate=12.5
                  preset_was veryfast 2; key_frames 25 ;;
    # Fewer frames than the rate says, as from a camera in the dark: the 2 s are those of the times.
    to.tcp.slow)  pace=10; to_command tcp "-i tcp://127.0.0.1:$p?listen=1" "tcp://127.0.0.1:$p"; key_frames 20 ;;
    to.tcp.g)     pace=10; to_command tcp "-i tcp://127.0.0.1:$p?listen=1" "tcp://127.0.0.1:$p" out.g=25 out.sc_threshold=0
                  key_frames 25 ;;
    # Without a mark of its own, x265 would make key frames from which nobody can start.
    to.tcp.hevc)  pace=1 frames=20 flow=; to_command tcp "-i tcp://127.0.0.1:$p?listen=1" "tcp://127.0.0.1:$p" codec=libx265
                  key_frames 2 ;;
    to.udp)       to_command udp "-i udp://127.0.0.1:$p?timeout=1500000&$wide" "udp://127.0.0.1:$p?pkt_size=1316" out.preset=ultrafast
                  preset_was ultrafast 0 ;;
    to.rtsp)      to_command tcp "$heard -i rtsp://127.0.0.1:$p/live" "rtsp://127.0.0.1:$p/live" ;;
    to.rtsp.tcp)  to_command tcp "$heard -i rtsp://127.0.0.1:$p/live" "rtsp://127.0.0.1:$p/live" out.rtsp_transport=tcp ;;
    to.rtmp)      to_command tcp "-listen 1 -f flv -i rtmp://127.0.0.1:$p/app/live" "rtmp://127.0.0.1:$p/app/live" ;;
    # The receiver of SRT holds the frames back for 120 ms, or for as long as one of the two wants.
    to.srt)       to_command udp "-i srt://127.0.0.1:$p?mode=listener" "srt://127.0.0.1:$p" ;;
    to.srt.late)  to_command udp "-i srt://127.0.0.1:$p?mode=listener&latency=800000" "srt://127.0.0.1:$p" ;;
    to.srt.later) to_command udp "-i srt://127.0.0.1:$p?mode=listener" "srt://127.0.0.1:$p?latency=2500000" ;;
    to.server.rtsp)     to_server "rtsp://127.0.0.1:$rtsp/live" ;;
    to.server.rtsp.tcp) to_server "rtsp://127.0.0.1:$rtsp/live" out.rtsp_transport=tcp ;;
    # RTP knows only the usual tables of JPEG. The encoder has better ones, with which nothing would come.
    to.server.rtsp.jpeg)
      main copy "lavfi@@testsrc2=size=640x480:rate=30:duration=6,realtime" "rtsp://127.0.0.1:$rtsp/live" codec=mjpeg >sent 2>&1 &
      local sender=$! i
      for i in $(seq 100); do grep -q "is publishing to path 'live'" server.log && break; sleep 0.05; done
      main take 30 "rtsp://127.0.0.1:$rtsp/live" in.rtsp_transport=tcp >got 2>&1 || bad "$(cat got)"
      grep -q 'Info(width: 640, height: 480,.*codec: "mjpeg"' got || bad "$(head -1 got)"
      wait $sender || bad "$(cat sent)" ;;
    # The server looks at a stream of RTMP for 2 s before it takes it.
    to.server.rtmp)     frames=120; to_server "rtmp://127.0.0.1:$rtmp/live" ;;
    to.server.srt)      to_server "srt://127.0.0.1:$srt?streamid=publish:live" ;;

    from.tcp)  from_command tcp mpegts "tcp://127.0.0.1:$p" "tcp://127.0.0.1:$p?listen=1" ;;
    from.udp)  from_command udp mpegts "udp://127.0.0.1:$p?pkt_size=1316" "udp://127.0.0.1:$p?timeout=1500000&$wide" ;;
    # Who comes in the middle learns the size only from the next key frame, after 8 s.
    from.udp.late)
      ff -re -f lavfi -i testsrc2=size=640x480:rate=25 -t 12 -c:v libx264 -preset ultrafast -tune zerolatency \
        -g 200 -pix_fmt yuv420p -f mpegts "udp://127.0.0.1:$p?pkt_size=1316" &
      sleep 1
      main take 5 "udp://127.0.0.1:$p" in.analyzeduration=300000 >got 2>got.error || bad "$(cat got.error)"
      grep -q "Info(width: 640, height: 480," got || bad "$(head -1 got)" ;;
    # The file only says where the stream comes in. A decoder that works on several frames at a time would
    # keep the last ones back until the next ones come.
    from.sdp)
      ff -f lavfi -i testsrc2=size=640x480:rate=30:duration=4 -c:v libx264 -bf 0 -g 15 -pix_fmt yuv420p in.mkv
      ff -re -i in.mkv -c copy -f rtp -sdp_file cam.sdp "rtp://127.0.0.1:$p" 2>command.log &
      local i
      for i in $(seq 100); do [ -s cam.sdp ] && break; sleep 0.05; done
      main take 1000 cam.sdp in.protocol_whitelist=file,udp,rtp in.listen_timeout=2 >got 2>got.error
      awk 'NF == 5 { if (n++ && $1 - last > 1000) late = 1; held += late; last = $1 } END { exit n < 60 || held > 1 }' got ||
        bad "when they came: $(awk 'NF == 5 { print $1 }' got | tail -15 | tr '\n' ' ') $(cat got.error)" ;;
    from.rtmp) from_command tcp flv "rtmp://127.0.0.1:$p/app/live" "rtmp://127.0.0.1:$p/app/live" in.listen=1 ;;
    from.rtsp) from_command tcp rtsp "rtsp://127.0.0.1:$p/live" "rtsp://127.0.0.1:$p/live" in.rtsp_flags=listen in.listen_timeout=20 ;;
    # The command does not wait for the frames that the receiver still holds back for 120 ms.
    from.srt)  spare=5; from_command udp mpegts "srt://127.0.0.1:$p?linger=3" "srt://127.0.0.1:$p?mode=listener" ;;
    # The time of a picture without one is when it came.
    from.http)
      web_camera
      main take 20 "http://127.0.0.1:$p/" >got 2>got.error
      grep -q "rate: 0.0," got || bad "$(cat got.error got)"
      paced 0 100 60 ;;
    # The camera is slower than the video says. The first frames, which FFmpeg reads to find out what it
    # is, come at once.
    from.tcp.raw)
      raw_video
      raw_camera in.h264 0000000109 5 & main take 20 "tcp://127.0.0.1:$p?listen=1" >got 2>got.error
      grep -q "rate: 10.0," got || bad "$(cat got.error got)"
      paced 2 200 60 ;;
    # Without the name of the format, FFmpeg 4 reads all of them before it knows what they are.
    from.tcp.jpeg | from.tcp.mjpeg)
      raw_pictures; [ "$name" = from.tcp.jpeg ] || form=mjpeg@@
      raw_camera in.mjpeg ffd8ff 10 & main take 30 "${form:-}tcp://127.0.0.1:$p?listen=1" >got 2>got.error
      grep -q "rate: 0.0," got || bad "$(cat got.error got)"
      paced 4 100 60 ;;
    # With the option `framerate` the frames are counted, by the rate that the video says of itself if
    # it says one.
    from.tcp.raw.rate)
      raw_video
      raw_camera in.h264 0000000109 10 & main take 30 "tcp://127.0.0.1:$p?listen=1" in.framerate=20 >got 2>got.error
      paced 0 100 0.001 ;;
    # What has a length is a file, whose frames are counted.
    from.http.raw)
      raw_video
      python3 -m http.server --bind 127.0.0.1 "$p" >server.log 2>&1 &
      server=$!
      trap 'kill $server 2>/dev/null' EXIT
      listening tcp "$p"
      local url
      for url in "http://127.0.0.1:$p/in.h264" "cache:http://127.0.0.1:$p/in.h264"; do
        main take 30 "$url" >got 2>got.error
        paced 0 100 0.001
      done ;;
    # By RTSP and SRT, a part of the last frame can be missing when the stream ends. FFmpeg then makes
    # it up, and so it does in the command.
    from.server.rtsp)     torn=1; from_server "rtsp://127.0.0.1:$rtsp/live" ;;
    # Who is too slow for the stream gets fewer frames with `latest`, but whole ones. The grain makes
    # it larger than the buffers, which would otherwise hide what is not read in time.
    from.server.rtsp.slow) torn=1 rest=60 grain=,noise=alls=10:allf=t
                  from_server "rtsp://127.0.0.1:$rtsp/live" latest=yes ;;
    # FFmpeg does not know the time of the first frame, when that is a key frame. Only the first one
    # who comes does not notice it.
    from.server.rtsp.keys) torn=1 keys=1 again=yes; from_server "rtsp://127.0.0.1:$rtsp/live" in.rtsp_transport=tcp ;;
    from.server.rtsp.tcp) torn=1; from_server "rtsp://127.0.0.1:$rtsp/live" in.rtsp_transport=tcp ;;
    from.server.rtmp)     from_server "rtmp://127.0.0.1:$rtmp/live" ;;
    from.server.srt)      torn=1; from_server "srt://127.0.0.1:$srt?streamid=read:live" ;;
    *) bad "there is no such case" ;;
  esac
  case $name in
    from.http* | from.tcp.* | from.udp.late | from.sdp | to.server.rtsp.jpeg) echo "$(grep -c x got) frames" ;;
    from.*) echo "$(grep -c . got) of $(grep -c . want) frames, then$(sed 's/.*message: / /' got.error | tr '\n' ' ' |
      grep . || echo " the end")" ;;
    *)      echo "$frames frames" ;;
  esac
}

one() {
  name=$1
  rm -rf "${work:?}/$name" && mkdir -p "$work/$name" && cd "$work/$name" || exit 1
  local said
  said=$(check) || { echo "$said" | grep "^BAD" | tail -1; exit 1; }
  echo "ok $name: $said"
  rm -rf "${work:?}/$name"
}

if [ "${1:-}" = "--one" ]; then one "$2"; exit; fi
mkdir -p "$work"
cases=${*:-to.tcp to.tcp.slow to.tcp.g to.tcp.hevc to.udp to.rtsp to.rtsp.tcp to.rtmp to.srt to.srt.late to.srt.later
  to.server.rtsp to.server.rtsp.tcp to.server.rtsp.jpeg to.server.rtmp to.server.srt
  from.tcp from.udp from.udp.late from.sdp from.rtmp from.rtsp from.srt from.http from.http.raw
  from.tcp.raw from.tcp.raw.rate from.tcp.jpeg from.tcp.mjpeg
  from.server.rtsp from.server.rtsp.tcp from.server.rtsp.keys from.server.rtsp.slow from.server.rtmp from.server.srt}
[ "$sync" != -vsync ] || cases=$(printf '%s\n' $cases | grep -v '^from.tcp.jpeg$')
[ -n "${MEDIAMTX:-}" ] || cases=$(printf '%s\n' $cases | grep -v server)
ffmpeg -hide_banner -protocols 2>/dev/null | grep -qw srt || cases=$(printf '%s\n' $cases | grep -v 'srt')
printf '%s\n' $cases | xargs -P "${JOBS:-4}" -n 1 "$0" --one | sort | tee "$work/result"
echo "$(grep -c '^ok' "$work/result") ok, $(grep -vc '^ok' "$work/result") not"
! grep -vq '^ok' "$work/result"
