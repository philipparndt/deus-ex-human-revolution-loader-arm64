#!/bin/bash
# Save sets for bot runs: copies of the game's Steam save folder, kept outside
# the repository (they are the player's saves), one per place in the game.
#
#   tools/savesets.sh save NAME        current saves -> set NAME (the newest save is what "continue" loads)
#   tools/savesets.sh list             sets with their newest save
#   tools/savesets.sh run SCRIPT MINUTES [NAME...]
#                                      one bot run per set (all sets without names), output in
#                                      autoplay-out/sets-<time>/<name>
#
# A single set: SAVESET=NAME tools/autoplay.sh SCRIPT RUNS MINUTES. The player's
# own saves are restored after every run either way.
set -u
cd "$(dirname "$0")/.."
SETS=${DXH_SAVESETS:-$HOME/Library/Application Support/dxhost/savesets}
SAVES=$(ls -d "$HOME/Library/Application Support/Steam/userdata/"*/238010/remote 2>/dev/null | head -1)

case "${1:-}" in
save)
    NAME=${2:?name}
    [ -n "$SAVES" ] || { echo "no Steam save folder found"; exit 1; }
    if pgrep -x dxhost >/dev/null; then echo "the game is running: quit it first (its saves may be incomplete)"; exit 1; fi
    mkdir -p "$SETS"
    rm -rf "$SETS/$NAME" && cp -Rp "$SAVES" "$SETS/$NAME"
    echo "saved set $NAME ($(ls "$SETS/$NAME" | grep -c '^GAME') saves)"
    ;;
list)
    [ -d "$SETS" ] || { echo "no save sets yet (tools/savesets.sh save NAME)"; exit 0; }
    for d in "$SETS"/*/; do
        [ -f "$d/saveindex" ] || continue
        NEWEST=$(ls -t "$d" | grep '^GAME' | head -1)
        echo "$(basename "$d"): newest $NEWEST, $(date -r "$d/$NEWEST" '+%Y-%m-%d %H:%M')"
    done
    ;;
run)
    SCRIPT=${2:?script}
    MINUTES=${3:?minutes}
    shift 3
    NAMES=("$@")
    if [ ${#NAMES[@]} -eq 0 ]; then
        for d in "$SETS"/*/; do [ -f "$d/saveindex" ] && NAMES+=("$(basename "$d")"); done
    fi
    OUT=autoplay-out/sets-$(date +%Y%m%d-%H%M%S)
    for n in "${NAMES[@]}"; do
        echo "== $n"
        SAVESET=$n tools/autoplay.sh "$SCRIPT" 1 "$MINUTES" "$OUT/$n"
    done
    for n in "${NAMES[@]}"; do sed "s/^/$n: /" "$OUT/$n/summary.txt" 2>/dev/null; done >"$OUT/summary.txt"
    echo "summary: $OUT/summary.txt"
    ;;
*)
    sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
    ;;
esac
