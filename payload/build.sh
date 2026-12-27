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
"$SDK/bin/prospero-clang" -Wall -O3 -Ibuild -Lbuild -o build/ps5_trophy_server.elf main.c \
    -lkernel_sys -lSceSystemService -lSceUserService -lSceAppInstUtil -lSceNetCtl -lScePad -lsqlite3
"$SDK/bin/prospero-strip" build/ps5_trophy_server.elf
cp build/ps5_trophy_server.elf ../app/    # the app's Inject Payload button sends this one
echo "Built $PWD/build/ps5_trophy_server.elf"
