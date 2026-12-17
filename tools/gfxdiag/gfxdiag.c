// GfxDiag.asi - crash / out-of-memory diagnostics for RDR2 (read-only observer, patches nothing).
//  * every 2 s: GPU memory (local + shared, usage vs budget), process commit, system memory
//  * when the game shows an error box: its text, plus the call stack of the thread that raised it
//  * on a fatal exception (access violation etc.): where it happened and the call stack
//  * 1.4: turns on D3D12 DRED (breadcrumbs + page fault info) and, when the game is about to raise
//    ERR_GFX_STATE (device removed / hung / reset), logs the HRESULT, the device removed reason and the DRED report
//  * 1.7: dumps all thread stacks automatically when no frame was presented for 5 s (hang)
//  * 1.5: wraps (vtable entries only) command list Close, queue ExecuteCommandLists/Signal and swap chain
//    Present/ResizeBuffers: logs failures, every ResizeBuffers, and the exact call (and caller module) after
//    which the D3D12 device was removed
// Log: GfxDiag.log next to this file. Module names only (no paths).
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <dxgi1_4.h>
#include <stddef.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

static FILE *g_log;
static CRITICAL_SECTION g_lk;
static char g_dir[MAX_PATH];

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_lk);
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
    LeaveCriticalSection(&g_lk);
}

// "module+offset" for an address (base name only)
static void addr_name(uintptr_t a, char *out, size_t n) {
    HMODULE m = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
        char p[MAX_PATH]; GetModuleFileNameA(m, p, MAX_PATH);
        const char *b = strrchr(p, '\\'); b = b ? b + 1 : p;
        snprintf(out, n, "%s+%#llx", b, (unsigned long long)(a - (uintptr_t)m));
    } else snprintf(out, n, "%#llx (no module)", (unsigned long long)a);
}

static void walk(CONTEXT *ctx0, const char *tag) {
    CONTEXT c = *ctx0;
    for (int i = 0; i < 48 && c.Rip; i++) {
        char nm[160]; addr_name(c.Rip, nm, sizeof nm);
        logf_("  %s #%02d %s", tag, i, nm);
        DWORD64 imgBase = 0;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &imgBase, NULL);
        if (!f) {   // leaf function: return address is at [rsp]
            if (IsBadReadPtr((void *)c.Rsp, 8)) break;
            c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8;
        } else {
            PVOID hd; DWORD64 est;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imgBase, c.Rip, f, &c, &hd, &est, NULL);
        }
    }
}

static void log_modules(void) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (s == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32 me; me.dwSize = sizeof me;
    for (BOOL ok = Module32First(s, &me); ok; ok = Module32Next(s, &me))
        logf_("  module %-28s base %p size %#lx", me.szModule, me.modBaseAddr, (unsigned long)me.modBaseSize);
    CloseHandle(s);
}

// --- memory sampling
static unsigned long long g_minFree = ~0ull, g_maxGame = 0;
static IDXGIAdapter3 *g_ad;
static void mem_line(const char *why) {
    char gpu[200] = "gpu n/a";
    if (g_ad) {
        DXGI_QUERY_VIDEO_MEMORY_INFO l = {0}, nl = {0};
        if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(g_ad, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &l)) &&
            SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(g_ad, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nl)))
            snprintf(gpu, sizeof gpu, "VRAM %llu/%llu MB, shared %llu/%llu MB",
                     l.CurrentUsage >> 20, l.Budget >> 20, nl.CurrentUsage >> 20, nl.Budget >> 20);
    }
    PROCESS_MEMORY_COUNTERS_EX pm = {0}; pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
    MEMORYSTATUSEX ms = {0}; ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
    logf_("%s%s | game commit %llu MB, working set %llu MB | system RAM free %llu/%llu MB, commit free %llu/%llu MB",
          why, gpu, (unsigned long long)pm.PrivateUsage >> 20, (unsigned long long)pm.WorkingSetSize >> 20,
          ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20, ms.ullAvailPageFile >> 20, ms.ullTotalPageFile >> 20);
}
static void init_dxgi(void) {
    IDXGIFactory1 *f = NULL; IDXGIAdapter1 *a = NULL;
    HMODULE dx = LoadLibraryA("dxgi.dll");
    HRESULT (WINAPI *create)(REFIID, void **) = dx ? (void *)GetProcAddress(dx, "CreateDXGIFactory1") : NULL;
    if (!create || FAILED(create(&IID_IDXGIFactory1, (void **)&f))) { logf_("dxgi: no factory"); return; }
    // pick the adapter with the most dedicated VRAM
    SIZE_T best = 0;
    for (UINT i = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, i, &a)); i++) {
        DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(a, &d);
        IDXGIAdapter3 *a3 = NULL;
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory > best &&
            SUCCEEDED(IDXGIAdapter1_QueryInterface(a, &IID_IDXGIAdapter3, (void **)&a3))) {
            if (g_ad) IDXGIAdapter3_Release(g_ad);
            g_ad = a3; best = d.DedicatedVideoMemory;
            logf_("gpu: %ls, %llu MB dedicated", d.Description, (unsigned long long)d.DedicatedVideoMemory >> 20);
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
}

