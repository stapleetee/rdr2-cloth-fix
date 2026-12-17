// hotplug.h - plugin interface for DiagLoader.asi (hot-loading diagnostic DLLs into a running RDR2).
//
// A hot plugin is a normal DLL that exports:
//   int  HotLoad(const HotHost *h)   required. Set up here (not in DllMain). Return 0 on success.
//   void HotUnload(void)             required. Stop your threads (and wait for them), remove VEH/handlers,
//                                    close files. Hooks made through h->patch / h->patch_ptr are already
//                                    restored by the loader before this is called.
//   void HotTick(void)               optional. Called once per game script tick (ScriptHookRDR2 script fiber),
//                                    so natives may be called here. Must return quickly; never call scriptWait.
// Rules:
//   - Nothing in DllMain except DisableThreadLibraryCalls.
//   - Patch game/DLL code and vtables only through h->patch / h->patch_ptr so unload can undo it.
//   - Detours should check a "live" flag and just call the original once HotUnload ran
//     (a detour can still be running on another thread while the plugin unloads).
//   - Write files only into h->dir.
#pragma once
#include <windows.h>
#include <stdint.h>

#define HOTHOST_VERSION 1

typedef struct HotHost HotHost;
struct HotHost {
    int version;            // HOTHOST_VERSION
    const char *dir;        // hot-load folder, no trailing backslash. Put logs here.
    const char *name;       // this plugin's file name without extension
    uintptr_t game;         // RDR2.exe base
    void *ctx;              // loader's own data for this plugin, do not touch

    // Write n bytes at addr (any protection). Recorded and undone (in reverse order) on unload.
    // Returns 1 on success, 0 if refused (plugin is unloading, bad address).
    int (*patch)(const HotHost *h, void *addr, const void *bytes, size_t n);
    // Replace a pointer slot (vtable entry, IAT entry, function pointer). *orig gets the old value.
    int (*patch_ptr)(const HotHost *h, void **slot, void *value, void **orig);
    // Executable memory within +-2 GB of addr (for rel32 call/jmp stubs). Owned by the loader, never freed.
    void *(*alloc_near)(const HotHost *h, void *addr, size_t size);
    // Line to DiagLoader.log, prefixed with the plugin name.
    void (*log)(const HotHost *h, const char *fmt, ...);

    // ScriptHookRDR2 natives, NULL when ScriptHookRDR2 is not loaded. Only call them inside HotTick.
    void (*nativeInit)(uint64_t hash);
    void (*nativePush64)(uint64_t v);
    uint64_t *(*nativeCall)(void);
};

typedef int  (*HotLoadFn)(const HotHost *h);
typedef void (*HotUnloadFn)(void);
typedef void (*HotTickFn)(void);
