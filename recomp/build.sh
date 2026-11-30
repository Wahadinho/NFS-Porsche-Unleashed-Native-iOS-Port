#!/bin/sh
# Full rebuild of the recompiled game code: discovery -> C generation -> objects.
# Output in build/ (derived from the game's code: never commit or distribute).
set -e
cd "$(dirname "$0")/.."
PY=tools/venv/bin/python
EXE="NFS PU/Need For Speed - Porsche Unleashed/Porsche.exe"
$PY recomp/discover.py "$EXE" ghidra/functions.tsv recomp/discovered.json | grep -E "must be|primary|functions:|restarting"
rm -rf build/gen build/obj && mkdir -p build/obj
$PY recomp/gen.py "$EXE" recomp/discovered.json build/gen | grep -E "entries|cycles|unsupported emitted"
cp recomp/include/functable.h build/gen/
CFLAGS="-O2 -frounding-math -ffp-contract=off -Wall -Wno-unused-label -Wno-unused-variable -Wno-unused-function"
ls build/gen/*.c | xargs -P "$(sysctl -n hw.ncpu)" -I{} sh -c \
  'clang '"$CFLAGS"' -c -I recomp/include -I build/gen -o build/obj/$(basename {} .c).o {} 2>>build/obj/errors.log'
if [ -s build/obj/errors.log ]; then echo "COMPILER DIAGNOSTICS:"; head -20 build/obj/errors.log; exit 1; fi
echo "compiled $(ls build/obj/*.o | wc -l | tr -d ' ') objects, no diagnostics"
