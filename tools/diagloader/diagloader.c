// DiagLoader.asi - hot-loads diagnostic plugins (DLLs) into a running RDR2.
// Install once next to RDR2.exe together with DiagLoader.ini. The ini names a folder (the hot folder).
// Every *.dll in that folder that exports HotLoad + HotUnload (see hotplug.h) is:
//   loaded when it appears, reloaded when it changes, unloaded when it is removed or renamed.
// The loader runs a private copy from <folder>\.shadow so the original file can be replaced at any time.
// Patches a plugin makes through the host are undone on unload. Old copies stay mapped by default
// (FreeOldModules=0), so a thread still inside an old detour can never jump into freed memory.
// Hotkeys (game window in front): Ctrl+Shift+F5 reload all, Ctrl+Shift+F6 unload all / load again.
// Writes only into the hot folder (DiagLoader.log, .shadow\).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "hotplug.h"

#define VER "0.1"
#define MAXP 16

typedef struct { uint8_t *addr; size_t n; uint8_t orig[64], neu[64]; } PatchRec;
typedef struct Plugin {
    char name[64], file[MAX_PATH];
    int present;                       // seen in the last scan
    FILETIME seenFt; DWORD seenSize;   // last scanned stamp
    int stable;                        // scans with the same stamp
    FILETIME curFt; DWORD curSize;     // stamp of the version loaded (or rejected)
    int haveCur;
    HMODULE mod; int loaded;
    HotHost host; HotUnloadFn unload; volatile HotTickFn tick;
    volatile LONG unloading;
    PatchRec *pr; int npr, cap;
} Plugin;

static HMODULE g_self;
static char g_dir[MAX_PATH], g_shadow[MAX_PATH];
static FILE *g_log;
static CRITICAL_SECTION g_logLk, g_patchLk;
static SRWLOCK g_tickLk = SRWLOCK_INIT;
static Plugin g_p[MAXP]; static int g_np;
static int g_freeOld, g_paused;
static unsigned g_seq, g_retired;
static uintptr_t g_game;

typedef void (*fnInit)(uint64_t); typedef void (*fnPush)(uint64_t); typedef uint64_t *(*fnCall)(void);
typedef void (*fnReg)(HMODULE, void (*)(void)); typedef void (*fnWait)(DWORD);
static fnInit nInit; static fnPush nPush; static fnCall nCall; static fnWait sWait;

static void vlog(const char *who, const char *fmt, va_list ap) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    EnterCriticalSection(&g_logLk);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    if (who) fprintf(g_log, "[%s] ", who);
    vfprintf(g_log, fmt, ap); fputc('\n', g_log); fflush(g_log);
    LeaveCriticalSection(&g_logLk);
}
static void logf_(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(NULL, fmt, ap); va_end(ap); }

