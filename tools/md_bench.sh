#!/bin/zsh
# Mankind Divided playback benchmark: starts the game, replays a recorded input file
# (menus, loading the save, playing; see DX64_INPUT_REC in src/host64/input.c),
# summarizes the frame times from a point of the recording on and quits.
#
#   tools/md_bench.sh <name> [ENV=VALUE ...]
#
#   MD_BENCH_INPUT  recording (default autoplay-out/md-run2-trim.input)
#   MD_BENCH_FROM   seconds into the recording where the measurement starts (default 136)
#
# Output: autoplay-out/bench/<name>.log (game log), <name>.spikes (long-frame samples),
# one summary line appended to autoplay-out/bench/results.txt.
set -u
name=$1; shift
root=${0:A:h:h}
out=$root/autoplay-out/bench
mkdir -p $out
app="$HOME/Library/Application Support/Steam/steamapps/common/Deus Ex Mankind Divided/Deus Ex Mankind Divided.app"
input=${MD_BENCH_INPUT:-$root/autoplay-out/md-run2-trim.input}
pkill -f build/arm64-x64/dxhost64 && sleep 2
cd $root
env "$@" DX64_INPUT_PLAY=$input DX64_INPUT_BENCH=${MD_BENCH_FROM:-136} DX64_INPUT_EXIT=1 \
    DX64_PROF=5 DX64_SPIKES=$out/$name.spikes \
    build/arm64-x64/dxhost64 "$app" -ApplePersistenceIgnoreState YES > $out/$name.log 2>&1
echo "$name $* : $(grep '^bench:' $out/$name.log)" | tee -a $out/results.txt
