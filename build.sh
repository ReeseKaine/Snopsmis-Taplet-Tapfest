#!/bin/bash
# build.sh -- Linux build of Snopsmis-Taplet-Tapfest. Output: build/linux/Snopsmis-Taplet-Tapfest (the game), Snopsmis-Launcher
# Needs: g++ 13, the dynarmic build in ~/tsto-build/dynarmic-linux (see README-dev).
set -e
cd "$(dirname "$0")"
DYN=third_party/dynarmic
DB=$HOME/tsto-build/dynarmic-linux
OUT=build/linux
mkdir -p $OUT
OBJ=$HOME/tsto-build/obj-linux
mkdir -p $OBJ
INC="-Isrc -Ithird_party/sdl3-linux/include -Ithird_party/zlib -I$DYN/src -I$DYN/externals/mcl/include -I$DB/src"
FLAGS="-std=c++20 -O2 -g -Wall -Wno-unused-function -Wno-unused-variable -fno-strict-aliasing"
objs=""
pids=""
# the game, plus the launcher's zip reader (DLC packages: dlc_cache.cpp)
for f in src/*.cpp src/launcher/zipread.cpp src/launcher/fsutil.cpp; do
    o=$OBJ/$(basename ${f%.cpp}).o
    objs="$objs $o"
    if [ ! -f $o ] || [ $f -nt $o ] || [ src/host.h -nt $o ] || [ src/cpu.h -nt $o ] || [ src/jni.h -nt $o ] || [ src/elf.h -nt $o ]; then
        g++ $FLAGS $INC -c $f -o $o &
        pids="$pids $!"
    fi
done
# zlib (C)
for f in third_party/zlib/{adler32,compress,crc32,deflate,infback,inffast,inflate,inftrees,trees,uncompr,zutil}.c; do
    o=$OBJ/z_$(basename ${f%.c}).o
    objs="$objs $o"
    if [ ! -f $o ]; then gcc -O2 -c $f -o $o & pids="$pids $!"; fi
done
fail=0
for p in $pids; do wait $p || fail=1; done
[ $fail = 0 ] || { echo "compile failed"; exit 1; }
g++ -o $OUT/Snopsmis-Taplet-Tapfest $objs $DB/src/dynarmic/libdynarmic.a $DB/externals/mcl/src/libmcl.a \
    $DB/externals/zydis/libZydis.a $DB/externals/zydis/zycore/libZycore.a $DB/externals/fmt/libfmt.a \
    -Lthird_party/sdl3-linux/lib -lSDL3 -Wl,-rpath,'$ORIGIN' -lpthread -ldl \
    -static-libstdc++ -static-libgcc -Wl,-Bstatic -latomic -Wl,-Bdynamic   # runs on other distributions
cp -a third_party/sdl3-linux/lib/libSDL3.so* $OUT/
echo "built $OUT/Snopsmis-Taplet-Tapfest"

# the launcher (savegames, APK import, DLC download): plain SDL3, no dynarmic
LOBJ=$OBJ/launcher
mkdir -p $LOBJ
lobjs=""
pids=""
for f in src/launcher/*.cpp; do
    o=$LOBJ/$(basename ${f%.cpp}).o
    lobjs="$lobjs $o"
    newer=0
    for h in src/launcher/*.h src/proto.h; do [ $h -nt $o ] && newer=1; done
    if [ ! -f $o ] || [ $f -nt $o ] || [ $newer = 1 ]; then
        g++ $FLAGS -Isrc -Isrc/launcher -Ithird_party/stb -Ithird_party/sdl3-linux/include -Ithird_party/zlib -c $f -o $o &
        pids="$pids $!"
    fi
done
fail=0
for p in $pids; do wait $p || fail=1; done
[ $fail = 0 ] || { echo "launcher compile failed"; exit 1; }
g++ -o $OUT/Snopsmis-Launcher $lobjs $OBJ/z_*.o -Lthird_party/sdl3-linux/lib -lSDL3 -Wl,-rpath,'$ORIGIN' -lpthread -static-libstdc++ -static-libgcc
mkdir -p $OUT/fonts
cp -a third_party/fonts/DejaVuSans.ttf third_party/fonts/DejaVuSans-Bold.ttf third_party/fonts/DejaVu-LICENSE.txt $OUT/fonts/
echo "built $OUT/Snopsmis-Launcher"
rm -f $OUT/tsto $OUT/tsto-launcher   # (the names before 2026-12-28)

# README and licences
mkdir -p $OUT/licenses
L=third_party/dynarmic/externals
cp -a LICENSE $OUT/licenses/snopsmis-taplet-tapfest.txt   # the port's own code (MIT)
cp -a third_party/dynarmic/LICENSE.txt $OUT/licenses/dynarmic.txt
cp -a $L/fmt/LICENSE $OUT/licenses/fmt.txt
cp -a $L/mcl/LICENSE $OUT/licenses/mcl.txt
cp -a $L/xbyak/COPYRIGHT $OUT/licenses/xbyak.txt
cp -a $L/zydis/LICENSE $OUT/licenses/zydis.txt
cp -a $L/zycore/LICENSE $OUT/licenses/zycore.txt
cp -a $L/robin-map/LICENSE $OUT/licenses/robin-map.txt
cp -a third_party/zlib/LICENSE $OUT/licenses/zlib.txt
cp -a $(ls third_party/sdl3-linux/share/licenses/SDL3/LICENSE.txt 2>/dev/null || echo third_party/sdl3-win/share/licenses/SDL3/LICENSE.txt) $OUT/licenses/SDL3.txt
cp -a third_party/fonts/DejaVu-LICENSE.txt $OUT/licenses/DejaVu-fonts.txt
cp -a dist/README.txt $OUT/README.txt
