#!/bin/sh
# build with mingw-w64: sh build.sh
set -e
cd "$(dirname "$0")"
mkdir -p build hotload
F="-O2 -Wall -Wextra -Wno-cast-function-type -shared -s -static-libgcc"
x86_64-w64-mingw32-gcc $F -o build/DiagLoader.asi diagloader.c
x86_64-w64-mingw32-gcc $F -o hotload/HotTest.dll hottest.c
x86_64-w64-mingw32-gcc $F -DHT_VER='"0.2"' -o build/HotTest_0.2.dll hottest.c
