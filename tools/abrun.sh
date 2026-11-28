#!/bin/sh
# Launch-time A/B on the RP6 (L8): for each value, set the property, relaunch, load the 0:05 Pallet Town save, walk
# a fixed loop and print the frame report.
#   sh tools/abrun.sh <property> <value> [<value> ...]      e.g. sh tools/abrun.sh debug.lgpe.dynubo 0 1 0 1
# A value of - leaves the property empty (the default). Needs debug.lgpe.fps / framecsv set beforehand.
cd "$(dirname "$0")/.." || exit 1
A=$(py -3 -c "import sys; sys.path.insert(0, 'tools'); from dev import tool; print(tool('adb').as_posix())") || exit 1
S=$(py -3 -c "import sys; sys.path.insert(0, 'tools'); from framestats import serial; print(serial(None))")
prop=$1; shift
for v in "$@"; do
    if [ "$v" = "-" ]; then $A -s "$S" shell "setprop $prop \"''\""; else $A -s "$S" shell setprop "$prop" "$v"; fi
    py -3 tools/dev.py launch >/dev/null
    sleep 32
    py -3 tools/dev.py press a wait:4000 a wait:14000 >/dev/null
    sleep 4
    py -3 tools/dev.py press ls=270:2500 ls=0:3000 ls=90:2500 ls=180:3000 ls=270:2500 ls=0:3000 ls=90:2500 ls=180:1500 >/dev/null
    echo "== $prop=$v"
    py -3 tools/framestats.py --last 18 | sed -n 1,5p
done
