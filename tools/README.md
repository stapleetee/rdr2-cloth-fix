# Developer tools

Not needed to use the mod. Built with mingw-w64 (`x86_64-w64-mingw32-gcc`).

## diagloader
DiagLoader.asi loads and unloads diagnostic or experimental DLLs into the running game from a folder,
so test builds can be swapped without restarting. Used only for experimental and dev builds; beta and
release builds are normal `.asi` files. `hotplug.h` is the plugin interface, `hottest.c` a small test plugin.
Build: `cd tools/diagloader && mkdir -p build hotload && sh build.sh`

## gfxdiag
GfxDiag.asi logs D3D12/DXGI errors, device-removed reasons (DRED) and dumps threads when the game hangs.
DRED costs GPU time, so remove it after diagnosing.
Build: `x86_64-w64-mingw32-gcc -O2 -shared -s -static-libgcc -o GfxDiag.asi tools/gfxdiag/gfxdiag.c -ldxguid`