// ---------------- host services
static int mem_write(void *addr, const void *bytes, size_t n) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery(addr, &m, sizeof m) || m.State != MEM_COMMIT) return 0;
    int exec = (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    DWORD old;
    if (!VirtualProtect(addr, n, exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old)) return 0;
    if (n == 8 && !((uintptr_t)addr & 7)) InterlockedExchange64((volatile LONG64 *)addr, *(const LONG64 *)bytes);
    else if (n == 4 && !((uintptr_t)addr & 3)) InterlockedExchange((volatile LONG *)addr, *(const LONG *)bytes);
    else memcpy(addr, bytes, n);
    VirtualProtect(addr, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), addr, n);
    return 1;
}
static int h_patch(const HotHost *h, void *addr, const void *bytes, size_t n) {
    Plugin *p = h ? (Plugin *)h->ctx : NULL;
    if (!p || p->unloading || !addr || !n || n > 64) return 0;
    EnterCriticalSection(&g_patchLk);
    int ok = 0;
    if (p->npr == p->cap) {
        int nc = p->cap ? p->cap * 2 : 32;
        PatchRec *np = realloc(p->pr, nc * sizeof *np);
        if (!np) goto out;
        p->pr = np; p->cap = nc;
    }
    if (IsBadReadPtr(addr, n)) goto out;
    PatchRec *r = &p->pr[p->npr];
    r->addr = addr; r->n = n; memcpy(r->orig, addr, n); memcpy(r->neu, bytes, n);
    if (mem_write(addr, bytes, n)) { p->npr++; ok = 1; }
out:
    LeaveCriticalSection(&g_patchLk);
    if (!ok) logf_("[%s] patch at %p (%u bytes) refused", p->name, addr, (unsigned)n);
    return ok;
}
static int h_patch_ptr(const HotHost *h, void **slot, void *value, void **orig) {
    if (!slot || IsBadReadPtr(slot, 8)) return 0;
    void *old = *slot;
    if (!h_patch(h, slot, &value, 8)) return 0;
    if (orig) *orig = old;
    return 1;
}
// executable memory near an address: 64 KB blocks, handed out in 16-byte steps, never freed
typedef struct { uint8_t *base; size_t used; } NearBlk;
static NearBlk g_nb[64]; static int g_nnb;
static void *h_alloc_near(const HotHost *h, void *addr, size_t size) {
    (void)h;
    if (!size || size > 0x8000) return NULL;
    size = (size + 15) & ~(size_t)15;
    uintptr_t t = (uintptr_t)addr; void *res = NULL;
    EnterCriticalSection(&g_patchLk);
    for (int i = 0; i < g_nnb && !res; i++) {
        uintptr_t b = (uintptr_t)g_nb[i].base;
        uintptr_t d = b > t ? b - t : t - b;
        if (d < 0x7FF00000u - 0x10000 && g_nb[i].used + size <= 0x10000) { res = g_nb[i].base + g_nb[i].used; g_nb[i].used += size; }
    }
    if (!res && g_nnb < 64) {
        SYSTEM_INFO si; GetSystemInfo(&si); uintptr_t g = si.dwAllocationGranularity, base = t & ~(g - 1);
        for (uintptr_t d = g; d < 0x70000000 && !res; d += g) {
            void *p = NULL;
            if (base > d) p = VirtualAlloc((void *)(base - d), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (!p) p = VirtualAlloc((void *)(base + d), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) { g_nb[g_nnb].base = p; g_nb[g_nnb].used = size; g_nnb++; res = p; }
        }
    }
    LeaveCriticalSection(&g_patchLk);
    return res;
}
static void h_log(const HotHost *h, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog(h && h->name ? h->name : "?", fmt, ap); va_end(ap);
}

// undo a plugin's patches, newest first. Returns how many could not be undone (someone patched on top).
static int restore_patches(Plugin *p, int *undone) {
    int left = 0; *undone = 0;
    EnterCriticalSection(&g_patchLk);
    for (int i = p->npr - 1; i >= 0; i--) {
        PatchRec *r = &p->pr[i];
        if (!IsBadReadPtr(r->addr, r->n) && !memcmp(r->addr, r->neu, r->n)) { if (mem_write(r->addr, r->orig, r->n)) (*undone)++; else left++; }
        else { left++; logf_("[%s] patch at %p was changed by someone else since, left as is", p->name, r->addr); }
    }
    p->npr = 0;
    LeaveCriticalSection(&g_patchLk);
    return left;
}

// ---------------- plugin files
static int has_hot_exports(const char *path) {
    HMODULE h = LoadLibraryExA(path, NULL, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!h) return -1;
    uint8_t *b = (uint8_t *)((uintptr_t)h & ~(uintptr_t)3);
    int found = 0;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)b;
    if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
        IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (dd.VirtualAddress && dd.Size) {
                IMAGE_EXPORT_DIRECTORY *ed = (IMAGE_EXPORT_DIRECTORY *)(b + dd.VirtualAddress);
                DWORD *names = (DWORD *)(b + ed->AddressOfNames);
                for (DWORD i = 0; i < ed->NumberOfNames; i++) {
                    const char *nm = (const char *)(b + names[i]);
                    if (!strcmp(nm, "HotLoad")) found |= 1;
                    else if (!strcmp(nm, "HotUnload")) found |= 2;
                }
            }
        }
    }
    FreeLibrary(h);
    return found == 3;
}

static void plugin_unload(Plugin *p, const char *why) {
    if (!p->loaded) return;
    AcquireSRWLockExclusive(&g_tickLk);       // no HotTick running from here on
    p->tick = NULL;
    InterlockedExchange(&p->unloading, 1);    // new patches refused
    int undone, left = restore_patches(p, &undone);
    ReleaseSRWLockExclusive(&g_tickLk);
    Sleep(100);                               // let detours already running on other threads return
    if (p->unload) p->unload();
    p->loaded = 0;
    if (g_freeOld) { Sleep(400); FreeLibrary(p->mod); }
    else g_retired++;
    p->mod = NULL;
    logf_("unloaded %s (%s): %d patch(es) undone%s%s", p->name, why, undone,
          left ? ", some left in place (see above)" : "", g_freeOld ? "" : ", old copy kept mapped");
}

