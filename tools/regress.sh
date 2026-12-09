#!/bin/bash
# Checks a build against the baseline: the result every disc of the game
# library had the last time the whole library was swept (tests/baseline.tsv).
#
#   tools/regress.sh --bios FILE [--out DIR] [--jobs N] [--all] [--update]
#                    [--baseline FILE] [--minutes N] FOLDER
#
# By default only the discs that were ok in the baseline run, for the
# number of minutes the baseline was made with. A disc that was ok and is
# not any more is run a second time; when it fails again it is a
# regression, otherwise it is reported as unsteady. The exit status is 1
# when there was a regression.
#
# --all runs every disc of the baseline, and also reports the ones that
# got better and the other changes.
# --update writes the results of this run into the baseline, together
# with the commit the build came from. Use it with --all after a change
# that was checked and accepted, so the next check starts from there.
#
# Discs of the baseline the folder does not have are counted and left out.
# With no baseline yet, --all --update makes one from every disc of the
# folder, run for --minutes minutes (3 when not given).
set -u

root=$(cd "$(dirname "$0")/.." && pwd)
bios="" minutes="" out="$root/build/regress" jobs=$(( $(nproc) / 2 )) all="" update="" folder=""
baseline="$root/tests/baseline.tsv"
while [ $# -gt 0 ]; do
    case $1 in
        --bios) bios=$2; shift ;;
        --out) out=$2; shift ;;
        --jobs) jobs=$2; shift ;;
        --baseline) baseline=$2; shift ;;
        --minutes) minutes=$2; shift ;;
        --all) all=1 ;;
        --update) update=1 ;;
        *) folder=$1 ;;
    esac
    shift
done
if [ -z "$bios" ] || [ -z "$folder" ]; then
    sed -n 2,23p "$0" | sed 's/^# \{0,1\}//'
    exit 1
fi
rm -rf "$out"; mkdir -p "$out"
if [ ! -f "$baseline" ]; then
    if [ -z "$all" ] || [ -z "$update" ]; then
        echo "no baseline: $baseline (make one with --all --update)"; exit 1
    fi
    # a first baseline: every disc of the folder, with no result yet
    find "$folder" -maxdepth 1 -type f \( -iname '*.chd' -o -iname '*.cue' -o -iname '*.iso' \) |
        sed 's|.*/||; s|\.[^.]*$||' | sort | awk '{ print $0 "\tnone" }' >"$out/first.tsv"
    { echo "# minutes ${minutes:-3}"; cat "$out/first.tsv"; } >"$baseline"
fi
[ -n "$minutes" ] || minutes=$(sed -n 's/^# minutes \([0-9]*\)$/\1/p' "$baseline")
minutes=${minutes:-3}

# what is run: the discs of the baseline the folder has
want="$out/want.tsv"
if [ -n "$all" ]; then
    grep -v '^#' "$baseline" >"$out/base.tsv"
else
    awk -F'\t' '!/^#/ && $2 == "ok"' "$baseline" >"$out/base.tsv"
fi
missing=0
: >"$want"
declare -A have
while IFS= read -r -d '' f; do
    b=${f##*/}; have[${b%.*}]=1
done < <(find "$folder" -maxdepth 1 -type f \( -iname '*.chd' -o -iname '*.cue' -o -iname '*.iso' \) -print0)
while IFS=$'\t' read -r name result; do
    if [ -n "${have[$name]:-}" ]; then
        printf '%s\t%s\n' "$name" "$result" >>"$want"
    else
        missing=$((missing + 1))
    fi
done <"$out/base.tsv"
echo "$(wc -l <"$want") discs, $minutes minutes each, $jobs at a time"

"$root/tools/sweep.sh" --bios "$bios" --out "$out/run" --minutes "$minutes" --jobs "$jobs" \
    --list "$want" "$folder" >"$out/run.log" 2>&1

# disc, result before, result now (none when the disc gave no result)
compare() {
    awk -F'\t' 'NR == FNR { now[$1] = $2; next }
                { printf "%s\t%s\t%s\n", $1, $2, ($1 in now) ? now[$1] : "none" }' "$2" "$1"
}
compare "$want" "$out/run/summary.tsv" >"$out/compare.tsv"

# what fell from ok goes through a second time, to tell a real change from
# one that comes and goes
awk -F'\t' '$2 == "ok" && $3 != "ok"' "$out/compare.tsv" >"$out/fell.tsv"
regressions=0 unsteady=0
: >"$out/again.tsv"
if [ -s "$out/fell.tsv" ]; then
    echo "$(wc -l <"$out/fell.tsv") fell from ok, running them again"
    "$root/tools/sweep.sh" --bios "$bios" --out "$out/again" --minutes "$minutes" --jobs "$jobs" \
        --list "$out/fell.tsv" "$folder" >"$out/again.log" 2>&1
    compare "$out/fell.tsv" "$out/again/summary.tsv" >"$out/again.tsv"
    echo
    while IFS=$'\t' read -r name before now; do
        first=$(awk -F'\t' -v n="$name" '$1 == n { print $3 }' "$out/compare.tsv")
        if [ "$now" = ok ]; then
            unsteady=$((unsteady + 1))
            echo "unsteady    $name: $first, then ok"
        else
            regressions=$((regressions + 1))
            echo "REGRESSION  $name: ok -> $first, then $now"
        fi
    done <"$out/again.tsv"
fi

if [ -n "$all" ]; then
    echo
    awk -F'\t' '$2 != "ok" && $3 == "ok" { print "better      " $1 ": " $2 " -> ok" }' "$out/compare.tsv"
    awk -F'\t' '$2 != "ok" && $3 != "ok" && $2 != $3 { print "changed     " $1 ": " $2 " -> " $3 }' "$out/compare.tsv"
    echo
    echo "now:"
    cut -f3 "$out/compare.tsv" | sort | uniq -c | sort -rn
fi

echo
echo "$regressions regressions, $unsteady unsteady, $missing discs of the baseline not in the folder"
echo "pictures and logs in $out"

if [ -n "$update" ]; then
    commit=$(git -C "$root" rev-parse --short HEAD 2>/dev/null || echo unknown)
    dirty=$(git -C "$root" status --porcelain --untracked-files=no -- src 2>/dev/null | head -1)
    [ -n "$dirty" ] && commit="$commit (with local changes)"
    # the discs that ran take their result from the second run when there
    # was one, the others keep the result they had
    awk -F'\t' 'FILENAME == ARGV[1] { now[$1] = $3; next }
                FILENAME == ARGV[2] { if ($3 != "none") now[$1] = $3; next }
                { if (($1 in now) && now[$1] != "none") $2 = now[$1]; print $1 "\t" $2 }' \
        "$out/compare.tsv" "$out/again.tsv" "$out/base.tsv" >"$out/baseline.new"
    # with only the ok discs run, the others keep their line as it was
    [ -n "$all" ] || awk -F'\t' '!/^#/ && $2 != "ok"' "$baseline" >>"$out/baseline.new"
    {
        echo "# Result of every disc of the game library, see tools/regress.sh"
        echo "# build $commit"
        echo "# minutes $minutes"
        sort "$out/baseline.new"
    } >"$baseline"
    echo "baseline updated from $commit"
fi

[ "$regressions" = 0 ]