// --- fatal exceptions
static volatile LONG g_exN = 0;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != 0xC0000409 && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000374 /*heap corruption*/ &&
        code != EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_CONTINUE_SEARCH;
    // log each distinct crash address once (the game may raise and handle some exceptions on purpose)
    static uintptr_t seen[64]; uintptr_t a = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    for (int i = 0; i < 64; i++) { if (seen[i] == a) return EXCEPTION_CONTINUE_SEARCH; if (!seen[i]) { seen[i] = a; break; } }
    LONG n = InterlockedIncrement(&g_exN);
    if (n > 40) return EXCEPTION_CONTINUE_SEARCH;
    char nm[160]; addr_name((uintptr_t)ep->ExceptionRecord->ExceptionAddress, nm, sizeof nm);
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR)
        logf_("EXCEPTION %#lx at %s (%s address %#llx), thread %lu  [first-chance: the game may still handle it]", code, nm,
              ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "write" : ep->ExceptionRecord->ExceptionInformation[0] == 8 ? "execute" : "read",
              (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1], GetCurrentThreadId());
    else logf_("EXCEPTION %#lx at %s, thread %lu", code, nm, GetCurrentThreadId());
    if (code != EXCEPTION_STACK_OVERFLOW) walk(ep->ContextRecord, "ex");
    mem_line("  at exception: ");
    return EXCEPTION_CONTINUE_SEARCH;
}


