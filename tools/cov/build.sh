#!/bin/sh
# Coverage build: build/gen_nfs5 with cov_hit() at every function entry (BLOCKS=1: every basic block) -> build/nfspu_cov
set -e
cd "$(dirname "$0")/../.."
rm -rf build/gen_cov build/obj_cov; mkdir -p build/gen_cov build/obj_cov
cp build/gen_nfs5/*.h build/gen_cov/
for f in build/gen_nfs5/*.c; do
  python3 tools/cov/instrument.py "$f" build/gen_cov/$(basename $f)
done
CFLAGS="-O2 -frounding-math -ffp-contract=off -w"
n=0
for f in build/gen_cov/*.c; do
  nice -n 10 clang $CFLAGS -c -I recomp/include -I build/gen_cov -o build/obj_cov/$(basename $f .c).o $f &
  n=$((n + 1)); [ $((n % 4)) = 0 ] && wait
done
clang -O2 -c -o build/obj_cov/zz_cov.o tools/cov/cov.c
wait
[ -d build/rt ] || runtime/build.sh
clang -o build/nfspu_cov build/rt/*.o build/obj_cov/*.o build/obj_glide/*.o build/obj_nfs5dll/*.o -framework OpenGL -framework Metal -framework QuartzCore -framework Foundation -framework IOKit -framework CoreFoundation -framework CoreText -framework CoreGraphics -lobjc -L/opt/homebrew/opt/sdl3/lib -lSDL3 -Wl,-rpath,/opt/homebrew/opt/sdl3/lib
echo "built build/nfspu_cov"
