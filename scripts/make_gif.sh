#!/bin/sh
# make_gif.sh - build docs/media/demo.gif, the README's hero GIF, from the
# frames tools/record_gif.mjs captured of the dashboard replaying the QNX
# recording (www/recordings/demo.json).
#
#   node tools/record_gif.mjs <chrome> build/gif 75
#   scripts/make_gif.sh [build/gif] [docs/media/demo.gif]
#
# Real time, not sped up: the process faults, the shove and the malicious AI
# (7.0 s to 36.4 s of the recording), then the closing caption (69.8 s on).
# Needs ffmpeg.
#
# SPDX-License-Identifier: Apache-2.0
set -e
IN=${1:-build/gif}
OUT=${2:-docs/media/demo.gif}
mkdir -p "$(dirname "$OUT")"
ffmpeg -v error -y -f concat -safe 0 -i "$IN/frames.txt" -filter_complex "\
[0:v]split[a][b];\
[a]trim=7.0:36.4,setpts=PTS-STARTPTS[s1];\
[b]trim=69.8:73.3,setpts=PTS-STARTPTS[s2];\
[s1][s2]concat=n=2:v=1,crop=1280:720:0:0,fps=10,scale=880:-1:flags=lanczos,split[c][d];\
[c]palettegen=max_colors=96:stats_mode=diff[p];\
[d][p]paletteuse=dither=none:diff_mode=rectangle" "$OUT"
ls -l "$OUT"