// --- D3D12 command list reset watch (RDR2 1.0.1491.50 only; checked byte-for-byte before patching)
// In the game's function at +0x2684414: allocator->Reset() result checked at +0x2684499,
// commandList->Reset(allocator) result checked at +0x26844af. A failure there raises ERR_GFX_D3D_DEFERRED_MEM.
static uintptr_t g_exe; static int (*g_hrCheck)(int);
static volatile LONG g_seenVt = 0;
int __attribute__((used)) gd_hr(int hr, void *list, void *alloc, int site) {
    if (!InterlockedExchange(&g_seenVt, 1) || hr < 0) {
        char a[160] = "?", b[160] = "?";
        if (list) addr_name((uintptr_t)(*(void ***)list)[10], a, sizeof a);    // ID3D12GraphicsCommandList::Reset
        if (alloc) addr_name((uintptr_t)(*(void ***)alloc)[8], b, sizeof b);   // ID3D12CommandAllocator::Reset
        if (hr < 0) logf_("D3D12 FAILURE: %s returned %#x  (list %p Reset -> %s, allocator %p Reset -> %s)",
                          site ? "commandList->Reset" : "allocator->Reset", (unsigned)hr, list, a, alloc, b);
        else logf_("command list Reset implemented by %s, allocator Reset by %s", a, b);
    }
    return g_hrCheck(hr);
}
static uint8_t *near_page(void) {
    static uint8_t *pg; if (pg) return pg;
    SYSTEM_INFO si; GetSystemInfo(&si); uintptr_t g = si.dwAllocationGranularity, base = g_exe & ~(g - 1);
    for (uintptr_t d = g; d < 0x70000000; d += g) {
        void *p = VirtualAlloc((void *)(base - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (p) return pg = p;
    }
    return NULL;
}
static int install_hr_watch(int quiet) {
    g_exe = (uintptr_t)GetModuleHandleA(NULL);
    uint8_t *s1 = (uint8_t *)g_exe + 0x2684499, *s2 = (uint8_t *)g_exe + 0x26844af;
    if (s1[0] != 0x8B || s1[1] != 0xC8 || s1[2] != 0xE8 || s2[0] != 0x8B || s2[1] != 0xC8 || s2[2] != 0xE8 ||
        s1[-3] != 0xFF || s1[-2] != 0x50 || s1[-1] != 0x40 || s2[-3] != 0xFF || s2[-2] != 0x50 || s2[-1] != 0x50) {
        if (!quiet) logf_("hr watch: game code differs, not installed"); return 0; }
    uint8_t *t1 = s1 + 7 + *(int32_t *)(s1 + 3), *t2 = s2 + 7 + *(int32_t *)(s2 + 3);
    if (t1 != t2 || t1 != (uint8_t *)g_exe + 0x268b5c0) { logf_("hr watch: unexpected target, not installed"); return -1; }
    g_hrCheck = (int (*)(int))t1;
    uint8_t *pg = near_page(); if (!pg) { logf_("hr watch: no near page"); return -1; }
    for (int k = 0; k < 2; k++) {
        uint8_t *st = pg + k * 64, *c = st;
        // rcx = hr already; rdx = list (r15), r8 = allocator (r14), r9d = site; tail-jump to gd_hr
        *c++ = 0x4C; *c++ = 0x89; *c++ = 0xFA;                 // mov rdx, r15
        *c++ = 0x4D; *c++ = 0x89; *c++ = 0xF0;                 // mov r8, r14
        *c++ = 0x41; *c++ = 0xB9; *(int32_t *)c = k; c += 4;  // mov r9d, k
        *c++ = 0x48; *c++ = 0xB8; *(uint64_t *)c = (uint64_t)(uintptr_t)&gd_hr; c += 8;   // mov rax, gd_hr
        *c++ = 0xFF; *c++ = 0xE0;                               // jmp rax
        uint8_t *site = k ? s2 : s1; DWORD old;
        VirtualProtect(site + 2, 5, PAGE_EXECUTE_READWRITE, &old);
        *(int32_t *)(site + 3) = (int32_t)(st - (site + 7));
        VirtualProtect(site + 2, 5, old, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    logf_("hr watch installed (allocator/command list Reset results)");
    return 1;
}

// --- 1.4: DRED (Device Removed Extended Data). Must be switched on before the game creates its D3D12 device.
typedef struct DRED_BC_NODE {
    const char *listA; const wchar_t *listW; const char *queueA; const wchar_t *queueW;
    void *list; void *queue; UINT32 count; const UINT32 *last; const int *ops; const struct DRED_BC_NODE *next;
} DRED_BC_NODE;
typedef struct { const DRED_BC_NODE *head; } DRED_BC_OUT;
typedef struct DRED_ALLOC_NODE { const char *nameA; const wchar_t *nameW; int type; const struct DRED_ALLOC_NODE *next; } DRED_ALLOC_NODE;
typedef struct { UINT64 va; const DRED_ALLOC_NODE *existing; const DRED_ALLOC_NODE *freed; } DRED_PF_OUT;
typedef struct IDred IDred;
typedef struct { HRESULT (WINAPI *QI)(IDred *, REFIID, void **); ULONG (WINAPI *AddRef)(IDred *); ULONG (WINAPI *Release)(IDred *);
                 HRESULT (WINAPI *GetAutoBreadcrumbsOutput)(IDred *, DRED_BC_OUT *);
                 HRESULT (WINAPI *GetPageFaultAllocationOutput)(IDred *, DRED_PF_OUT *); } IDredVtbl;
struct IDred { const IDredVtbl *v; };
static const GUID IID_Dred = {0x98931d33, 0x5ae8, 0x4791, {0xaa, 0x3c, 0x1a, 0x73, 0xa2, 0x93, 0x4e, 0x71}};
static const GUID IID_DredSettings = {0x82bc481c, 0x6b9b, 0x4030, {0xae, 0xdb, 0x7e, 0xe3, 0xd1, 0xdf, 0x1e, 0x63}};
static const char *op_name(int o) {
    static const char *n[] = {"SetMarker","BeginEvent","EndEvent","DrawInstanced","DrawIndexedInstanced","ExecuteIndirect","Dispatch",
        "CopyBufferRegion","CopyTextureRegion","CopyResource","CopyTiles","ResolveSubresource","ClearRenderTargetView",
        "ClearUnorderedAccessView","ClearDepthStencilView","ResourceBarrier","ExecuteBundle","Present","ResolveQueryData",
        "BeginSubmission","EndSubmission","DecodeFrame","ProcessFrames","AtomicCopyBufferUint","AtomicCopyBufferUint64",
        "ResolveSubresourceRegion","WriteBufferImmediate","DecodeFrame1","SetProtectedResourceSession","DecodeFrame2",
        "ProcessFrames1","BuildRaytracingAS","EmitRaytracingASPostbuildInfo","CopyRaytracingAS","DispatchRays",
        "InitializeMetaCommand","ExecuteMetaCommand","EstimateMotion","ResolveMotionVectorHeap","SetPipelineState1",
        "InitializeExtensionCommand","ExecuteExtensionCommand","DispatchMesh","EncodeFrame","ResolveEncoderOutputMetadata","Barrier"};
    return (o >= 0 && o < (int)(sizeof n / sizeof *n)) ? n[o] : "?";
}
static int g_dredOn;
static void dred_enable(void) {
    if (GetModuleHandleA("D3D12Core.dll")) logf_("DRED: D3D12 was already loaded before GfxDiag could switch DRED on (report may be empty)");
    HMODULE d = LoadLibraryA("d3d12.dll");
    HRESULT (WINAPI *gdi)(REFIID, void **) = d ? (void *)GetProcAddress(d, "D3D12GetDebugInterface") : NULL;
    ID3D12DeviceRemovedExtendedDataSettings *s = NULL;
    HRESULT hr = gdi ? gdi(&IID_DredSettings, (void **)&s) : E_FAIL;
    if (FAILED(hr) || !s) { logf_("DRED: not available (%#x)", (unsigned)hr); return; }
    ID3D12DeviceRemovedExtendedDataSettings_SetAutoBreadcrumbsEnablement(s, D3D12_DRED_ENABLEMENT_FORCED_ON);
    ID3D12DeviceRemovedExtendedDataSettings_SetPageFaultEnablement(s, D3D12_DRED_ENABLEMENT_FORCED_ON);
    ID3D12DeviceRemovedExtendedDataSettings_Release(s);
    g_dredOn = 1;
    logf_("DRED on (auto breadcrumbs + page fault reporting; diagnostic only, costs a little GPU time)");
}
static const char *hr_name(unsigned h) {
    switch (h) { case 0x887A0005: return "DXGI_ERROR_DEVICE_REMOVED"; case 0x887A0006: return "DXGI_ERROR_DEVICE_HUNG";
        case 0x887A0007: return "DXGI_ERROR_DEVICE_RESET"; case 0x887A0020: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
        case 0x887A0001: return "DXGI_ERROR_INVALID_CALL"; case 0x8007000E: return "E_OUTOFMEMORY"; case 0x80070057: return "E_INVALIDARG";
        case 0: return "S_OK"; default: return "?"; }
}
static uintptr_t g_devGlobal;   // address of the game's ID3D12Device* (found from its code)
static volatile LONG g_reported;
static void dred_report(void) {
    if (!g_devGlobal) { logf_("device: pointer not found"); return; }
    ID3D12Device *dev = *(ID3D12Device **)g_devGlobal;
    if (!dev) { logf_("device: null"); return; }
    HRESULT rr = ID3D12Device_GetDeviceRemovedReason(dev);
    logf_("device removed reason: %#x %s", (unsigned)rr, hr_name((unsigned)rr));
    IDred *dr = NULL;
    if (FAILED(ID3D12Device_QueryInterface(dev, &IID_Dred, (void **)&dr)) || !dr) { logf_("DRED: no data interface (was DRED on? %d)", g_dredOn); return; }
    DRED_BC_OUT bc = {0};
    HRESULT h = dr->v->GetAutoBreadcrumbsOutput(dr, &bc);
    if (FAILED(h)) logf_("DRED breadcrumbs: %#x", (unsigned)h);
    int nodes = 0, shown = 0;
    for (const DRED_BC_NODE *n = SUCCEEDED(h) ? bc.head : NULL; n && nodes < 4000; n = n->next, nodes++) {
        UINT32 last = n->last ? *n->last : 0;
        if (last >= n->count) continue;          // this command list finished on the GPU
        if (++shown > 12) continue;
        logf_("DRED: command list %p (%s / %ls) on queue %p (%s / %ls): GPU finished %u of %u ops", n->list,
              n->listA ? n->listA : "", n->listW ? n->listW : L"", n->queue, n->queueA ? n->queueA : "", n->queueW ? n->queueW : L"",
              last, n->count);
        UINT32 a = last > 12 ? last - 12 : 0, b = last + 8 < n->count ? last + 8 : n->count;
        for (UINT32 i = a; i < b; i++)
            logf_("    %s op %u: %s (%d)", i < last ? "done" : i == last ? "-->>" : "    ", i, op_name(n->ops[i]), n->ops[i]);
    }
    logf_("DRED: %d command lists recorded, %d not finished on the GPU%s", nodes, shown, shown > 12 ? " (first 12 shown)" : "");
    DRED_PF_OUT pf = {0};
    h = dr->v->GetPageFaultAllocationOutput(dr, &pf);
    if (FAILED(h)) logf_("DRED page fault: %#x", (unsigned)h);
    else {
        logf_("DRED page fault GPU address: %#llx%s", (unsigned long long)pf.va, pf.va ? "" : " (none: not a page fault)");
        int k = 0;
        for (const DRED_ALLOC_NODE *a = pf.existing; a && k < 20; a = a->next, k++)
            logf_("    allocation at that address (alive): type %d %s %ls", a->type, a->nameA ? a->nameA : "", a->nameW ? a->nameW : L"");
        k = 0;
        for (const DRED_ALLOC_NODE *a = pf.freed; a && k < 20; a = a->next, k++)
            logf_("    allocation at that address (recently FREED): type %d %s %ls", a->type, a->nameA ? a->nameA : "", a->nameW ? a->nameW : L"");
    }
    dr->v->Release(dr);
}
// The game's HRESULT check at +0x268b5c0 calls the ERR_GFX_STATE handler (+0x26cdd90) from +0x268b5db when
// hr is DEVICE_REMOVED/HUNG/RESET or DRIVER_INTERNAL_ERROR. We log first, then let the game continue as normal.
void __attribute__((used)) gd_fatal(int hr, uintptr_t caller) {
    char c[160]; addr_name(caller, c, sizeof c);
    logf_("ERR_GFX_STATE coming: a D3D12/DXGI call returned %#x %s (checked by the game after the call that returns to %s)",
          (unsigned)hr, hr_name((unsigned)hr), c);
    if (!InterlockedExchange(&g_reported, 1)) dred_report();
}
static int install_fatal_watch(int quiet) {
    uintptr_t e = g_exe = (uintptr_t)GetModuleHandleA(NULL);
    uint8_t *s = (uint8_t *)e + 0x268b5db, *dl = (uint8_t *)e + 0x2685df4;
    if (s[0] != 0xE8 || (uint8_t *)s + 5 + *(int32_t *)(s + 1) != (uint8_t *)e + 0x26cdd90 || s[-2] != 0x75 ||
        dl[0] != 0x48 || dl[1] != 0x8B || dl[2] != 0x0D) { if (!quiet) logf_("fatal watch: game code differs, not installed"); return 0; }
    g_devGlobal = (uintptr_t)dl + 7 + *(int32_t *)(dl + 3);
    uint8_t *pg = near_page(); if (!pg) { logf_("fatal watch: no near page"); return -1; }
    uint8_t *c = pg + 128;
    *c++ = 0x51;                                             // push rcx
    *c++ = 0x48; *c++ = 0x83; *c++ = 0xEC; *c++ = 0x20;      // sub rsp, 0x20
    *c++ = 0x48; *c++ = 0x8B; *c++ = 0x54; *c++ = 0x24; *c++ = 0x58;   // mov rdx, [rsp+0x58]  (return address into the caller)
    *c++ = 0x48; *c++ = 0xB8; *(uint64_t *)c = (uint64_t)(uintptr_t)&gd_fatal; c += 8;   // mov rax, gd_fatal
    *c++ = 0xFF; *c++ = 0xD0;                                // call rax
    *c++ = 0x48; *c++ = 0x83; *c++ = 0xC4; *c++ = 0x20;      // add rsp, 0x20
    *c++ = 0x59;                                             // pop rcx
    *c++ = 0x48; *c++ = 0xB8; *(uint64_t *)c = (uint64_t)(e + 0x26cdd90); c += 8;           // mov rax, original handler
    *c++ = 0xFF; *c++ = 0xE0;                                // jmp rax
    DWORD old; VirtualProtect(s, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t *)(s + 1) = (int32_t)((pg + 128) - (s + 5));
    VirtualProtect(s, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    logf_("fatal watch installed (ERR_GFX_STATE path), device pointer at RDR2.exe+%#llx", (unsigned long long)(g_devGlobal - e));
    return 1;
}

// --- 1.5: find which call removes the device
static ID3D12Device *g_dev;
static void log_hooks(const char *why);
static volatile LONG g_removedSeen, g_failN;
static void check_removed(const char *fn, void *ret, HRESULT callHr) {
    if (g_removedSeen || !g_dev) return;
    HRESULT r = ID3D12Device_GetDeviceRemovedReason(g_dev);
    if (r == S_OK || InterlockedExchange(&g_removedSeen, 1)) return;
    char c[160]; addr_name((uintptr_t)ret, c, sizeof c);
    logf_("DEVICE REMOVED (reason %#x %s) during %s (returned %#x), called from %s, thread %lu", (unsigned)r, hr_name((unsigned)r),
          fn, (unsigned)callHr, c, GetCurrentThreadId());
    CONTEXT ctx; RtlCaptureContext(&ctx); walk(&ctx, "removed");
}
static void log_fail(const char *fn, void *ret, HRESULT hr) {
    if (SUCCEEDED(hr) || InterlockedIncrement(&g_failN) > 60) return;
    char c[160]; addr_name((uintptr_t)ret, c, sizeof c);
    logf_("FAILED: %s returned %#x %s, called from %s, thread %lu", fn, (unsigned)hr, hr_name((unsigned)hr), c, GetCurrentThreadId());
    if (g_failN <= 10) { CONTEXT ctx; RtlCaptureContext(&ctx); walk(&ctx, "fail"); }
}
static HRESULT (STDMETHODCALLTYPE *o_Close)(ID3D12GraphicsCommandList *);
static HRESULT STDMETHODCALLTYPE h_Close(ID3D12GraphicsCommandList *l) {
    HRESULT hr = o_Close(l); void *ra = __builtin_return_address(0);
    log_fail("CommandList::Close", ra, hr); check_removed("CommandList::Close", ra, hr); return hr;
}
static void (STDMETHODCALLTYPE *o_Exec)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *);
static void STDMETHODCALLTYPE h_Exec(ID3D12CommandQueue *q, UINT n, ID3D12CommandList *const *ls) {
    o_Exec(q, n, ls); check_removed("CommandQueue::ExecuteCommandLists", __builtin_return_address(0), S_OK);
}
static HRESULT (STDMETHODCALLTYPE *o_Signal)(ID3D12CommandQueue *, ID3D12Fence *, UINT64);
static HRESULT STDMETHODCALLTYPE h_Signal(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 v) {
    HRESULT hr = o_Signal(q, f, v); void *ra = __builtin_return_address(0);
    log_fail("CommandQueue::Signal", ra, hr); check_removed("CommandQueue::Signal", ra, hr); return hr;
}
static volatile ULONGLONG g_lastPresent = 0;   // 1.7: last frame presented (hang detection)
static HRESULT (STDMETHODCALLTYPE *o_Present)(IDXGISwapChain3 *, UINT, UINT);
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain3 *sc, UINT si, UINT fl) {
    g_lastPresent = GetTickCount64();
    HRESULT hr = o_Present(sc, si, fl); void *ra = __builtin_return_address(0);
    log_fail("SwapChain::Present", ra, hr); check_removed("SwapChain::Present", ra, hr); return hr;
}
static HRESULT (STDMETHODCALLTYPE *o_Present1)(IDXGISwapChain3 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
static HRESULT STDMETHODCALLTYPE h_Present1(IDXGISwapChain3 *sc, UINT si, UINT fl, const DXGI_PRESENT_PARAMETERS *pp) {
    g_lastPresent = GetTickCount64();
    HRESULT hr = o_Present1(sc, si, fl, pp); void *ra = __builtin_return_address(0);
    log_fail("SwapChain::Present1", ra, hr); check_removed("SwapChain::Present1", ra, hr); return hr;
}
static void sc_state(IDXGISwapChain3 *sc, const char *when) {
    DXGI_SWAP_CHAIN_DESC1 d = {0}; BOOL fs = FALSE;
    IDXGISwapChain3_GetDesc1(sc, &d); IDXGISwapChain3_GetFullscreenState(sc, &fs, NULL);
    logf_("  swap chain %s: %u buffers %ux%u fmt %d effect %d flags %#x, exclusive fullscreen %d", when, d.BufferCount, d.Width, d.Height,
          d.Format, d.SwapEffect, d.Flags, fs);
}
static HRESULT (STDMETHODCALLTYPE *o_Resize)(IDXGISwapChain3 *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static HRESULT STDMETHODCALLTYPE h_Resize(IDXGISwapChain3 *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    void *ra = __builtin_return_address(0); char c[160]; addr_name((uintptr_t)ra, c, sizeof c);
    logf_("ResizeBuffers(count %u, %ux%u, fmt %d, flags %#x) from %s", n, w, h, f, fl, c);
    sc_state(sc, "before");
    if (g_dev) logf_("  device state before: %#x", (unsigned)ID3D12Device_GetDeviceRemovedReason(g_dev));
    log_hooks("at ResizeBuffers");
    HRESULT hr = o_Resize(sc, n, w, h, f, fl);
    logf_("  ResizeBuffers returned %#x %s", (unsigned)hr, hr_name((unsigned)hr));
    if (SUCCEEDED(hr)) sc_state(sc, "after");
    check_removed("SwapChain::ResizeBuffers", ra, hr); return hr;
}
static HRESULT (STDMETHODCALLTYPE *o_Resize1)(IDXGISwapChain3 *, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT *, IUnknown *const *);
static HRESULT STDMETHODCALLTYPE h_Resize1(IDXGISwapChain3 *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT *m, IUnknown *const *q) {
    void *ra = __builtin_return_address(0); char c[160]; addr_name((uintptr_t)ra, c, sizeof c);
    logf_("ResizeBuffers1(count %u, %ux%u, fmt %d, flags %#x) from %s", n, w, h, f, fl, c);
    HRESULT hr = o_Resize1(sc, n, w, h, f, fl, m, q);
    logf_("  ResizeBuffers1 returned %#x %s", (unsigned)hr, hr_name((unsigned)hr));
    check_removed("SwapChain::ResizeBuffers1", ra, hr); return hr;
}
static HRESULT (STDMETHODCALLTYPE *o_SetFs)(IDXGISwapChain3 *, BOOL, IDXGIOutput *);
static HRESULT STDMETHODCALLTYPE h_SetFs(IDXGISwapChain3 *sc, BOOL fs, IDXGIOutput *o) {
    void *ra = __builtin_return_address(0); char c[160]; addr_name((uintptr_t)ra, c, sizeof c);
    HRESULT hr = o_SetFs(sc, fs, o);
    logf_("SetFullscreenState(%d) from %s returned %#x", fs, c, (unsigned)hr);
    check_removed("SwapChain::SetFullscreenState", ra, hr); return hr;
}
static void vpatch(void **vt, size_t off, void *fn, void **orig, const char *name) {
    void **slot = (void **)((uint8_t *)vt + off);
    if (*slot == fn) return;
    char nm[160]; addr_name((uintptr_t)*slot, nm, sizeof nm);
    *orig = *slot; DWORD old;
    VirtualProtect(slot, 8, PAGE_READWRITE, &old); *slot = fn; VirtualProtect(slot, 8, old, &old);
    logf_("  wrapped %s (was %s)", name, nm);
}

// who has an inline hook on a function: follow jmp chains from its first bytes
static void hook_chain(const char *name, void *fn) {
    uint8_t *p = fn; char line[900]; int n = snprintf(line, sizeof line, "  hooks on %s:", name);
    for (int hop = 0; hop < 8 && p && !IsBadReadPtr(p, 16); hop++) {
        uint8_t *nx = NULL;
        if (p[0] == 0xE9) nx = p + 5 + *(int32_t *)(p + 1);
        else if (p[0] == 0xEB) nx = p + 2 + (int8_t)p[1];
        else if (p[0] == 0xFF && p[1] == 0x25) { void **slot = (void **)(p + 6 + *(int32_t *)(p + 2)); if (!IsBadReadPtr(slot, 8)) nx = *slot; }
        else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) nx = *(uint8_t **)(p + 2);
        else if (p[0] == 0x49 && p[1] == 0xBB && p[10] == 0x41 && p[11] == 0xFF && p[12] == 0xE3) nx = *(uint8_t **)(p + 2);
        else if (p[0] == 0x68 && p[5] == 0xC7 && p[6] == 0x44 && p[7] == 0x24 && p[8] == 0x04 && p[13] == 0xC3)
            nx = (uint8_t *)((uintptr_t)*(uint32_t *)(p + 1) | ((uintptr_t)*(uint32_t *)(p + 9) << 32));
        if (!nx) break;
        char a[160]; addr_name((uintptr_t)nx, a, sizeof a);
        n += snprintf(line + n, sizeof line - n, " -> %s", a);
        if (n >= (int)sizeof line - 170) break;
        p = nx;
    }
    if (p == fn) n += snprintf(line + n, sizeof line - n, " none (starts %02x %02x %02x %02x %02x)", p[0], p[1], p[2], p[3], p[4]);
    logf_("%s", line);
}
static void log_hooks(const char *why) {
    logf_("inline hooks (%s), first detour of each chain:", why);
    if (o_Present) hook_chain("SwapChain::Present", (void *)o_Present);
    if (o_Resize) hook_chain("SwapChain::ResizeBuffers", (void *)o_Resize);
    if (o_Resize1) hook_chain("SwapChain::ResizeBuffers1", (void *)o_Resize1);
    if (o_Exec) hook_chain("CommandQueue::ExecuteCommandLists", (void *)o_Exec);
    if (o_Close) hook_chain("CommandList::Close", (void *)o_Close);
}
static LRESULT CALLBACK dummy_wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static int install_api_watch(void) {
    if (!g_devGlobal || !*(void **)g_devGlobal) return 0;
    g_dev = *(ID3D12Device **)g_devGlobal; ID3D12Device_AddRef(g_dev);
    logf_("installing API watch on the game's D3D12 device");
    ID3D12CommandQueue *q = NULL; ID3D12CommandAllocator *al = NULL; ID3D12GraphicsCommandList *cl = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(ID3D12Device_CreateCommandQueue(g_dev, &qd, &IID_ID3D12CommandQueue, (void **)&q)) ||
        FAILED(ID3D12Device_CreateCommandAllocator(g_dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&al)) ||
        FAILED(ID3D12Device_CreateCommandList(g_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl))) {
        logf_("API watch: could not create probe objects"); return -1; }
    ID3D12GraphicsCommandList_Close(cl);
    vpatch(*(void ***)cl, offsetof(ID3D12GraphicsCommandListVtbl, Close), (void *)h_Close, (void **)&o_Close, "CommandList::Close");
    vpatch(*(void ***)q, offsetof(ID3D12CommandQueueVtbl, ExecuteCommandLists), (void *)h_Exec, (void **)&o_Exec, "CommandQueue::ExecuteCommandLists");
    vpatch(*(void ***)q, offsetof(ID3D12CommandQueueVtbl, Signal), (void *)h_Signal, (void **)&o_Signal, "CommandQueue::Signal");
    // a tiny hidden swap chain gives the DXGI swap chain vtable (shared with the game's swap chain)
    WNDCLASSA wc = {0}; wc.lpfnWndProc = dummy_wp; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "GfxDiagProbe";
    RegisterClassA(&wc);
    HWND hw = CreateWindowA("GfxDiagProbe", "", WS_POPUP, 0, 0, 8, 8, NULL, NULL, wc.hInstance, NULL);
    IDXGIFactory2 *f = NULL; IDXGISwapChain1 *sc1 = NULL; IDXGISwapChain3 *sc = NULL;
    HMODULE dx = GetModuleHandleA("dxgi.dll");
    HRESULT (WINAPI *cf)(UINT, REFIID, void **) = dx ? (void *)GetProcAddress(dx, "CreateDXGIFactory2") : NULL;
    DXGI_SWAP_CHAIN_DESC1 d = {0}; d.Width = 8; d.Height = 8; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (hw && cf && SUCCEEDED(cf(0, &IID_IDXGIFactory2, (void **)&f)) &&
        SUCCEEDED(IDXGIFactory2_CreateSwapChainForHwnd(f, (IUnknown *)q, hw, &d, NULL, NULL, &sc1)) &&
        SUCCEEDED(IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&sc))) {
        void **vt = *(void ***)sc;
        vpatch(vt, offsetof(IDXGISwapChain3Vtbl, Present), (void *)h_Present, (void **)&o_Present, "SwapChain::Present");
        vpatch(vt, offsetof(IDXGISwapChain3Vtbl, Present1), (void *)h_Present1, (void **)&o_Present1, "SwapChain::Present1");
        vpatch(vt, offsetof(IDXGISwapChain3Vtbl, ResizeBuffers), (void *)h_Resize, (void **)&o_Resize, "SwapChain::ResizeBuffers");
        vpatch(vt, offsetof(IDXGISwapChain3Vtbl, ResizeBuffers1), (void *)h_Resize1, (void **)&o_Resize1, "SwapChain::ResizeBuffers1");
        vpatch(vt, offsetof(IDXGISwapChain3Vtbl, SetFullscreenState), (void *)h_SetFs, (void **)&o_SetFs, "SwapChain::SetFullscreenState");
    } else logf_("API watch: probe swap chain failed, Present/ResizeBuffers not watched");
    if (sc) IDXGISwapChain3_Release(sc);
    if (sc1) IDXGISwapChain1_Release(sc1);
    if (f) IDXGIFactory2_Release(f);
    if (hw) DestroyWindow(hw);
    ID3D12GraphicsCommandList_Release(cl); ID3D12CommandAllocator_Release(al); ID3D12CommandQueue_Release(q);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    logf_("API watch installed");
    log_hooks("at start");
    return 1;
}


// all threads' call stacks (for hangs): automatically when no frame was presented for 5 s (1.7), Ctrl+Shift+F12, or automatically once if no GPU memory is used 40 s after start
static void dump_threads(const char *why) {
    logf_("THREAD DUMP (%s)", why);
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (sn == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te; DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(sn, &te); ok; ok = Thread32Next(sn, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th, &c)) { logf_(" thread %lu:", te.th32ThreadID); walk(&c, "t"); }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(sn);
}

// --- error box watcher
static HWND g_seen[16]; static int g_nseen;
static BOOL CALLBACK child_text(HWND h, LPARAM lp) {
    char t[1024]; if (GetWindowTextA(h, t, sizeof t) > 0) logf_("  box text: %s", t);
    (void)lp; return TRUE;
}
static BOOL CALLBACK top_win(HWND h, LPARAM lp) {
    DWORD pid = 0, tid = GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    char cls[64]; GetClassNameA(h, cls, sizeof cls);
    if (strcmp(cls, "#32770")) return TRUE;
    for (int i = 0; i < g_nseen; i++) if (g_seen[i] == h) return TRUE;
    if (g_nseen < 16) g_seen[g_nseen++] = h;
    char title[256] = ""; GetWindowTextA(h, title, sizeof title);
    logf_("ERROR BOX shown by thread %lu, title: %s", tid, title);
    EnumChildWindows(h, child_text, 0);
    { char w[160]; snprintf(w, sizeof w, "  at error box [low since last line: commit free %llu MB, game peak %llu MB]: ", g_minFree >> 20, g_maxGame >> 20); mem_line(w); }
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (th && tid != GetCurrentThreadId()) {
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th, &c)) walk(&c, "box");
            ResumeThread(th);
        }
    }
    if (th) CloseHandle(th);
    if (!InterlockedExchange(&g_reported, 1)) dred_report();
    logf_("modules at error:"); log_modules();
    (void)lp; return TRUE;
}

