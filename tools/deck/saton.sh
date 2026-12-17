#!/bin/bash
# Opens a Saturn disc in Saton, full screen: the command a front end (Steam,
# ES-DE) runs with the disc as its first argument; more arguments go to
# saton (--aspect fill stretches over the whole screen). Holding Select and
# Start for a second quits; Select with R saves a state, with L loads it,
# with right and left picks the slot. The output of the last run goes to
# logs/last.log.
here=$(dirname "$(readlink -f "$0")")
mkdir -p "$here/logs"
# The output also goes on to our own standard output, never only to the
# log: ES-DE takes the game as over (and starts its screensaver over the
# game) as soon as the pipe it reads that output from is closed.
"$here/saton" --bios "$here/bios.bin" --disc "$1" --fullscreen "${@:2}" 2>&1 | tee "$here/logs/last.log"
exit "${PIPESTATUS[0]}"
