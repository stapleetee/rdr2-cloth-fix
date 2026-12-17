// HotTest.dll - sample hot plugin for DiagLoader. Proves the whole path end to end:
//  - HotLoad / HotUnload, a worker thread that is stopped cleanly
//  - a vtable hook (IDXGISwapChain::Present) through the host, undone on unload; logs fps every 5 s
//  - HotTick on the script fiber calling natives (game clock) every 3 s
// Log: <hot folder>\HotTest.log (appended, so reloads show one after another).
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include "hotplug.h"

#ifndef HT_VER
#define HT_VER "0.1"
#endif
#define EXPORT __declspec(dllexport)

static const HotHost *g_h;
static FILE *g_log;
static volatile LONG g_live, g_stop, g_frames;
static HANDLE g_thr;

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

static HRESULT (STDMETHODCALLTYPE *o_Present)(IDXGISwapChain3 *, UINT, UINT);
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain3 *sc, UINT a, UINT b) {
    if (g_live) InterlockedIncrement(&g_frames);
    return o_Present(sc, a, b);
}
static HRESULT (STDMETHODCALLTYPE *o_Present1)(IDXGISwapChain3 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
static HRESULT STDMETHODCALLTYPE h_Present1(IDXGISwapChain3 *sc, UINT a, UINT b, const DXGI_PRESENT_PARAMETERS *p) {
    if (g_live) InterlockedIncrement(&g_frames);
    return o_Present1(sc, a, b, p);
}

// the game's ID3D12Device* global, read from its code (same check as GfxDiag, b1491.50)
static ID3D12Device *game_device(void) {
    uint8_t *dl = (uint8_t *)g_h->game + 0x2685df4;
    if (IsBadReadPtr(dl, 7) || dl[0] != 0x48 || dl[1] != 0x8B || dl[2] != 0x0D) return NULL;
    void **gp = (void **)(dl + 7 + *(int32_t *)(dl + 3));
    if (IsBadReadPtr(gp, 8) || !*gp || IsBadReadPtr(*gp, 8)) return NULL;
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, **(char ***)gp, &m)) return NULL;
    return (ID3D12Device *)*gp;
}

static LRESULT CALLBACK dummy_wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static int hook_present(void) {
    ID3D12Device *dev = game_device();
    if (!dev) return 0;
    ID3D12CommandQueue *q = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q))) { logf_("probe queue failed"); return -1; }
    WNDCLASSA wc = {0}; wc.lpfnWndProc = dummy_wp; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "HotTestProbe";
    RegisterClassA(&wc);
    HWND hw = CreateWindowA("HotTestProbe", "", WS_POPUP, 0, 0, 8, 8, NULL, NULL, wc.hInstance, NULL);
    IDXGIFactory2 *f = NULL; IDXGISwapChain1 *sc1 = NULL; IDXGISwapChain3 *sc = NULL; int ok = -1;
    HMODULE dx = GetModuleHandleA("dxgi.dll");
    HRESULT (WINAPI *cf)(UINT, REFIID, void **) = dx ? (void *)GetProcAddress(dx, "CreateDXGIFactory2") : NULL;
    DXGI_SWAP_CHAIN_DESC1 d = {0}; d.Width = 8; d.Height = 8; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (hw && cf && SUCCEEDED(cf(0, &IID_IDXGIFactory2, (void **)&f)) &&
        SUCCEEDED(IDXGIFactory2_CreateSwapChainForHwnd(f, (IUnknown *)q, hw, &d, NULL, NULL, &sc1)) &&
        SUCCEEDED(IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&sc))) {
        void **vt = *(void ***)sc;
        int a = g_h->patch_ptr(g_h, (void **)((uint8_t *)vt + offsetof(IDXGISwapChain3Vtbl, Present)), (void *)h_Present, (void **)&o_Present);
        int b = g_h->patch_ptr(g_h, (void **)((uint8_t *)vt + offsetof(IDXGISwapChain3Vtbl, Present1)), (void *)h_Present1, (void **)&o_Present1);
        logf_("Present hook %s, Present1 hook %s", a ? "on" : "FAILED", b ? "on" : "FAILED");
        ok = a ? 1 : -1;
    } else logf_("probe swap chain failed");
    if (sc) IDXGISwapChain3_Release(sc);
    if (sc1) IDXGISwapChain1_Release(sc1);
    if (f) IDXGIFactory2_Release(f);
    if (hw) DestroyWindow(hw);
    UnregisterClassA("HotTestProbe", wc.hInstance);
    ID3D12CommandQueue_Release(q);
    return ok;
}

static DWORD WINAPI worker(LPVOID a) {
    (void)a;
    int hooked = 0; DWORD last = GetTickCount();
    while (!g_stop) {
        Sleep(100);
        if (!hooked) { int r = hook_present(); if (r) hooked = r; if (!r) continue; }
        DWORD now = GetTickCount();
        if (now - last >= 5000) {
            LONG n = InterlockedExchange(&g_frames, 0);
            if (hooked > 0) logf_("fps %.1f (Present calls counted by the hook)", n * 1000.0 / (now - last));
            last = now;
        }
    }
    return 0;
}

#define N_GET_CLOCK_HOURS   0xC82CF208C2B19199ull
#define N_GET_CLOCK_MINUTES 0x4E162231B823DBBFull
EXPORT void HotTick(void) {
    static DWORD last; DWORD now = GetTickCount();
    if (!g_h->nativeInit || now - last < 3000) return;
    last = now;
    g_h->nativeInit(N_GET_CLOCK_HOURS); uint64_t *hr = g_h->nativeCall(); int hh = hr ? (int)*hr : -1;
    g_h->nativeInit(N_GET_CLOCK_MINUTES); uint64_t *mr = g_h->nativeCall(); int mm = mr ? (int)*mr : -1;
    logf_("tick: game clock %02d:%02d", hh, mm);
}

EXPORT int HotLoad(const HotHost *h) {
    if (h->version != HOTHOST_VERSION) return 1;
    g_h = h;
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\HotTest.log", h->dir);
    g_log = fopen(p, "a");
    logf_("==== HotTest %s loaded", HT_VER);
    h->log(h, "HotTest %s up, log in HotTest.log", HT_VER);
    g_live = 1; g_stop = 0;
    g_thr = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    return 0;
}
EXPORT void HotUnload(void) {
    g_live = 0; g_stop = 1;
    if (g_thr) { WaitForSingleObject(g_thr, 5000); CloseHandle(g_thr); g_thr = NULL; }
    logf_("==== HotTest %s unloading", HT_VER);
    if (g_log) { fclose(g_log); g_log = NULL; }
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) { (void)p; if (r == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
