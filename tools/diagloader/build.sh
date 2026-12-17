#!/bin/sh
# build with mingw-w64: sh build.sh
F="-O2 -Wall -Wextra -Wno-cast-function-type -shared -s -static-libgcc"
x86_64-w64-mingw32-gcc $F -o build/DiagLoader.asi src/diagloader.c
x86_64-w64-mingw32-gcc $F -o hotload/HotTest.dll src/hottest.c
x86_64-w64-mingw32-gcc $F -DHT_VER='"0.2"' -o build/HotTest_0.2.dll src/hottest.c
