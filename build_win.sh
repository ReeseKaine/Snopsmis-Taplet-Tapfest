#!/bin/bash
# build_win.sh -- Windows build of the Tapped Out PC port (cross-compiled from Linux/WSL with
# MinGW-w64). Output: build/win/Snopsmis-Taplet-Tapfest.exe (the game), Snopsmis-Launcher.exe, SDL3.dll, fonts/
# Needs: sudo apt install mingw-w64 cmake ninja-build; SDL3 for Windows in third_party/sdl3-win
# (SDL's official SDL3-devel-*-mingw package, x86_64 part); dynarmic built for Windows in
# ~/tsto-build/dynarmic-win (first run of this script builds it).
# Both programs get a Windows version block and are linked without debug symbols (-s): unsigned
# programs without them are more often flagged by antivirus heuristics (seen with Ghost).
# The manifest sets the process code page to UTF-8 (Windows 10 1903+), so file names with
# accents work through the narrow (char) file functions.
set -e
cd "$(dirname "$0")"
command -v x86_64-w64-mingw32-g++-posix >/dev/null || { echo "MinGW-w64 is missing: sudo apt install mingw-w64"; exit 1; }
CXX=x86_64-w64-mingw32-g++-posix
CC=x86_64-w64-mingw32-gcc-posix
WINDRES=x86_64-w64-mingw32-windres
VERSION=0.1.0
DYN=third_party/dynarmic
GAME=Snopsmis-Taplet-Tapfest      # the game (the loader)
LAUNCHER=Snopsmis-Launcher        # the launcher (double-click this)
DB=$HOME/tsto-build/dynarmic-win
SDL=third_party/sdl3-win
OUT=build/win
OBJ=$HOME/tsto-build/obj-win
mkdir -p $OUT $OBJ $OBJ/launcher

if [ ! -f $DB/src/dynarmic/libdynarmic.a ]; then
    mkdir -p $HOME/tsto-build
    cat > $HOME/tsto-build/mingw.cmake <<'EOF'
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc-posix)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++-posix)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_FIND_ROOT_PATH /usr/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
EOF
    cmake -S $DYN -B $DB -G Ninja -DCMAKE_TOOLCHAIN_FILE=$HOME/tsto-build/mingw.cmake -DCMAKE_BUILD_TYPE=Release \
        -DDYNARMIC_FRONTENDS=A64 -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON -DDYNARMIC_TESTS=OFF \
        -DBoost_INCLUDE_DIR=$HOME/tsto-deps/boost_1_86_0
    ninja -C $DB
fi

# version block + manifest, one resource object per program
resource() {   # name description -> $OBJ/name.res.o
    local name=$1 desc=$2 vc
    vc="$(echo $VERSION | tr . ,),0"
    cat > $OBJ/$name.manifest <<EOF
<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="SnopsmisTapletTapfest.$name" version="$VERSION.0"/>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application><supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/></application>
  </compatibility>
</assembly>
EOF
    {
        [ -f win/tsto.ico ] && echo "1 ICON \"$(pwd)/win/tsto.ico\""
        echo "1 24 \"$OBJ/$name.manifest\""
        echo "1 VERSIONINFO FILEVERSION $vc PRODUCTVERSION $vc FILEOS 0x40004 FILETYPE 1"
        echo 'BEGIN BLOCK "StringFileInfo" BEGIN BLOCK "040904B0" BEGIN'
        echo "  VALUE \"FileDescription\", \"$desc\""
        echo "  VALUE \"FileVersion\", \"$VERSION\""
        echo '  VALUE "ProductName", "Snopsmis-Taplet-Tapfest"'
        echo "  VALUE \"ProductVersion\", \"$VERSION\""
        echo "  VALUE \"OriginalFilename\", \"$name.exe\""
        echo 'END END BLOCK "VarFileInfo" BEGIN VALUE "Translation", 0x409, 1200 END END'
    } > $OBJ/$name.rc
    $WINDRES $OBJ/$name.rc -O coff -o $OBJ/$name.res.o
}

