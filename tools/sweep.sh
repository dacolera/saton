#!/bin/bash
# Runs every disc image in a folder for a few minutes in control mode,
# pressing Start and A now and then, and collects what came out: pictures
# every 30 seconds, the anomalies the watchdog saw, discs that stopped
# drawing frames, and contact sheets of the last pictures (with
# ImageMagick's montage, when it is there).
#
#   tools/sweep.sh --bios FILE --out DIR [--minutes N] [--jobs N] [--match TEXT]
#                  [--list FILE] [--resume] FOLDER
#
# --list runs only the discs named in the first column of FILE (the name
# without folder and extension, as summary.tsv writes it; lines starting
# with # are left out). --resume keeps the discs DIR already has a result
# for, except crashes, and runs only the rest.
#
# DIR/summary.tsv has one line per disc:
#   disc, result, frame reached, wall seconds, anomaly or detail
# results: ok, anomaly (illegal instruction, CPU outside memory, no
# interrupts), hang (no frame finished for a minute), crash (the emulator
# died), black (the last picture is black and has not changed for 10
# seconds or more), frozen (unchanged for the last 30 seconds or more, and
# still unchanged after a press of Down, Left, C and B; a picture those
# move is a menu waiting for a choice and counts as ok),
# needs (whatever happened, the game needs hardware the emulator does not
# have, such as its ROM cartridge).
set -u

SATON="${SWEEP_SATON:-$(cd "$(dirname "$0")/.." && pwd)/build/saton}"

if [ "${1:-}" = "--one" ]; then
    # one disc: --one BIOS OUT MINUTES DISC
    bios=$2 out=$3 minutes=$4 disc=$5
    name=$(basename "$disc"); name=${name%.*}
    dir="$out/games/$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_')"
    if [ -n "${SWEEP_RESUME:-}" ] && [ -f "$dir/result.tsv" ] && [ "$(cut -f2 "$dir/result.tsv")" != crash ]; then
        exit 0
    fi
    rm -rf "$dir"; mkdir -p "$dir"
    start=$(date +%s)
    "$SATON" --bios "$bios" --disc "$disc" --control "$dir" >"$dir/log.txt" 2>&1 &
    pid=$!
    for _ in $(seq 100); do [ -S "$dir/saton.sock" ] && break; sleep 0.1; done

    result=ok detail="" frame=0 json=""
    segs=$((minutes * 2))
    for s in $(seq 1 "$segs"); do
        # 30 seconds: Start and A in turns, then a picture
        # (a button pressed while the BIOS shows its logo opens the
        # console's menu: the first 10 seconds go by untouched)
        cmds=()
        rounds="1 2 3"
        [ "$s" = 1 ] && cmds+=("speed max" "step 600") && rounds="1 2"
        for _ in $rounds; do cmds+=("press start" "step 294" "press a" "step 294"); done
        cmds+=("shot $(printf 't%04d.png' $((s * 30)))")
        # a whole segment goes in one request: with many games run side by
        # side a heavy one takes well over a minute for it, without hanging
        json=$(timeout 300 "$SATON" --send "$dir" "${cmds[@]}" 2>&1)
        rc=$?
        [ -n "$json" ] && printf '%s\n' "$json" >"$dir/answer.json"
        frame=$(printf '%s' "$json" | grep -o '"frame": [0-9]*' | head -1 | grep -o '[0-9]*$')
        if [ $rc = 124 ]; then
            result=hang detail="30 seconds of play did not finish in 5 minutes"; break
        elif ! kill -0 $pid 2>/dev/null; then
            result=crash detail="$(tail -1 "$dir/log.txt")"; break
        elif [ $rc = 2 ]; then
            result=anomaly
            detail=$(printf '%s' "$json" | grep -o '"anomaly": "[^"]*"' | cut -d'"' -f4); break
        elif [ $rc != 0 ]; then
            result=crash detail="no answer (exit $rc)"; break
        fi
    done
    if [ "$result" = ok ]; then
        still=$(printf '%s' "$json" | grep -o '"still_frames": [0-9]*' | grep -o '[0-9]*$')
        # black only when it stays black: a game going round a loop of
        # logo, title and a dark fade in step with the presses (Strikers
        # 1945) is caught on the fade by every picture
        if printf '%s' "$json" | grep -q '"black": true' && [ "${still:-0}" -ge 600 ]; then
            result=black
        elif [ "${still:-0}" -ge 1800 ]; then
            result=frozen detail="picture unchanged for $((still / 60)) seconds"
            # a menu that wants a choice other than Start and A (a name to
            # enter, a team or a language to pick, a turn to play) sits
            # still under the presses: the other buttons tell it from a
            # game that stopped
            probe=$(timeout 120 "$SATON" --send "$dir" "press down" "step 60" "press left" "step 60" \
                "press c" "step 60" "press b" "step 60" "shot menu.png" 2>&1)
            [ -n "$probe" ] && printf '%s\n' "$probe" >"$dir/probe.json"
            moved=$(printf '%s' "$probe" | grep -o '"still_frames": [0-9]*' | grep -o '[0-9]*$')
            if [ -n "$moved" ] && [ "$moved" -lt 240 ]; then
                result=ok detail="menu: still for $((still / 60)) seconds under Start and A, answers the other buttons"
            fi
        fi
    fi
    needs=$(printf '%s' "$json" | grep -o '"needs": "[^"]*"' | cut -d'"' -f4)
    if [ -n "$needs" ] && [ "$result" != crash ]; then
        detail="needs $needs; $result${detail:+: $detail}" result=needs
    fi
    timeout 10 "$SATON" --send "$dir" quit >/dev/null 2>&1
    sleep 0.5
    kill -9 $pid 2>/dev/null
    wait $pid 2>/dev/null
    last=$(ls "$dir"/*.png 2>/dev/null | grep -v anomaly | tail -1)
    [ "$result" = anomaly ] && [ -f "$dir/anomaly.png" ] && last="$dir/anomaly.png"
    [ -n "$last" ] && cp "$last" "$dir/last.png"
    printf '%s\t%s\t%s\t%s\t%s\n' "$name" "$result" "${frame:-0}" "$(( $(date +%s) - start ))" "$detail" \
        >"$dir/result.tsv"
    echo "$result $name"
    exit 0
fi

bios="" out="" list="" minutes=3 jobs=$(( $(nproc) / 2 )) match="" folder=""
while [ $# -gt 0 ]; do
    case $1 in
        --bios) bios=$2; shift ;;
        --out) out=$2; shift ;;
        --minutes) minutes=$2; shift ;;
        --jobs) jobs=$2; shift ;;
        --match) match=$2; shift ;;
        --list) list=$2; shift ;;
        --resume) export SWEEP_RESUME=1 ;;
        *) folder=$1 ;;
    esac
    shift
done
if [ -z "$bios" ] || [ -z "$out" ] || [ -z "$folder" ]; then
    # the comment at the top, whatever its length
    awk 'NR > 1 && !/^#/ { exit } NR > 1 { sub(/^# ?/, ""); print }' "$0"
    exit 1
fi
[ -x "$SATON" ] || { echo "build the emulator first (make)"; exit 1; }
[ -z "$list" ] || [ -f "$list" ] || { echo "no such list: $list"; exit 1; }

# the discs of the list, or all of them when there is none
only_listed() {
    if [ -z "$list" ]; then cat; return; fi
    declare -A want
    local n f b
    while IFS=$'\t' read -r n _; do
        [ -n "$n" ] && [ "${n:0:1}" != "#" ] && want[$n]=1
    done <"$list"
    while IFS= read -r -d '' f; do
        b=${f##*/}; b=${b%.*}
        [ -n "${want[$b]:-}" ] && printf '%s\0' "$f"
    done
}
mkdir -p "$out"
out=$(cd "$out" && pwd)
# a copy of its own, so that rebuilding meanwhile does not disturb the run
cp "$SATON" "$out/saton" || exit 1
export SWEEP_SATON="$out/saton"