// lowest free commit / highest game commit seen between log lines (sampled every 50 ms)
static void fast_sample(void) {
    MEMORYSTATUSEX ms = {0}; ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
    PROCESS_MEMORY_COUNTERS_EX pm = {0}; pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
    if (ms.ullAvailPageFile < g_minFree) g_minFree = ms.ullAvailPageFile;
    if (pm.PrivateUsage > g_maxGame) g_maxGame = pm.PrivateUsage;
}
static DWORD WINAPI worker(LPVOID p) {
    (void)p;
    int hw = 0, fw = 0, aw = 0;
    dred_enable();
    for (int t = 0;; t++) {
        Sleep(50);
        if (!hw && t % 2 == 0) { hw = install_hr_watch(t < 1200); if (!hw && t >= 1200) hw = -1; }   // game code is decrypted shortly after start
        if (!fw && t % 2 == 1) { fw = install_fatal_watch(t < 1200); if (!fw && t >= 1200) fw = -1; }
        if (fw == 1 && !aw && t >= 60 && t % 10 == 0) aw = install_api_watch();
        fast_sample();
        if (t % 5 == 0) EnumWindows(top_win, 0);
        if (t == 100) { init_dxgi(); logf_("modules loaded:"); log_modules(); }
        if ((GetAsyncKeyState(VK_F12) & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
            dump_threads("Ctrl+Shift+F12"); Sleep(1000); }
        if (t == 800 && g_ad) { DXGI_QUERY_VIDEO_MEMORY_INFO l = {0};
            if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(g_ad, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &l)) && l.CurrentUsage == 0)
                dump_threads("no GPU memory in use 40 s after start: startup looks stuck"); }
        {   // 1.7: hang detection: no frame presented for 5 s -> dump all thread stacks (max 3 times)
            static int hangDumps = 0, inHang = 0;
            ULONGLONG lp = g_lastPresent, nowT = GetTickCount64();
            if (lp && nowT - lp > 5000) {
                if (!inHang && hangDumps < 3) { inHang = 1; hangDumps++; dump_threads("no frame presented for 5 s: game looks hung"); }
            } else inHang = 0;
        }
        if (t >= 100 && t % 40 == 0) {
            char why[96]; snprintf(why, sizeof why, "[2 s low: commit free %llu MB, game commit peak %llu MB] ", g_minFree >> 20, g_maxGame >> 20);
            g_minFree = ~0ull; g_maxGame = 0;
            mem_line(why);
        }
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) {
    (void)p;
    if (r == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_lk);
        GetModuleFileNameA(h, g_dir, MAX_PATH);
        char *s = strrchr(g_dir, '\\'); if (s) *s = 0;
        char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%s\\GfxDiag.log", g_dir);
        g_log = fopen(lp, "w");
        logf_("GfxDiag 1.7 loaded (observer; watches D3D12 Reset results, the ERR_GFX_STATE path, swap chain/queue calls; DRED on)");
        AddVectoredExceptionHandler(0, veh);   // first-chance: sees exceptions even if a crash handler later swallows them
        CreateThread(NULL, 0, worker, NULL, 0, NULL);
    }
    return TRUE;
}