FLAGS="-std=c++20 -O2 -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unused-variable"
INC="-Isrc -I$SDL/include -Ithird_party/zlib -I$DYN/src -I$DYN/externals/mcl/include -I$DB/src"
pids=""
objs=""
# the game, plus the launcher's zip reader (DLC packages: dlc_cache.cpp)
for f in src/*.cpp src/launcher/zipread.cpp src/launcher/fsutil.cpp; do
    o=$OBJ/$(basename ${f%.cpp}).o
    objs="$objs $o"
    if [ ! -f $o ] || [ $f -nt $o ] || [ src/host.h -nt $o ] || [ src/cpu.h -nt $o ] || [ src/jni.h -nt $o ] || [ src/elf.h -nt $o ] || [ src/proto.h -nt $o ]; then
        $CXX $FLAGS $INC -c $f -o $o &
        pids="$pids $!"
    fi
done
for f in third_party/zlib/{adler32,compress,crc32,deflate,infback,inffast,inflate,inftrees,trees,uncompr,zutil}.c; do
    o=$OBJ/z_$(basename ${f%.c}).o
    objs="$objs $o"
    if [ ! -f $o ]; then $CC -O2 -c $f -o $o & pids="$pids $!"; fi
done
lobjs=""
for f in src/launcher/*.cpp; do
    o=$OBJ/launcher/$(basename ${f%.cpp}).o
    lobjs="$lobjs $o"
    newer=0
    for h in src/launcher/*.h src/proto.h; do [ $h -nt $o ] && newer=1; done
    if [ ! -f $o ] || [ $f -nt $o ] || [ $newer = 1 ]; then
        $CXX $FLAGS -Isrc -Isrc/launcher -Ithird_party/stb -I$SDL/include -Ithird_party/zlib -c $f -o $o &
        pids="$pids $!"
    fi
done
fail=0
for p in $pids; do wait $p || fail=1; done
[ $fail = 0 ] || { echo "compile failed"; exit 1; }

resource tsto "Snopsmis-Taplet-Tapfest (plays The Simpsons: Tapped Out from your own APK)"
resource tsto-launcher "Snopsmis-Taplet-Tapfest launcher"
STATIC="-static $SDL/lib/libSDL3.dll.a -latomic"   # everything built in except SDL3.dll
$CXX -mwindows -o $OBJ/tsto-debug.exe $objs $OBJ/tsto.res.o $DB/src/dynarmic/libdynarmic.a $DB/externals/mcl/src/libmcl.a \
    $DB/externals/zydis/libZydis.a $DB/externals/zydis/zycore/libZycore.a $DB/externals/fmt/libfmt.a \
    $STATIC -lsynchronization -lws2_32 -lmfreadwrite -lmfplat -lmfuuid -lole32 -lpsapi
x86_64-w64-mingw32-strip -o $OUT/$GAME.exe $OBJ/tsto-debug.exe   # the unstripped one stays for crash reports
echo "built $OUT/$GAME.exe"
$CXX -s -mwindows -o $OUT/$LAUNCHER.exe $lobjs $OBJ/z_*.o $OBJ/tsto-launcher.res.o $STATIC -lws2_32
echo "built $OUT/$LAUNCHER.exe"
rm -f $OUT/tsto.exe $OUT/tsto-launcher.exe   # (the names before 2026-12-28)
cp -a $SDL/bin/SDL3.dll $OUT/
mkdir -p $OUT/fonts
cp -a third_party/fonts/DejaVuSans.ttf third_party/fonts/DejaVuSans-Bold.ttf third_party/fonts/DejaVu-LICENSE.txt $OUT/fonts/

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
cp -a $SDL/share/licenses/SDL3/LICENSE.txt $OUT/licenses/SDL3.txt
cp -a third_party/fonts/DejaVu-LICENSE.txt $OUT/licenses/DejaVu-fonts.txt
# Windows copies get CRLF line ends (Notepad)
sed 's/$/\r/' dist/README.txt > $OUT/README.txt
for f in $OUT/licenses/*.txt; do sed -i 's/\r$//; s/$/\r/' "$f"; done

# The user's play folder gets the new programs after every build (the user asked for this,
# 2026-12-22): only the game, the launcher and README.txt, nothing else, and never while the
# game or the launcher is running there. README.txt too (asked 2026-12-22). Skip with NO_PLAY_COPY=1.
PLAY=/mnt/g/GAMES/TAPPED-OUT   # (G:\GAMES\TAPPED-OUT, the play folder)
if [ -z "${NO_PLAY_COPY:-}" ] && [ -d "$PLAY" ]; then
    if tasklist.exe 2>/dev/null | grep -qiE "tsto|snopsmis"; then
        echo "play folder: NOT updated, the game or launcher is running (close it and build again)"
    elif cp "$OUT/$GAME.exe" "$OUT/$LAUNCHER.exe" "$OUT/README.txt" "$PLAY/" && cmp -s "$OUT/$GAME.exe" "$PLAY/$GAME.exe" && cmp -s "$OUT/$LAUNCHER.exe" "$PLAY/$LAUNCHER.exe" && cmp -s "$OUT/README.txt" "$PLAY/README.txt"; then
        echo "play folder: updated $PLAY ($GAME.exe, $LAUNCHER.exe, README.txt)"
    else
        echo "play folder: copy FAILED"
    fi
fi
