#!/bin/bash
# Opens a Saturn disc in Saton, full screen: the command a front end (Steam,
# ES-DE) runs with the disc as its first argument; more arguments go to
# saton (--aspect fill stretches over the whole screen). Holding Select and
# Start for a second quits. The output of the last run goes to logs/last.log.
here=$(dirname "$(readlink -f "$0")")
mkdir -p "$here/logs"
exec "$here/saton" --bios "$here/bios.bin" --disc "$1" --fullscreen "${@:2}" >"$here/logs/last.log" 2>&1
