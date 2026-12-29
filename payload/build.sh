#!/bin/sh
# Builds ps5_trophy_server.elf. Needs ps5-payload-dev/sdk and npm (for the SQLite source).
#   PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk ./build.sh
set -e
cd "$(dirname "$0")"
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
mkdir -p build
if [ ! -f build/libsqlite3.a ]; then
    (cd build && npm pack better-sqlite3@13.2.0 >/dev/null && tar -xzf better-sqlite3-13.2.0.tgz)
    cp build/package/deps/sqlite3/sqlite3.h build/
    "$SDK/bin/prospero-clang" -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION \
        -c build/package/deps/sqlite3/sqlite3.c -o build/sqlite3.o
    "$SDK/bin/prospero-ar" rcs build/libsqlite3.a build/sqlite3.o
fi
# Browser fullscreen: owendswang/ps5-web-browser-fullscreen (GPL-3.0, see fullscreen/LICENSE),
# built as its own two payloads and carried inside this one.
for r in 0 1; do
    "$SDK/bin/prospero-clang" -O2 -DEXPORT_FIXED_PROFILE=0 -DDIAG_DEEP=1 -DFULLSCREEN_LIVE_PLAN=0 \
        -DFULLSCREEN_SAFE_SCAN=0 -DRESTORE=$r '-DHYBRID_BROWSER_URL="http://127.0.0.1:2727/"' \
        -o build/fullscreen$r.elf fullscreen/src/main.c fullscreen/src/hbc_patch.c -lSceUserService -lSceSystemService
    "$SDK/bin/prospero-strip" build/fullscreen$r.elf
done
python3 -I -c 'for r in (0, 1):
    d = open("build/fullscreen%d.elf" % r, "rb").read()
    print("static const unsigned char g_full%d[] = {%s};" % (r, ",".join(map(str, d))))' > build/fullscreen_blob.h
"$SDK/bin/prospero-clang" -Wall -O3 -Ibuild -Lbuild -o build/ps5_trophy_server.elf main.c \
    -lkernel_sys -lSceSystemService -lSceUserService -lSceRegMgr -lSceAppInstUtil -lSceNetCtl -lScePad -lsqlite3
"$SDK/bin/prospero-strip" build/ps5_trophy_server.elf
cp build/ps5_trophy_server.elf ../app/    # the app's Inject Payload button sends this one
echo "Built $PWD/build/ps5_trophy_server.elf"
