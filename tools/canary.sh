#!/bin/bash
# Runs the canary suite (tests/canary_list.txt: 32 discs that together
# reach most of the hardware) all at once, one disc per thread, and
# checks it against tests/canary_baseline.tsv: the result of every disc
# and a hash of every picture the sweep takes (one each 30 seconds of
# emulated time, so the same build takes the same pictures; the console
# clock is held at a fixed date for that, see SATON_DATE).
#
#   tools/canary.sh --bios FILE --out DIR [--jobs N] [--ref DIR] [--update] FOLDER
#
# A disc that was ok and is not is a regression; a disc whose pictures
# changed is reported with the first picture that differs, to be looked
# at (with --ref, the folder where the baseline pictures were kept).
# --update writes this run as the new baseline, and with --ref keeps its
# pictures there.
#
# Exit status: 0 nothing changed or only for the better, 1 regressions,
# 3 pictures changed and nothing regressed.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
list="$root/tests/canary_list.txt"
baseline="$root/tests/canary_baseline.tsv"
bios="" out="" folder="" ref="" update=0 jobs=$(nproc) minutes=3

while [ $# -gt 0 ]; do
    case $1 in
        --bios) bios=$2; shift ;;
        --out) out=$2; shift ;;
        --jobs) jobs=$2; shift ;;
        --ref) ref=$2; shift ;;
        --update) update=1 ;;
        *) folder=$1 ;;
    esac
    shift
done
if [ -z "$bios" ] || [ -z "$out" ] || [ -z "$folder" ]; then
    awk 'NR > 1 && !/^#/ { exit } NR > 1 { sub(/^# ?/, ""); print }' "$0"
    exit 1
fi

# the console clock held still, so that two runs see the same date
export SATON_DATE="${SATON_DATE:-1998-06-15 12:00:00}"
rm -rf "$out"
"$root/tools/sweep.sh" --bios "$bios" --out "$out" --list "$list" --minutes "$minutes" \
    --jobs "$jobs" "$folder" >"$out.log" 2>&1
mv "$out.log" "$out/sweep.log"

# one line per disc: name, result, frame, picture:hash,...
while IFS=$'\t' read -r name result frame _; do
    dir="$out/games/$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_')"
    hashes=""
    for p in "$dir"/t[0-9]*.png; do
        [ -f "$p" ] || continue
        h=$(sha256sum "$p" | cut -c1-16)
        b=${p##*/}
        hashes="${hashes:+$hashes,}${b%.png}:$h"
    done
    printf '%s\t%s\t%s\t%s\n' "$name" "$result" "$frame" "$hashes"
done <"$out/summary.tsv" >"$out/canary.tsv"

missing=$(grep -v '^#' "$list" | cut -f1 | grep -cvxF -f <(cut -f1 "$out/canary.tsv"))
[ "$missing" -gt 0 ] && echo "$missing discs of the list are not in $folder"

if [ "$update" = 1 ]; then
    build=$(git -C "$root" rev-parse --short HEAD 2>/dev/null)
    { echo "# Canary suite results, see tools/canary.sh"
      echo "# build $build"
      echo "# minutes $minutes"
      cat "$out/canary.tsv"; } >"$baseline"
    if [ -n "$ref" ]; then
        rm -rf "$ref"; mkdir -p "$ref"
        cp -r "$out/games" "$ref/"
    fi
    echo "baseline written: $(wc -l <"$out/canary.tsv") discs"
    cut -f2 "$out/canary.tsv" | sort | uniq -c | sort -rn
    exit 0
fi

[ -f "$baseline" ] || { echo "no baseline: $baseline (make one with --update)"; exit 1; }
worse=0 changed=0 better=0 same=0
while IFS=$'\t' read -r name result frame hashes; do
    old=$(awk -F'\t' -v n="$name" '!/^#/ && $1 == n' "$baseline")
    if [ -z "$old" ]; then
        echo "new        $name: $result"; continue
    fi
    oresult=$(cut -f2 <<<"$old") ohashes=$(cut -f4 <<<"$old")
    if [ "$result" != "$oresult" ]; then
        if [ "$oresult" = ok ]; then
            worse=$((worse + 1)); echo "REGRESSION $name: ok -> $result (frame $frame)"
        elif [ "$result" = ok ]; then
            better=$((better + 1)); echo "better     $name: $oresult -> ok"
        else
            changed=$((changed + 1)); echo "changed    $name: $oresult -> $result (frame $frame)"
        fi
    elif [ "$hashes" != "$ohashes" ]; then
        changed=$((changed + 1))
        first=$(paste -d'\n' <(tr ',' '\n' <<<"$hashes") <(tr ',' '\n' <<<"$ohashes") |
            paste - - | awk '$1 != $2 { split($1, a, ":"); print a[1]; exit }')
        dir="games/$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_')"
        echo "pictures   $name: differ from $first on ($out/$dir/$first.png${ref:+ vs $ref/$dir/$first.png})"
    else
        same=$((same + 1))
    fi
done <"$out/canary.tsv"
echo
echo "$same same, $better better, $changed changed, $worse regressions"
[ "$worse" -gt 0 ] && exit 1
[ "$changed" -gt 0 ] && exit 3
exit 0