static void plugin_load(Plugin *p) {
    p->curFt = p->seenFt; p->curSize = p->seenSize; p->haveCur = 1;
    int hx = has_hot_exports(p->file);
    if (hx != 1) {
        logf_("skipped %s: %s", p->name, hx < 0 ? "not a loadable 64-bit DLL" : "not a hot plugin (needs HotLoad and HotUnload exports)");
        return;
    }
    char sh[MAX_PATH];
    snprintf(sh, sizeof sh, "%s\\%s.%u.dll", g_shadow, p->name, ++g_seq);
    if (!CopyFileA(p->file, sh, FALSE)) { logf_("copy of %s failed (%lu), will retry", p->name, GetLastError()); p->haveCur = 0; return; }
    HMODULE m = LoadLibraryA(sh);
    if (!m) { logf_("LoadLibrary %s failed (%lu)", p->name, GetLastError()); return; }
    HotLoadFn load = (HotLoadFn)GetProcAddress(m, "HotLoad");
    p->unload = (HotUnloadFn)GetProcAddress(m, "HotUnload");
    HotTickFn tick = (HotTickFn)GetProcAddress(m, "HotTick");
    HotHost *h = &p->host; memset(h, 0, sizeof *h);
    h->version = HOTHOST_VERSION; h->dir = g_dir; h->name = p->name; h->game = g_game; h->ctx = p;
    h->patch = h_patch; h->patch_ptr = h_patch_ptr; h->alloc_near = h_alloc_near; h->log = h_log;
    h->nativeInit = nInit; h->nativePush64 = nPush; h->nativeCall = nCall;
    p->mod = m; p->npr = 0; InterlockedExchange(&p->unloading, 0); p->loaded = 1; p->tick = NULL;
    int r = load(h);
    if (r != 0) {
        logf_("%s: HotLoad returned %d, unloading", p->name, r);
        plugin_unload(p, "HotLoad failed");
        return;
    }
    AcquireSRWLockExclusive(&g_tickLk); p->tick = tick; ReleaseSRWLockExclusive(&g_tickLk);
    logf_("loaded %s (copy %u)%s, %d patch(es) so far", p->name, g_seq, tick ? ", ticking" : "", p->npr);
}

static Plugin *find_plugin(const char *name) {
    for (int i = 0; i < g_np; i++) if (!_stricmp(g_p[i].name, name)) return &g_p[i];
    if (g_np == MAXP) return NULL;
    Plugin *p = &g_p[g_np++]; memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", name);
    return p;
}
static int file_free(const char *path) {   // a writer still has it open?
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(f); return 1;
}
static void scan(void) {
    for (int i = 0; i < g_np; i++) g_p[i].present = 0;
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*.dll", g_dir);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(pat, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char nm[64]; snprintf(nm, sizeof nm, "%s", fd.cFileName);
            char *dot = strrchr(nm, '.'); if (dot) *dot = 0;
            Plugin *p = find_plugin(nm); if (!p) continue;
            snprintf(p->file, sizeof p->file, "%s\\%s", g_dir, fd.cFileName);
            p->present = 1;
            if (CompareFileTime(&fd.ftLastWriteTime, &p->seenFt) || fd.nFileSizeLow != p->seenSize) {
                p->seenFt = fd.ftLastWriteTime; p->seenSize = fd.nFileSizeLow; p->stable = 0;
            } else if (p->stable < 100) p->stable++;
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    for (int i = 0; i < g_np; i++) {
        Plugin *p = &g_p[i];
        if (!p->present) {
            if (p->loaded) plugin_unload(p, "file removed");
            p->haveCur = 0; p->seenSize = 0; memset(&p->seenFt, 0, sizeof p->seenFt); p->stable = 0;
            continue;
        }
        if (g_paused || p->stable < 2) continue;   // unchanged for 1 s before we touch it
        int changed = !p->haveCur || CompareFileTime(&p->seenFt, &p->curFt) || p->seenSize != p->curSize;
        if (!changed || !file_free(p->file)) continue;
        if (p->loaded) plugin_unload(p, "file changed");
        plugin_load(p);
    }
}

