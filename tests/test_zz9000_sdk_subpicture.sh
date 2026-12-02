#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$"
mpeg1="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$.mpg"
mpeg2="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$.vob"
later="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$.later.vob"
jump="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$.jump.vob"
looped="${TMPDIR:-/tmp}/zz9000_sdk_subpicture_test.$$.looped.vob"
trap 'rm -f "$out" "$mpeg1" "$mpeg2" "$later" "$jump" "$looped"' EXIT
ffmpeg -nostdin -loglevel error -y -f lavfi -i 'testsrc2=size=160x120:rate=25:duration=1' -c:v mpeg1video -q:v 4 -an -f mpeg "$mpeg1"
ffmpeg -nostdin -loglevel error -y -f lavfi -i 'testsrc2=size=160x120:rate=25:duration=1' -c:v mpeg2video -pix_fmt yuv420p -an -f vob "$mpeg2"
# The same pictures ten seconds later, appended: one forward PTS jump.
# FFmpeg reports the GOP cut at the join; that is expected.
ffmpeg -nostdin -loglevel error -y -f lavfi -i 'testsrc2=size=160x120:rate=25:duration=1' -c:v mpeg2video -pix_fmt yuv420p -an -output_ts_offset 10 -f vob "$later"
cat "$mpeg2" "$later" > "$jump"
# The same pictures twice: a menu looping back to its first PTS.
cat "$mpeg2" "$mpeg2" > "$looped"
. tests/lib/zz9000_sdk_build.sh
zz9000_sdk_compile "$out" tests/zz9000_sdk_subpicture_test.cpp
"$out" "$mpeg1" "$mpeg2" "$jump" "$looped"