find "$folder" -maxdepth 1 -type f \( -iname '*.chd' -o -iname '*.cue' -o -iname '*.iso' \) -print0 |
    sort -z | grep -zi -- "$match" | only_listed |
    xargs -0 -n 1 -P "$jobs" "$0" --one "$bios" "$out" "$minutes"

cat "$out"/games/*/result.tsv 2>/dev/null | sort >"$out/summary.tsv"
echo
cut -f2 "$out/summary.tsv" | sort | uniq -c | sort -rn

if command -v montage >/dev/null; then
    rm -f "$out"/sheet-*.png
    n=0 page=0 args=()
    while IFS=$'\t' read -r name result _; do
        dir="$out/games/$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_')"
        img="$dir/last.png"; [ -f "$img" ] || img="xc:gray20"
        args+=(-label "${name:0:38} [$result]" "$img")
        n=$((n + 1))
        if [ $n = 24 ]; then
            page=$((page + 1))
            montage "${args[@]}" -tile 6x -geometry 320x240+4+4 -pointsize 11 \
                -background gray10 -fill white "$(printf '%s/sheet-%03d.png' "$out" $page)"
            n=0 args=()
        fi
    done <"$out/summary.tsv"
    if [ $n -gt 0 ]; then
        page=$((page + 1))
        montage "${args[@]}" -tile 6x -geometry 320x240+4+4 -pointsize 11 \
            -background gray10 -fill white "$(printf '%s/sheet-%03d.png' "$out" $page)"
    fi
    echo "$page contact sheets in $out"
fi
