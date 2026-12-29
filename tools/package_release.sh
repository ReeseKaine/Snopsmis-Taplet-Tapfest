#!/bin/bash
# package_release.sh -- build both versions and make the release archives in
# G:\GAMERELEASES\TAPPED-OUT\SNOPSMIS-TAPLET-TAPFEST\releases:
#     Snopsmis-Taplet-Tapfest-v<version>-windows-x64.zip   Snopsmis-Taplet-Tapfest-v<version>-linux-x64.tar.gz
# Only the programs, SDL3, the fonts, README.txt and licenses/ go in. No EA files: data/, dlc/,
# logs/ and launcher.cfg are made on the player's PC. The version comes from build_win.sh.
set -e
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^VERSION=//p' build_win.sh)
[ -n "$VERSION" ] || { echo "no VERSION in build_win.sh"; exit 1; }
./build.sh
./build_win.sh
REL=/mnt/g/GAMERELEASES/TAPPED-OUT/SNOPSMIS-TAPLET-TAPFEST/releases
STAGE=$HOME/tsto-build/release-stage   # a Linux folder: G: ignores file permissions
rm -rf "${STAGE:?}"
mkdir -p $REL $STAGE
for t in windows linux; do
    name=Snopsmis-Taplet-Tapfest-v$VERSION-$t-x64
    d=$STAGE/$name
    mkdir -p $d
    if [ $t = windows ]; then
        cp -a build/win/Snopsmis-Taplet-Tapfest.exe build/win/Snopsmis-Launcher.exe build/win/SDL3.dll build/win/README.txt $d/
        cp -a build/win/fonts build/win/licenses $d/
    else
        cp -a build/linux/Snopsmis-Taplet-Tapfest build/linux/Snopsmis-Launcher build/linux/README.txt $d/
        cp -L build/linux/libSDL3.so.0 $d/   # the file, not the links
        cp -a build/linux/fonts build/linux/licenses $d/
        strip $d/Snopsmis-Taplet-Tapfest $d/Snopsmis-Launcher
        find $d -type d -exec chmod 755 {} +
        find $d -type f -exec chmod 644 {} +
        chmod 755 $d/Snopsmis-Taplet-Tapfest $d/Snopsmis-Launcher
    fi
    # nothing of EA's or of the player's may slip in
    if find $d \( -name "*.so" ! -name "libSDL3*" -o -name "*.apk" -o -name "*.xapk" -o -name "data" -o -name "dlc" -o -name "*.cfg" -o -name "*.log" \) | grep -q .; then
        echo "unexpected files in $d"; exit 1
    fi
done
rm -f $REL/Snopsmis-Taplet-Tapfest-v$VERSION-*
python3 - "$STAGE" "Snopsmis-Taplet-Tapfest-v$VERSION-windows-x64" "$REL/Snopsmis-Taplet-Tapfest-v$VERSION-windows-x64.zip" <<'PY'
import os, sys, zipfile
root, name, out = sys.argv[1:]
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for d, _, files in os.walk(os.path.join(root, name)):
        for f in sorted(files):
            p = os.path.join(d, f)
            z.write(p, os.path.relpath(p, root))
PY
tar -C $STAGE --owner=0 --group=0 -czf $REL/Snopsmis-Taplet-Tapfest-v$VERSION-linux-x64.tar.gz Snopsmis-Taplet-Tapfest-v$VERSION-linux-x64
rm -rf "${STAGE:?}"
ls -la $REL
