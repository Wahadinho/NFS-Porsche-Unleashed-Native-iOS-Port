#!/bin/sh
# Full rebuild of the game code from the community-patched nfs5.exe + nfs5.dll:
#   recompile nfs5.dll -> run its DllMain on nfs5.exe (patches) -> synthesize relocations from
#   Porsche.exe -> discover -> generate C -> compile.  Output in build/ (derived from EA's and the
#   patch author's code: never commit or distribute).
# Run again after changing nfs5.ini (nfs5.dll patches the game according to it).
set -e
cd "$(dirname "$0")/.."
PY=tools/venv/bin/python
GAME="NFS PU/Need For Speed - Porsche Unleashed"
CFLAGS="-O2 -frounding-math -ffp-contract=off -Wall -Wno-unused-label -Wno-unused-variable -Wno-unused-function"

compile_dir() {   # gen_dir obj_dir
  rm -rf "$2"; mkdir -p "$2"; cp recomp/include/functable.h "$1/"
  n=0
  for f in "$1"/*.c; do
    clang $CFLAGS -c -I recomp/include -I "$1" -o "$2/$(basename "$f" .c).o" "$f" 2>>"$2/errors.log" &
    n=$((n + 1)); [ $((n % 12)) = 0 ] && wait
  done
  wait
  if [ -s "$2/errors.log" ]; then echo "COMPILER DIAGNOSTICS in $1:"; head -20 "$2/errors.log"; exit 1; fi
}

echo "== Porsche.exe discovery (reference for nfs5.exe)"
[ -f recomp/discovered.json ] || $PY recomp/discover.py "$GAME/Porsche.exe" ghidra/functions.tsv recomp/discovered.json >/dev/null

echo "== nfs5.dll"
$PY recomp/discover.py "$GAME/nfs5.dll" - build/nfs5dll.json | grep -E "must be|functions:"
rm -rf build/gen_nfs5dll; $PY recomp/gen.py "$GAME/nfs5.dll" build/nfs5dll.json build/gen_nfs5dll nfs5dll | grep -E "cycles"
compile_dir build/gen_nfs5dll build/obj_nfs5dll

echo "== extracting nfs5.dll's patches (needs a runtime build that contains nfs5.dll)"
[ -x build/nfspu ] || runtime/build.sh
mkdir -p build/patches
NFS_EXE=nfs5.exe NFS_EXTRACT_PATCHES=build/patches/nfs5.bin NFS_LOGFILE=1 build/nfspu "$GAME" 2>/dev/null || true
[ -s build/patches/nfs5.bin ] || { echo "patch extraction failed (see ~/Library/Logs/nfspu.log)"; exit 1; }

echo "== relocations and entry points for nfs5.exe"
SRC_DISCOVERED=recomp/discovered.json GHIDRA_TSV=ghidra/functions.tsv \
  $PY recomp/synth_relocs.py "$GAME/Porsche.exe" "$GAME/nfs5.exe" build/nfs5_relocs.json build/patches/nfs5.bin | tail -3
$PY recomp/nfs5_seeds.py "$GAME" build/patches/nfs5.bin build/nfs5_relocs_functions.tsv build/nfs5_patch_returns.txt

echo "== nfs5.exe"
export NFS_RELOCS=build/nfs5_relocs.json NFS_PATCH_OVERLAY=build/patches/nfs5.bin NFS_EXTERNAL=10000000-10009000 \
       NFS_SECONDARY_SEEDS=build/nfs5_patch_returns.txt
$PY recomp/discover.py "$GAME/nfs5.exe" build/nfs5_relocs_functions.tsv build/nfs5_discovered.json | grep -E "must be|functions:"
rm -rf build/gen_nfs5; $PY recomp/gen.py "$GAME/nfs5.exe" build/nfs5_discovered.json build/gen_nfs5 main | grep -E "cycles"
$PY recomp/embed_patches.py build/patches/nfs5.bin build/gen_nfs5/patch_check.c
compile_dir build/gen_nfs5 build/obj_nfs5
unset NFS_RELOCS NFS_PATCH_OVERLAY NFS_EXTERNAL NFS_SECONDARY_SEEDS

echo "== runtime"
runtime/build.sh
