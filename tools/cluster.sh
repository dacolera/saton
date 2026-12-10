#!/bin/bash
# Groups the discs of a sweep that did not end ok by a signature of how
# they failed, biggest group first, so that one cause that stops many
# discs shows up as one line.
#
#   tools/cluster.sh [--coarse] [--show N] SWEEP_DIR
#
# SWEEP_DIR is the --out of tools/sweep.sh (or the run folder of
# tools/regress.sh). The signature is:
#   anomaly         its kind, the CPU and the PC rounded down to 16 bytes
#   black, frozen,  the master PC rounded down to 16 bytes, the drive
#   hang            (reading or idle), the last CD command other than Get
#                   Status and the last SMPC command other than INTBACK
#                   (both are asked all the time)
#   needs           what the disc needs
# --coarse leaves the PC out, to group by kind and devices only.
# --show N lists up to N discs of each group (5 by default).
set -u
coarse=0 show=5 dir=""
while [ $# -gt 0 ]; do
    case $1 in
        --coarse) coarse=1 ;;
        --show) show=$2; shift ;;
        *) dir=$1 ;;
    esac
    shift
done
if [ -z "$dir" ] || [ ! -d "$dir/games" ]; then
    awk 'NR > 1 && !/^#/ { exit } NR > 1 { sub(/^# ?/, ""); print }' "$0"
    exit 1
fi

field() { grep -o "\"$1\": \"[^\"]*\"" <<<"$2" | head -1 | cut -d'"' -f4; }

for g in "$dir"/games/*/; do
    [ -f "$g/result.tsv" ] || continue
    IFS=$'\t' read -r name result _ _ detail <"$g/result.tsv"
    [ "$result" = ok ] && continue
    json=$(cat "$g/answer.json" 2>/dev/null)
    pc=$(grep -o '"master": {"pc": "[0-9A-F]*"' <<<"$json" | grep -o '[0-9A-F]\{8\}')
    status=$(grep -o '"cd": {"status": "[0-9A-F]*"' <<<"$json" | grep -o '[0-9A-F]\{2\}"' | tr -d '"')
    lastcmd=$(grep -o '"cd": {[^}]*' <<<"$json" | grep -o '"last_command": "[0-9A-F]*"' | cut -d'"' -f4)
    comreg=$(grep -o '"smpc": {[^}]*' <<<"$json" | grep -o '"last_command": "[0-9A-F]*"' | cut -d'"' -f4)
    case $result in
        anomaly)
            case $detail in
                *illegal*) kind=illegal ;;
                *"no interrupt"*) kind=no-interrupt ;;
                *outside*|*memory*) kind=outside ;;
                *) kind=other ;;
            esac
            cpu=${detail%% *}
            at=$(grep -o '[0-9A-F]\{8\}' <<<"$detail" | tail -1)
            sig="anomaly $kind $cpu"
            [ "$coarse" = 0 ] && [ -n "$at" ] && sig="$sig $(printf '%08X' $(( 0x$at & ~15 )))"
            ;;
        needs)
            sig="needs ${detail%%;*}"; sig=${sig/needs needs/needs}
            ;;
        *)
            # drive status: the low nibble is the state, 3 play, 4 seek, 5 scan
            case $(( 0x${status:-0} & 15 )) in 3|4|5) drive=reading ;; *) drive=idle ;; esac
            sig="$result cd=$drive last=${lastcmd:-?} smpc=${comreg:-?}"
            [ "$coarse" = 0 ] && [ -n "$pc" ] && sig="$sig pc=$(printf '%08X' $(( 0x$pc & ~15 )))"
            ;;
    esac
    printf '%s\t%s\n' "$sig" "$name"
done | sort | awk -F'\t' -v show="$show" '
    { n[$1]++; if (n[$1] <= show) list[$1] = list[$1] "\001      " $2 }
    END { for (s in n) printf "%d\t%s%s\n", n[s], s, list[s] }' |
    sort -t$'\t' -k1,1nr -k2 | sed 's/^\([0-9]*\)\t/\1  /' | tr '\001' '\n'