static int game_in_front(void) {
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
static DWORD WINAPI watcher(LPVOID a) {
    (void)a;
    Sleep(1000);
    int k5 = 0, k6 = 0;
    for (;;) {
        for (int s = 0; s < 5; s++) {   // keys every 100 ms, folder every 500 ms
            Sleep(100);
            int mods = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && game_in_front();
            int f5 = mods && (GetAsyncKeyState(VK_F5) & 0x8000), f6 = mods && (GetAsyncKeyState(VK_F6) & 0x8000);
            if (f5 && !k5) {
                logf_("Ctrl+Shift+F5: reload all");
                for (int i = 0; i < g_np; i++) { if (g_p[i].loaded) plugin_unload(&g_p[i], "reload key"); g_p[i].haveCur = 0; }
                g_paused = 0; Beep(880, 60);
            }
            if (f6 && !k6) {
                g_paused = !g_paused;
                logf_("Ctrl+Shift+F6: %s", g_paused ? "unload all (paused)" : "load all");
                for (int i = 0; i < g_np; i++) { if (g_paused && g_p[i].loaded) plugin_unload(&g_p[i], "unload key"); if (!g_paused) g_p[i].haveCur = 0; }
                Beep(g_paused ? 440 : 880, 60);
            }
            k5 = f5; k6 = f6;
        }
        scan();
    }
    return 0;
}

// ScriptHookRDR2 script: calls each plugin's HotTick on the game's script fiber
static void tick_main(void) {
    for (;;) {
        if (TryAcquireSRWLockShared(&g_tickLk)) {
            for (int i = 0; i < g_np; i++) { HotTickFn t = g_p[i].tick; if (t) t(); }
            ReleaseSRWLockShared(&g_tickLk);
        }
        sWait(0);
    }
}

static void clean_shadow(void) {
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*", g_shadow);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(pat, &fd); int n = 0;
    if (fh == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char f[MAX_PATH]; snprintf(f, sizeof f, "%s\\%s", g_shadow, fd.cFileName);
        if (DeleteFileA(f)) n++;
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
    if (n) logf_("removed %d old copies from .shadow", n);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) {
    (void)p;
    if (r != DLL_PROCESS_ATTACH) return TRUE;
    g_self = h; DisableThreadLibraryCalls(h);
    g_game = (uintptr_t)GetModuleHandleA(NULL);
    char ini[MAX_PATH]; GetModuleFileNameA(h, ini, MAX_PATH);
    char *dot = strrchr(ini, '.'); if (dot) strcpy(dot, ".ini");
    GetPrivateProfileStringA("DiagLoader", "Folder", "", g_dir, sizeof g_dir, ini);
    g_freeOld = GetPrivateProfileIntA("DiagLoader", "FreeOldModules", 0, ini);
    size_t L = strlen(g_dir);
    while (L && (g_dir[L - 1] == '\\' || g_dir[L - 1] == '/' || g_dir[L - 1] == ' ')) g_dir[--L] = 0;
    DWORD at = L ? GetFileAttributesA(g_dir) : INVALID_FILE_ATTRIBUTES;
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
        OutputDebugStringA("DiagLoader: Folder in DiagLoader.ini missing or not a folder, doing nothing\n");
        return TRUE;   // never writes anywhere else
    }
    InitializeCriticalSection(&g_logLk); InitializeCriticalSection(&g_patchLk);
    char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%s\\DiagLoader.log", g_dir);
    g_log = fopen(lp, "w");
    snprintf(g_shadow, sizeof g_shadow, "%s\\.shadow", g_dir);
    CreateDirectoryA(g_shadow, NULL);
    SetFileAttributesA(g_shadow, FILE_ATTRIBUTE_HIDDEN);
    logf_("DiagLoader %s, hot folder %s, FreeOldModules=%d", VER, g_dir, g_freeOld);
    clean_shadow();
    HMODULE sh = GetModuleHandleA("ScriptHookRDR2.dll");
    if (!sh) sh = LoadLibraryA("ScriptHookRDR2.dll");
    if (sh) {
        nInit = (fnInit)GetProcAddress(sh, "?nativeInit@@YAX_K@Z");
        nPush = (fnPush)GetProcAddress(sh, "?nativePush64@@YAX_K@Z");
        nCall = (fnCall)GetProcAddress(sh, "?nativeCall@@YAPEA_KXZ");
        sWait = (fnWait)GetProcAddress(sh, "?scriptWait@@YAXK@Z");
        fnReg reg = (fnReg)GetProcAddress(sh, "?scriptRegister@@YAXPEAUHINSTANCE__@@P6AXXZ@Z");
        if (nInit && nPush && nCall && sWait && reg) { reg(h, tick_main); logf_("registered with ScriptHookRDR2 (HotTick + natives available)"); }
        else { nInit = NULL; nPush = NULL; nCall = NULL; logf_("ScriptHookRDR2 exports missing: no HotTick, no natives"); }
    } else logf_("ScriptHookRDR2 not found: no HotTick, no natives");
    CreateThread(NULL, 0, watcher, NULL, 0, NULL);
    return TRUE;
}
