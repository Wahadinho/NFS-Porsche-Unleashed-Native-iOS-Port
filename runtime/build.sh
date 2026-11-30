#!/bin/sh
# Link the runtime with the recompiled game objects (build/obj from recomp/build.sh).
set -e
cd "$(dirname "$0")/.."
CFLAGS="-O2 -g -frounding-math -ffp-contract=off -Wall -Wno-unused-function -Wno-unused-variable"
rm -rf build/rt; mkdir -p build/rt
for f in runtime/*.c; do
  clang $CFLAGS -c -I recomp/include -I runtime -I /opt/homebrew/opt/sdl3/include -o build/rt/$(basename $f .c).o $f &
done
for f in runtime/*.m; do
  clang -O2 -g -fobjc-arc -Wall -Wno-unused-function -Wno-unused-variable -c -I runtime -I /opt/homebrew/opt/sdl3/include -o build/rt/$(basename $f .m)_m.o $f &
done
wait
clang -o build/nfspu build/rt/*.o build/obj_nfs5/*.o build/obj_glide/*.o build/obj_nfs5dll/*.o -framework OpenGL -framework Metal -framework QuartzCore -framework Foundation -framework IOKit -framework CoreFoundation -framework CoreText -framework CoreGraphics -lobjc -L/opt/homebrew/opt/sdl3/lib -lSDL3 -Wl,-rpath,/opt/homebrew/opt/sdl3/lib
echo "built build/nfspu"
