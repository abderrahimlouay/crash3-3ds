#!/bin/sh
# Builds build/crash3 (recompiled, when generated/ exists) and build/crash3-interp.
set -e
cd "$(dirname "$0")"
mkdir -p build
flags="-O2 -g -Wall -Wno-parentheses -Wno-unused-function -fno-strict-aliasing -std=gnu11"
sources="src/psx/*.c src/pc/main.c src/pc/raster.c"
gcc $flags $sources src/pc/no_recomp.c -o build/crash3-interp -lm
if [ -e disks/crash3.eu.bin ]; then
    python3 tools/recomp.py disks/crash3.eu.bin generated tools/entries.txt
    for f in generated/*.c; do echo "$f"; done | xargs -P 6 -I{} sh -c "gcc $flags -w -c {} -o build/\$(basename {} .c).o"
    gcc $flags -DVERIFY $sources src/pc/verify.c build/code*.o build/table.o -o build/crash3-verify -lm
    gcc $flags -DSIM $(echo $sources | sed 's|src/pc/raster.c||') src/pc/gpu_sim.c src/n3ds/video.c src/n3ds/texcache.c build/code*.o build/table.o -o build/crash3-sim -lm
    gcc $flags $sources build/code*.o build/table.o -o build/crash3 -lm
fi
