#!/bin/bash
# Runs the program of `examples/relay` as it is, only with a test picture in the place of the
# camera, and sends its stream to an RTSP server (the `ffmpeg` command as one).
#
#     EMELA=/path/to/emela check/relay/run.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
work=$here/target
mkdir -p "$work/src"
sed -e 's|\.\./\.\./|../../../|' "$root/examples/relay/Pome.toml" >"$work/Pome.toml"
sed -e 's|Camera("/dev/video0")|Device("lavfi", "testsrc2=size=640x480:rate=30:duration=4,realtime")|' \
  -e 's|{Camera, |{Device, |' "$root/examples/relay/src/main.emel" >"$work/src/main.emel"
diff "$root/examples/relay/src/main.emel" "$work/src/main.emel" | grep '^>' || true

cd "$work"
"${EMELA:-emela}" pome install >/dev/null
EMELA_CC_ARGS="$("$root/flags.sh" ffmpeg opencv) ${CFLAGS:-}" "${EMELA:-emela}" build --target native --out-dir native .

# Each line is the time of a packet in the stream, and the time when it came.
ffprobe -loglevel error -rtsp_flags listen -listen_timeout 20 -i rtsp://localhost:8554/live -show_entries \
  stream=codec_name,width,height:packet=pts_time -of csv | python3 -uc '
import sys, time
for line in sys.stdin: print(line.strip(), time.time(), flush=True)' >packets &
server=$!
sleep 1.5
start=$(python3 -c 'import time; print(time.time())')
EMELA_LEAK_CHECK=1 ./native/main
end=$(python3 -c 'import time; print(time.time())')
wait $server || true
python3 - "$start" "$end" <<'P'
import sys
start, end = map(float, sys.argv[1:])
rows = [l.split() for l in open("packets")]
packets = [(r[0].split(",")[1], float(r[1])) for r in rows if r[0].startswith("packet,")]
# The first ones of an RTSP stream can come before it has told its times.
times = [(float(at), came) for at, came in packets if at != "N/A"]
stream = [r[0] for r in rows if r[0].startswith("stream,")]
late = [came - at for at, came in times]
least = min(late)
print(f"{len(packets)} of 120 frames came ({len(packets) - len(times)} without a time), {stream[0] if stream else 'no stream'}, the program ran {end - start:.2f} s")
print("later than the fastest one, in ms: median %.0f, most %.0f, the last five %s" % (
    sorted(late)[len(late) // 2] * 1000 - least * 1000, (max(late) - least) * 1000,
    " ".join("%.0f" % ((x - least) * 1000) for x in late[-5:])))
steps = [b[0] - a[0] for a, b in zip(times, times[1:])]
print("steps between the times, in ms: %.1f to %.1f" % (min(steps) * 1000, max(steps) * 1000))
sys.exit(len(packets) != 120)
P
