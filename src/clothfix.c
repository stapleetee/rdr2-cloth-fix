// RDR2 High-FPS Cloth Fix 1.5-beta2 (stages: experimental -> dev -> beta -> release)
// Character cloth pins come from the game (phVerletCloth NumPinVerts: pins = first n verts, read at the
// skinning call 0x29f987f in every path B simulation); before 1.5 they were inferred.
// Build: -DCLOTHFIX_DEV = test keys and statistics, -DCLOTHFIX_HOT = DiagLoader hot plugin (experimental only).
// Makes cloth (coats, straps, manes...) behave at any frame rate like it does at 30 FPS, smoothly.
// Verified against RDR2 1.0.1491.50 (Steam). All game locations are found by byte patterns, each of which must
// match exactly once. Other game versions are not blocked (the log warns): the patterns do not cover the
// game structure offsets used below, so an untested version can crash.
//
// How it works:
//  * The game simulates every cloth piece once per rendered frame with a fixed step, so above
//    30 FPS cloth runs too many steps per second and goes limp/stiff.
//  * Character cloth (clothes, horse manes) is simulated only RefHz times per second per piece. On the
//    frames in between, the game's cloth job still runs (render copies, flags, bookkeeping), but its
//    simulation call and its per-frame correction are skipped ("held").
//  * World cloth (tents, flags, gun straps, gear) keeps the game's own rate by default: the game
//    already simulates it only every few frames.
//  * On held frames, and on frames where the game itself skips world cloth, the cloth shows a blend
//    between the last two simulated shapes, applied as an offset on top of the cloth positions and
//    removed again before the next simulation, so physics only ever sees its real state.
//  * Slow motion (dead eye etc.) is left to the game.
//
// Game locations (b1491.50 rvas): job queue 0x2d272b7 (instance at job+0x30, type at inst+0x204),
// job wrapper 0x2d28a5c, simulation calls 0x29fa51d (path A, world cloth -> 0x29fa7b8) and 0x29f9365
// (path B, character cloth -> 0x29f94b8), path A skip test 0x29fa44f (in 0x29fa3dc), core step calls
// 0x28cd9bf / 0x28ccc3a (-> 0x28ccc48; positions float4[] at [cloth+0], count at +0x50), per-frame
// correction calls 0x29f77cd / 0x29f7883 (-> 0x28c92a4).
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#ifdef CLOTHFIX_HOT
// Built as a DiagLoader hot plugin (ClothFixHot.dll in the hot folder): load/unload/reload while the game
// runs. All code patches go through the loader so they are undone on unload. Needs ClothFix.asi removed
// from the game folder (both patch the same places; this one refuses to install next to it).
#include "hotplug.h"
static const HotHost *g_h;
static volatile LONG g_stop = 0;
static HANDLE g_thr;
#define CF_EXPORT __declspec(dllexport)
#endif

#define CF_VER "1.6-beta1"
#define CF_TESTED "1.0.1491.50"
#define INST_N 1024
#define MAX_CLOTHS 4   // cloth arrays tracked per instance
// One record per cloth instance. slot: last time it was queued; lastSim: last time we picked it for a
// physics step; simQpc / prevSim: times of its last two real simulations; credit: physics steps owed;
// pk: path seen (1 = A world cloth, 2 = B character cloth); ty: game cloth type; mob/hasP/p0: has it moved.
static struct { void *key; int64_t slot; int64_t lastSim; int64_t simQpc; int64_t prevSim; float credit; int pk; int ty; int mob; int hasP; float p0[3]; void *cloths[MAX_CLOTHS]; int ncnt[MAX_CLOTHS]; int ncl; int norec;
    void *owner; int okind; uint32_t omodel, ospecies; int64_t otime; int gr; uint8_t *oent; int mounted;   // owner ped and its kind (OW_*), gr: ran at the game rate
   
#ifdef CLOTHFIX_DEV
    volatile LONG calls, sims, held; float pc[3]; volatile LONG onew; int nbone; int bones[8];
#endif
} g_inst[INST_N];
static float g_ref = 30.0f;
static volatile LONG g_enabled = 1;
static int64_t g_qpf = 1;
static void *g_jobFn = NULL;              // game's cloth job wrapper
static volatile uint64_t g_hits = 0, g_skips = 0;
#ifdef CLOTHFIX_DEV
static void *volatile g_excl = NULL;     // F12: piece excluded from the fix
#endif
uint64_t g_back = 0;                      // return address after the job-queue patch (used by asm)
static char g_dir[MAX_PATH];
static FILE *g_log;
static int g_logStats = 0;

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

static DWORD g_tls = TLS_OUT_OF_INDEXES;
static volatile LONG g_holdA = 0, g_holdB = 0, g_interp = 0, g_skipSeen = 0, g_skipBlend = 0, g_pinFrames = 0;
uint64_t g_simA = 0, g_simB = 0, g_coreA = 0, g_coreB = 0;   // original call targets (used by asm)
static float g_lead = 0.5f;   // 0 = pure interpolation (one step behind), 1 = extrapolation (no delay)
static int g_interpOn = 1, g_interpA = 1, g_interpB = 1, g_pinFollow = 1;
static volatile LONG g_skinCalls = 0;   // A: world cloth (straps, gear, tents), B: character cloth (clothes, manes)

typedef struct { void *cloth; int n; float *pold, *pnew, *pw, *kv, *kd; int valid; uint64_t used;
                 float *pre; uint8_t *pin; int pinObs, npin; float *off; int *nearv; int nearN, fm; float *dv; float shape; int shapeN; int *knn; int nearK;
                 int gpin; int okind; int strap; uint8_t *gdrv;   // strap: gun strap (world cloth type 8), gdrv: per vertex, frames the game moved it between its steps
                 // probe1: skinning call args seen last time, per-frame body-target motion, arg changes
                 float *sim, *bo, *bn, *tg, *last, *last2; int lastOk2; float R[9]; int bdHave, tgFresh, disp, lastOk; double mStep, mHeld; int nStep, nHeld;
                 uint64_t sk[8]; void *skOwnM; float *skPrev; int skN, skHave; volatile LONG skCalls, skHeld, skChg, skChgMask, skMotN; float skMotSum, skMotMax; } ClothBuf;   // gpin: pin count read from the game (-1 = not yet, pins inferred)
// Follow mode (fm, character cloth with pinned vertices): each free vertex is shown relative to its nearest
// pinned vertex, so the whole cloth moves with the body every frame and only its swing runs at RefHz.
// off[i]: offset vector currently added to vertex i.
// pin[i]: vertex i was never moved by the core physics step (pinned to the body: inverse mass 0), seen
// over pinObs real steps. Pinned vertices never get a blend offset; with PinFollow they follow the body
// every frame (bandanas, collars: the game re-pins them to the skinned pose in the simulation call).
// kv[i]: blend factor applied to vertex i, kd[i]: its last change, pw: positions after our last write
#define CB_N 2048   // blend buffers; world cloth is blended too, and towns have ~300 cloth instances
static ClothBuf g_cb[CB_N];
static SRWLOCK g_cbLock = SRWLOCK_INIT;
// Per-job context (thread local while the game's job runs). alpha: blend progress for held frames;
// alpha2: progress since the piece's last REAL simulation (frames where the game skips world cloth).
typedef struct { int idx; int hold; float alpha; float alpha2; int path; int called; int pinOnly; int rendSeen; } JobCtx;

static volatile LONG g_rdCalls = 0, g_rdDest = 0, g_rdMatch = 0, g_rdNoCtx = 0, g_corrBefore = 0, g_corrAfter = 0, g_corrNoCtx = 0;
static int inst_find(void *inst) {
    uint64_t h = ((uintptr_t)inst >> 4) * 0x9E3779B97F4A7C15ull;
    for (int k = 0; k < 32; k++) { int i = (int)((h >> 54) + k) & (INST_N - 1); if (g_inst[i].key == inst) return i; }
    return -1;
}
static ClothBuf *cb_get(void *cloth, int create) {
    ClothBuf *r = NULL, *freeSlot = NULL; uint64_t now = GetTickCount64();
    AcquireSRWLockExclusive(&g_cbLock);
    uint64_t h = ((uintptr_t)cloth >> 4) * 0x9E3779B97F4A7C15ull;
    for (int k = 0; k < 64 && !r; k++) {
        ClothBuf *c = &g_cb[(int)((h >> 55) + k) & (CB_N - 1)];
        if (c->cloth == cloth) r = c;
        else if ((!c->cloth || now - c->used > 10000) && !freeSlot) freeSlot = c;   // empty, or unused for 10 s
    }
    if (!r && create && freeSlot) { r = freeSlot; r->cloth = cloth; r->n = 0; r->valid = 0; r->skHave = 0; }   // old arrays are freed on resize
    if (r) r->used = now;
    ReleaseSRWLockExclusive(&g_cbLock);
    return r;
}
// ---- exp15: owner of each character cloth piece (deterministic, read from the game) ----
// Path B instance [inst+0x1c0] = owner ped. The game's own cloth callbacks read it as a ped (0x6d6860: model hash
// [[ped+0x20]+0x60] compared with player_zero; ped component table indexed by [ped+0x9c]). The checks below copy
// the game's natives: IS_PED_HUMAN (0xfda3d8: table slot 0 empty), IS_PED_A_PLAYER (0xcc8cec: slot 0xf0 set),
// _IS_THIS_MODEL_A_HORSE (0xfde614: archetype type [+0xa3]&7 == 6 (ped) and species [+0x300] == "species_horse").
// Every offset is read from the game code by pattern at install; if one is missing, owners stay "unknown".
enum { OW_UNKNOWN = 0, OW_PLAYER, OW_HUMAN, OW_HORSE, OW_ANIMAL, OW_NONE };
static const char *const OW_NAME[] __attribute__((unused)) = { "unknown", "player", "human", "horse", "animal", "none" };
static int g_ownOk = 0, g_ownerRule = 1;            // ownerRule (F9): cloth on horses/animals gets the mane handling
static int g_offOwner = 0x1c0, g_offArch = 0x20, g_offHash = 0x60, g_offPedIdx = 0x9c, g_pedEnt = 0x148, g_slotPlayer = -1;
static int g_offMiType = 0xa3, g_miMask = 7, g_miPed = 6, g_offSpecies = 0x300;
static uint32_t g_idxMask = 0x1ffff, g_horseSpecies = 0, g_playerZero = 0;
static int32_t *g_pedBase = NULL; static uint8_t **g_pedTab = NULL; static uint32_t *g_pzGlobal = NULL;
static int readable(const void *p, size_t n) {
    uintptr_t a = (uintptr_t)p;
    if (a < 0x10000 || a > 0x7FFFFFFEFFFFull) return 0;
    while (n > 0) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            || !(mi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return 0;
        uintptr_t end = (uintptr_t)mi.BaseAddress + mi.RegionSize;
        if (a + n <= end) return 1;
        n -= end - a; a = end;
    }
    return 1;
}
static uint8_t *g_lastEnt;
static int owner_kind(void *ped, uint32_t *model, uint32_t *species) {
    *model = 0; *species = 0; g_lastEnt = NULL;
    if (!ped) return OW_NONE;
    if (!g_ownOk || ((uintptr_t)ped & 7) || !readable(ped, (size_t)(g_offPedIdx > g_offArch ? g_offPedIdx : g_offArch) + 8)) return OW_UNKNOWN;
    uint8_t *arch = *(uint8_t **)((uint8_t *)ped + g_offArch);
    int top = g_offSpecies > g_offHash ? g_offSpecies : g_offHash; if (g_offMiType > top) top = g_offMiType;
    if (!arch || ((uintptr_t)arch & 7) || !readable(arch, (size_t)top + 4)) return OW_UNKNOWN;
    *model = *(uint32_t *)(arch + g_offHash);
    if ((arch[g_offMiType] & g_miMask) != g_miPed) return OW_UNKNOWN;   // owner is not a ped
    *species = *(uint32_t *)(arch + g_offSpecies);
    if (*species == g_horseSpecies) return OW_HORSE;
    uint8_t *tab = *g_pedTab;
    uint32_t id = (*(uint32_t *)((uint8_t *)ped + g_offPedIdx) & g_idxMask) - (uint32_t)*g_pedBase;
    if (!tab || id > g_idxMask) return OW_UNKNOWN;
    uint8_t *e = tab + (size_t)id * (size_t)g_pedEnt;
    if (!readable(e, (size_t)g_pedEnt)) return OW_UNKNOWN;
    g_lastEnt = e;
    if (*(void **)e != NULL) return OW_ANIMAL;   // IS_PED_HUMAN is false
    return (g_slotPlayer >= 0 && *(void **)(e + g_slotPlayer) != NULL) ? OW_PLAYER : OW_HUMAN;
}
// dev15: is the owner riding? Same test as IS_PED_ON_MOUNT (0xcc857c): ped table entry +0x128 = mount component
// (low bit is a flag), its [+0x10] bit 4 set = mounted. Entry address comes from owner_kind's checked lookup.
static int g_mountMode = 0;   // F10: 0 = same as on foot, 1 = game rate while riding, 2 = keep the per-frame correction while riding
static int ped_mounted(const uint8_t *e) {
    if (!e) return 0;
    uintptr_t m = *(const uintptr_t *)(e + 0x128) & ~(uintptr_t)1;
    if (!m || (m & 7)) return 0;
    return (*(const uint32_t *)(m + 0x10) >> 4) & 1;
}
static float g_lineShape = 0.3f;   // INI PinLineShape: pieces with more line-like pins (manes) get no pin handling
// Pinned vertices get no blend offset, except on line-like pieces (manes): there everything is blended as in 1.4.
// Mane-like piece: pins roughly on a line AND some of the game's pins actually move (partial pins; mane 55 game
// pins, 52 really fixed). Flat-pinned coats have line-like pins too, but all their game pins hold.
static int g_lineMode = 0;
static int g_rotMode = 1;
static int g_corrFollow = 0;   // dev11 test (F9): follow-mode pieces keep the game's per-frame body correction on held frames   // dev10 test (F9): 0 = one rotation from all pins, 1 = none (translation only), 2 = local (8 nearest pins)   // dev9 test (F9): 0 = line-like pieces use pin follow with a swing-only rotation, 1 = plain blend (mane rule)
static int is_mane(const ClothBuf *c) { if (g_ownerRule && g_ownOk) return c->okind == OW_HORSE || c->okind == OW_ANIMAL; return g_lineMode == 1 && c->shape < g_lineShape; }
// dev14: body display for character cloth except on horses/animals (those keep the mane handling, owner rule)
static int inst_animal(int idx) { return g_ownerRule && g_ownOk && (g_inst[idx].okind == OW_HORSE || g_inst[idx].okind == OW_ANIMAL); }
static int g_maneGame = 0;
// Gun straps: the game re-attaches a strap's ends to the weapon EVERY frame (0x114a65c writes vertices 0-7 from two
// strap bones of the weapon), also on frames where it skips the strap simulation. Those vertices must stay exactly
// where the game puts them; blending them pulled the ends off the gun. A strap vertex the game changes on two
// skipped frames counts as game-driven (gdrv >= 2) and is treated as a pin.
static int is_pin(const ClothBuf *c, int i) {
    if (c->strap) return c->gdrv && c->gdrv[i] >= 2;
    return c->pinObs > 0 && c->pin[i] && !is_mane(c);
}
// (Re)allocate a buffer's arrays for n vertices. Returns 0 on failure.
static int cb_ensure(ClothBuf *c, int n) {
    if (c->n == n && c->pold) return 1;
    free(c->pold); free(c->pnew); free(c->pw); free(c->kv); free(c->kd); free(c->pre); free(c->pin); free(c->off); free(c->nearv); free(c->dv); free(c->knn); c->knn = NULL; c->nearK = 0;
    free(c->gdrv); c->gdrv = calloc((size_t)n, 1);
    free(c->sim); free(c->bo); free(c->bn); free(c->tg); free(c->last); free(c->last2); c->last = malloc((size_t)n * 16); c->last2 = malloc((size_t)n * 16); c->lastOk = 0; c->lastOk2 = 0; c->sim = malloc((size_t)n * 16); c->bo = malloc((size_t)n * 16); c->bn = malloc((size_t)n * 16); c->tg = malloc((size_t)n * 16);
    c->bdHave = 0; c->tgFresh = 0; c->disp = 0;
    c->gpin = -1;
    c->off = calloc((size_t)n, 16); c->dv = calloc((size_t)n, 16); c->nearv = malloc((size_t)n * sizeof(int)); c->nearN = -1; c->fm = 0; c->shape = 1; c->shapeN = -1;
    c->pold = malloc((size_t)n * 16); c->pnew = malloc((size_t)n * 16); c->pw = malloc((size_t)n * 16);
    c->kv = malloc((size_t)n * 4); c->kd = malloc((size_t)n * 4); c->pre = malloc((size_t)n * 16); c->pin = malloc((size_t)n);
    c->n = n; c->valid = 0; c->pinObs = 0; c->npin = 0;
    if (!c->pold || !c->pnew || !c->pw || !c->kv || !c->kd || !c->pre || !c->pin || !c->off || !c->nearv || !c->dv || !c->sim || !c->bo || !c->bn || !c->tg || !c->last || !c->gdrv) { c->n = 0; return 0; }
    memset(c->pin, 1, (size_t)n); memset(c->kv, 0, (size_t)n * 4); memset(c->kd, 0, (size_t)n * 4);
    return 1;
}
// The game also adjusts the positions outside the simulation step (collisions etc.), so the blend is
// applied as an offset on top of whatever is there: shown = real + (old - new) * (1 - alpha).
// Before the next simulation the offset is taken out again, so physics sees the real state.
static void shift(ClothBuf *c, float *pos, float k) {   // pos += (old - new) * k, all vertices
    for (int i = 0; i < c->n; i++) {
        if (is_pin(c, i)) continue;
        float *p = pos + i * 4, *o = c->pold + i * 4, *w = c->pnew + i * 4;
        p[0] += (o[0] - w[0]) * k; p[1] += (o[1] - w[1]) * k; p[2] += (o[2] - w[2]) * k;
        c->kv[i] += k; c->kd[i] = k;
    }
    memcpy(c->pw, pos, (size_t)c->n * 16);
}
static volatile LONG g_frozen = 0, g_strapEnds = 0;   // g_strapEnds: gun strap vertices found to be moved by the game every frame (normally 8 per strap)
// Held frame: move every vertex to blend factor 'target', except vertices whose last blend step the
// game pushed back (collision with the body): those keep their factor until the next physics step.
static void blend_to(ClothBuf *c, float *pos, float target) {
    for (int i = 0; i < c->n; i++) {
        float *p = pos + i * 4, *o = c->pold + i * 4, *w = c->pnew + i * 4, *q = c->pw + i * 4;
        if (c->strap && c->gdrv[i] < 2 && (fabsf(p[0] - q[0]) > 1e-5f || fabsf(p[1] - q[1]) > 1e-5f || fabsf(p[2] - q[2]) > 1e-5f)) {
            if (++c->gdrv[i] >= 2) { c->kd[i] = 0; InterlockedIncrement(&g_strapEnds); continue; } }   // the game moved it since our last write
        if (c->kd[i] > 1e29f || is_pin(c, i)) continue;                         // frozen until next physics step / pinned
        float dx = (o[0] - w[0]) * c->kd[i], dy = (o[1] - w[1]) * c->kd[i], dz = (o[2] - w[2]) * c->kd[i];   // our last step
        float nx = p[0] - q[0], ny = p[1] - q[1], nz = p[2] - q[2];                                          // game's nudge since
        float dd = dx * dx + dy * dy + dz * dz, dot = nx * dx + ny * dy + nz * dz;
        if (dd > 1e-12f && dot < -0.25f * dd) { c->kd[i] = 1e30f; InterlockedIncrement(&g_frozen); continue; }  // pushed back: freeze
        float k = target - c->kv[i];
        p[0] += (o[0] - w[0]) * k; p[1] += (o[1] - w[1]) * k; p[2] += (o[2] - w[2]) * k;
        c->kv[i] += k; c->kd[i] = k;
    }
    memcpy(c->pw, pos, (size_t)c->n * 16);
}
static void unblend(ClothBuf *c, float *pos) {   // remove all offsets before physics
    if (c->off) for (int i = 0; i < c->n; i++) {
        float *p = pos + i * 4, *f = c->off + i * 4;
        p[0] -= f[0]; p[1] -= f[1]; p[2] -= f[2]; f[0] = f[1] = f[2] = 0;
    }
    for (int i = 0; i < c->n; i++) {
        if (is_pin(c, i)) continue;
        float *p = pos + i * 4, *o = c->pold + i * 4, *w = c->pnew + i * 4; float k = -c->kv[i];
        p[0] += (o[0] - w[0]) * k; p[1] += (o[1] - w[1]) * k; p[2] += (o[2] - w[2]) * k;
        c->kv[i] = 0; c->kd[i] = 0;
    }
}
// Best rotation R (row-major 3x3) taking the pinned vertices of 'from' onto those of 'to' (Horn's quaternion
// method, power iteration started at identity; per-frame rotations are small). Identity if degenerate.
// Principal axis (unit) of the pinned vertices of p around their centroid; 0 if degenerate.
static int pin_axis(const ClothBuf *c, const float *p, double *ax) {
    double m = 0, ca[3] = {0}, C[3][3] = {{0}};
    for (int i = 0; i < c->n; i++) if (c->pin[i]) { for (int a = 0; a < 3; a++) ca[a] += p[i * 4 + a]; m++; }
    if (m < 2) return 0;
    for (int a = 0; a < 3; a++) ca[a] /= m;
    for (int i = 0; i < c->n; i++) if (c->pin[i])
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) C[a][b] += (p[i * 4 + a] - ca[a]) * (p[i * 4 + b] - ca[b]);
    double v[3] = {1, 0.7, 0.4};
    for (int it = 0; it < 48; it++) {
        double r[3] = {0}, len = 0;
        for (int a = 0; a < 3; a++) { for (int b = 0; b < 3; b++) r[a] += C[a][b] * v[b]; len += r[a] * r[a]; }
        len = sqrt(len); if (!(len > 1e-12)) return 0;
        for (int a = 0; a < 3; a++) v[a] = r[a] / len;
    }
    for (int a = 0; a < 3; a++) ax[a] = v[a];
    return 1;
}
// Line-like pins (manes, some coats): the turn about the pin line can't be measured, so use only the
// shortest rotation that takes the pin line of 'from' onto that of 'to' (no twist about the line).
static void pin_swing(const ClothBuf *c, const float *from, const float *to, float *R) {
    R[0] = R[4] = R[8] = 1; R[1] = R[2] = R[3] = R[5] = R[6] = R[7] = 0;
    double u[3], v[3];
    if (!pin_axis(c, from, u) || !pin_axis(c, to, v)) return;
    double d = u[0] * v[0] + u[1] * v[1] + u[2] * v[2];
    if (d < 0) { v[0] = -v[0]; v[1] = -v[1]; v[2] = -v[2]; d = -d; }
    double k[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    double h = 1.0 / (1.0 + d);   // Rodrigues for unit u -> v: R = I + [k]x + [k]x^2 / (1 + d)
    R[0] = (float)(1 - h * (k[1] * k[1] + k[2] * k[2])); R[1] = (float)(-k[2] + h * k[0] * k[1]); R[2] = (float)(k[1] + h * k[0] * k[2]);
    R[3] = (float)(k[2] + h * k[0] * k[1]); R[4] = (float)(1 - h * (k[0] * k[0] + k[2] * k[2])); R[5] = (float)(-k[0] + h * k[1] * k[2]);
    R[6] = (float)(-k[1] + h * k[0] * k[2]); R[7] = (float)(k[0] + h * k[1] * k[2]); R[8] = (float)(1 - h * (k[0] * k[0] + k[1] * k[1]));
}
static void pin_rotation_full(const ClothBuf *c, const float *from, const float *to, float *R);
static void pin_rotation(const ClothBuf *c, const float *from, const float *to, float *R) {
    if (c->shapeN >= 0 && c->shape < g_lineShape) pin_swing(c, from, to, R);
    else pin_rotation_full(c, from, to, R);
}
static void pin_rotation_full(const ClothBuf *c, const float *from, const float *to, float *R) {
    double ca[3] = {0}, cb[3] = {0}; int m = 0;
    for (int i = 0; i < c->n; i++) if (c->pin[i]) { for (int a = 0; a < 3; a++) { ca[a] += from[i * 4 + a]; cb[a] += to[i * 4 + a]; } m++; }
    R[0] = R[4] = R[8] = 1; R[1] = R[2] = R[3] = R[5] = R[6] = R[7] = 0;
    if (m < 3) return;
    for (int a = 0; a < 3; a++) { ca[a] /= m; cb[a] /= m; }
    double S[3][3] = {{0}};
    for (int i = 0; i < c->n; i++) if (c->pin[i])
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) S[a][b] += (from[i * 4 + a] - ca[a]) * (to[i * 4 + b] - cb[b]);
    double N[4][4] = {
        {S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0]},
        {S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2]},
        {S[2][0] - S[0][2], S[0][1] + S[1][0], -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1]},
        {S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], -S[0][0] - S[1][1] + S[2][2]}};
    double sh = 0; for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) sh += fabs(S[a][b]);
    if (!(sh > 1e-8)) return;
    for (int a = 0; a < 4; a++) N[a][a] += sh;   // make it positive definite so power iteration finds the largest eigenvalue
    double q[4] = {1, 0, 0, 0};
    for (int it = 0; it < 32; it++) {
        double r[4] = {0}, len = 0;
        for (int a = 0; a < 4; a++) { for (int b = 0; b < 4; b++) r[a] += N[a][b] * q[b]; len += r[a] * r[a]; }
        len = sqrt(len); if (!(len > 0)) return;
        for (int a = 0; a < 4; a++) q[a] = r[a] / len;
    }
    double w = q[0], x = q[1], y = q[2], z = q[3];
    R[0] = (float)(w*w + x*x - y*y - z*z); R[1] = (float)(2 * (x*y - w*z));       R[2] = (float)(2 * (x*z + w*y));
    R[3] = (float)(2 * (x*y + w*z));       R[4] = (float)(w*w - x*x + y*y - z*z); R[5] = (float)(2 * (y*z - w*x));
    R[6] = (float)(2 * (x*z - w*y));       R[7] = (float)(2 * (y*z + w*x));       R[8] = (float)(w*w - x*x - y*y + z*z);
}
// Shape of the pinned set: (l2 + l3) / l1 of its position covariance. Near 0 = the pins lie on a line
// (e.g. along a mane's crest): the rotation about that line is undefined and the follow mode would make
// the cloth shimmer, so such pieces use the plain blend instead.
static float pin_shape(ClothBuf *c) {
    if (c->shapeN == c->npin) return c->shape;
    c->shapeN = c->npin; c->shape = 0;
    double m = 0, ca[3] = {0}, C[3][3] = {{0}};
    for (int i = 0; i < c->n; i++) if (c->pin[i]) { for (int a = 0; a < 3; a++) ca[a] += c->pnew[i * 4 + a]; m++; }
    if (m < 3) return 0;
    for (int a = 0; a < 3; a++) ca[a] /= m;
    for (int i = 0; i < c->n; i++) if (c->pin[i])
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) C[a][b] += (c->pnew[i * 4 + a] - ca[a]) * (c->pnew[i * 4 + b] - ca[b]);
    double tr = C[0][0] + C[1][1] + C[2][2]; if (!(tr > 1e-10)) return 0;
    double v[3] = {1, 0.7, 0.4}, l1 = 0;
    for (int it = 0; it < 64; it++) {
        double r[3] = {0}, len = 0;
        for (int a = 0; a < 3; a++) { for (int b = 0; b < 3; b++) r[a] += C[a][b] * v[b]; len += r[a] * r[a]; }
        len = sqrt(len); if (!(len > 0)) return 0;
        for (int a = 0; a < 3; a++) v[a] = r[a] / len;
        l1 = len;
    }
    c->shape = (float)((tr - l1) / l1);
    return c->shape;
}
static void horn_ids(const int *ids, int nid, const float *from, const float *to, float *R) {
    double ca[3] = {0}, cb[3] = {0}; int m = 0;
    for (int t = 0; t < nid; t++) { int i = ids[t]; for (int a = 0; a < 3; a++) { ca[a] += from[i * 4 + a]; cb[a] += to[i * 4 + a]; } m++; }
    R[0] = R[4] = R[8] = 1; R[1] = R[2] = R[3] = R[5] = R[6] = R[7] = 0;
    if (m < 3) return;
    for (int a = 0; a < 3; a++) { ca[a] /= m; cb[a] /= m; }
    double S[3][3] = {{0}};
    for (int t = 0; t < nid; t++) { int i = ids[t];
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) S[a][b] += (from[i * 4 + a] - ca[a]) * (to[i * 4 + b] - cb[b]); }
    double N[4][4] = {
        {S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0]},
        {S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2]},
        {S[2][0] - S[0][2], S[0][1] + S[1][0], -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1]},
        {S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], -S[0][0] - S[1][1] + S[2][2]}};
    double sh = 0; for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) sh += fabs(S[a][b]);
    if (!(sh > 1e-8)) return;
    for (int a = 0; a < 4; a++) N[a][a] += sh;   // make it positive definite so power iteration finds the largest eigenvalue
    double q[4] = {1, 0, 0, 0};
    for (int it = 0; it < 32; it++) {
        double r[4] = {0}, len = 0;
        for (int a = 0; a < 4; a++) { for (int b = 0; b < 4; b++) r[a] += N[a][b] * q[b]; len += r[a] * r[a]; }
        len = sqrt(len); if (!(len > 0)) return;
        for (int a = 0; a < 4; a++) q[a] = r[a] / len;
    }
    double w = q[0], x = q[1], y = q[2], z = q[3];
    R[0] = (float)(w*w + x*x - y*y - z*z); R[1] = (float)(2 * (x*y - w*z));       R[2] = (float)(2 * (x*z + w*y));
    R[3] = (float)(2 * (x*y + w*z));       R[4] = (float)(w*w - x*x + y*y - z*z); R[5] = (float)(2 * (y*z - w*x));
    R[6] = (float)(2 * (x*z - w*y));       R[7] = (float)(2 * (y*z + w*x));       R[8] = (float)(w*w - x*x - y*y + z*z);
}
static void rot(const float *R, const float *v, float *o) {
    o[0] = R[0] * v[0] + R[1] * v[1] + R[2] * v[2]; o[1] = R[3] * v[0] + R[4] * v[1] + R[5] * v[2]; o[2] = R[6] * v[0] + R[7] * v[1] + R[8] * v[2];
}
// Follow mode, at each real step: nearest pinned vertex j of every free vertex i, and the swing to blend:
//   dv_i = R_old->new (old_i - old_j) - (new_i - new_j)
// Rotation used by follow mode. j < 0: whole piece (mode 0 all pins, 1 none, 2 identity here; per anchor below).
static void frame_rotation(ClothBuf *c, int j, const float *from, const float *to, float *R) {
    R[0] = R[4] = R[8] = 1; R[1] = R[2] = R[3] = R[5] = R[6] = R[7] = 0;
    if (g_rotMode == 0 && j < 0) { pin_rotation(c, from, to, R); return; }
    if (g_rotMode == 2 && j >= 0 && c->knn && c->nearK) horn_ids(c->knn + j * 8, 8, from, to, R);
}
static void follow_setup(ClothBuf *c) {
    int n = c->n;
    if (c->nearN != c->npin) {
        for (int i = 0; i < n; i++) {
            if (c->pin[i]) { c->nearv[i] = i; continue; }
            float best = 3.4e38f; int bj = i; const float *a = c->pnew + i * 4;
            for (int j = 0; j < n; j++) if (c->pin[j]) {
                const float *b = c->pnew + j * 4; float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2], d = dx * dx + dy * dy + dz * dz;
                if (d < best) { best = d; bj = j; }
            }
            c->nearv[i] = bj;
        }
        c->nearN = c->npin;
        c->nearK = 0;
    }
    if (g_rotMode == 2 && !c->nearK) {   // 8 nearest pins of every pin (local rotation sets)
        if (!c->knn) c->knn = malloc((size_t)c->n * 8 * sizeof(int));
        if (c->knn) {
            for (int j = 0; j < n; j++) if (c->pin[j]) {
                float bd[8]; int bi[8], m = 0; const float *a = c->pnew + j * 4;
                for (int q = 0; q < n; q++) if (c->pin[q]) {
                    const float *b = c->pnew + q * 4; float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2], d = dx * dx + dy * dy + dz * dz;
                    int pos = m < 8 ? m++ : 8;
                    while (pos > 0 && bd[pos - 1] > d) { if (pos < 8) { bd[pos] = bd[pos - 1]; bi[pos] = bi[pos - 1]; } pos--; }
                    if (pos < 8) { bd[pos] = d; bi[pos] = q; }
                }
                for (int t = 0; t < 8; t++) c->knn[j * 8 + t] = t < m ? bi[t] : j;
            }
            c->nearK = 1;
        }
    }
    float R[9]; frame_rotation(c, -1, c->pold, c->pnew, R);
    for (int i = 0; i < n; i++) {
        float *d = c->dv + i * 4; d[0] = d[1] = d[2] = 0;
        if (c->pin[i]) continue;
        int j = c->nearv[i]; float v[3], r[3];
        if (g_rotMode == 2) frame_rotation(c, j, c->pold, c->pnew, R);
        for (int a = 0; a < 3; a++) v[a] = c->pold[i * 4 + a] - c->pold[j * 4 + a];
        rot(R, v, r);
        for (int a = 0; a < 3; a++) d[a] = r[a] - (c->pnew[i * 4 + a] - c->pnew[j * 4 + a]);
    }
}
// Follow mode, every frame (pos = real state, no offsets): free vertex i is shown at
//   pin_now_j + R_new->now ((new_i - new_j) + dv_i * k)
// so the cloth moves and turns with the body every frame and only its swing is held and blended.
static void follow_apply(ClothBuf *c, float *pos, float k) {
    int n = c->n; float R[9]; frame_rotation(c, -1, c->pnew, pos, R);
    for (int i = 0; i < n; i++) {
        if (c->pin[i]) continue;
        int j = c->nearv[i];
        if (g_rotMode == 2) frame_rotation(c, j, c->pnew, pos, R);
        float *p = pos + i * 4, *f = c->off + i * 4, v[3], r[3];
        for (int a = 0; a < 3; a++) v[a] = (c->pnew[i * 4 + a] - c->pnew[j * 4 + a]) + c->dv[i * 4 + a] * k;
        rot(R, v, r);
        for (int a = 0; a < 3; a++) { float t = pos[j * 4 + a] + r[a]; f[a] = t - p[a]; p[a] = t; }
    }
    memcpy(c->pw, pos, (size_t)n * 16);
}

// Safe to write into pos only if the game's array still holds what we left there (the game moves
// vertices by a few cm per frame at most). If the cloth was freed or reused, drop its buffer.
static int still_ours(ClothBuf *c, const float *pos) {
    int idx[3] = {0, c->n / 2, c->n - 1};
    for (int j = 0; j < 3; j++) {
        const float *p = pos + idx[j] * 4, *q = c->pw + idx[j] * 4;
        float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
        if (!(dx * dx + dy * dy + dz * dz < 4.0f)) { c->valid = 0; return 0; }
    }
    return 1;
}
static int usable_at(ClothBuf *c, int n, const float *pos) { return c && c->valid && c->n == n && n > 0 && pos && still_ours(c, pos); }


// ---- exp14 "body display" (BD): the 30 Hz simulation state is never changed by us ----
// Snapshot: at each real step, every vertex's offset from its own body target in the owner's model frame:
//   m_i = R * pos_i - tg_i   (tg = the game's skinning output for this step, R = owner 3x3, rows as in 2.0)
// Compose, every frame: shown_i = (tg_now_i + m_old_i + (m_new_i - m_old_i) * alpha) rotated back by R_now.
// Present: the shown positions are written only for the game's render copy (0x29f92b8 copies the positions
// to [obj+0xa0] after the simulation call) and the simulation state is put back right after it.
// Held frames get fresh body targets from the game's own simulation call run with the physics core skipped;
// everything that call changes is undone. Pins have m = 0, so no pin, rotation or mane rules are needed.
static volatile LONG g_bd = 1, g_late = 1;   // g_late (F10): restore the simulation state at the next job start instead of right after the render copy
static volatile LONG g_lateSkip = 0;
// F12: blend progress from the scheduler's step credit (exact phase to the next physics step) instead of
// "time since the last step / length of the last interval". At ~100 fps steps come every 3 or 4 frames, and
// the old formula stopped short or overshot whenever the interval changed, so the cloth jumped at the step.
static volatile LONG g_alphaCredit = 1;
static volatile LONG g_bdSteps = 0, g_bdFrames = 0, g_bdPlain = 0, g_bdAbort = 0, g_bdRestore = 0, g_bdNoSkin = 0;
// dev16d trace (F7): the next 400 shown frames of big pieces (coats): kind, blend progress, motion, direction vs last frame
typedef struct { int64_t q; int n; char k; float a, mm, cs; } TrEnt;
static TrEnt g_tr[400]; static volatile LONG g_trN = 400, g_trDone = 0;
static void tr_add(ClothBuf *c, char k, float a, float mm, float cs) {
    if (!c || c->n < 150 || g_trN >= 400) return;
    LONG i = InterlockedIncrement(&g_trN) - 1; if (i >= 400) return;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    g_tr[i].q = q.QuadPart; g_tr[i].n = c->n; g_tr[i].k = k; g_tr[i].a = a; g_tr[i].mm = mm; g_tr[i].cs = cs;
    if (i == 399) g_trDone = 1;
}
static void bd_offsets(ClothBuf *c, const float *pos) {   // new snapshot from the real step just simulated
    float *t = c->bo; c->bo = c->bn; c->bn = t;
    const float *R = c->R;
    for (int i = 0; i < c->n; i++) {
        const float *p = pos + i * 4, *g = c->tg + i * 4; float *m = c->bn + i * 4;
        for (int a = 0; a < 3; a++) m[a] = R[a * 3] * p[0] + R[a * 3 + 1] * p[1] + R[a * 3 + 2] * p[2] - g[a];
        m[3] = 0;
    }
    c->bdHave = c->bdHave >= 1 ? 2 : 1;
}
static void bd_compose(ClothBuf *c, float *pos, float a, int step) {   // pos holds the simulation state; c->sim gets a copy
    memcpy(c->sim, pos, (size_t)c->n * 16);
    const float *R = c->R;
    for (int i = 0; i < c->n; i++) {
        const float *g = c->tg + i * 4, *mn = c->bn + i * 4, *mo = c->bdHave >= 2 ? c->bo + i * 4 : mn;
        float v[3], *p = pos + i * 4;
        for (int k = 0; k < 3; k++) v[k] = g[k] + mo[k] + (mn[k] - mo[k]) * a;
        float x = v[0] * R[0] + v[1] * R[3] + v[2] * R[6], y = v[0] * R[1] + v[1] * R[4] + v[2] * R[7], z = v[0] * R[2] + v[1] * R[5] + v[2] * R[8];
        float dx = x - p[0], dy = y - p[1], dz = z - p[2];
        if (!(dx * dx + dy * dy + dz * dz < 4.0f)) {   // > 2 m off (teleport, cut, bad data): show the simulation
            memcpy(pos, c->sim, (size_t)c->n * 16); c->disp = 0; InterlockedIncrement(&g_bdAbort); return;
        }
        p[0] = x; p[1] = y; p[2] = z;
    }
    c->disp = 1; InterlockedIncrement(&g_bdFrames);
    float trmm = -1, trcs = 2;
    if (c->lastOk) {   // how far the shown cloth moved since last frame (mean over vertices)
        double sum = 0, dd = 0, d1 = 0, d2 = 0;
        if (c->lastOk2) for (int i = 0; i < c->n; i++) for (int k = 0; k < 3; k++) {
            float u = pos[i*4+k] - c->last[i*4+k], w = c->last[i*4+k] - c->last2[i*4+k]; dd += u * w; d1 += u * u; d2 += w * w; }
        if (d1 > 0 && d2 > 0) trcs = (float)(dd / sqrt(d1 * d2));
        for (int i = 0; i < c->n; i++) { float dx = pos[i*4] - c->last[i*4], dy = pos[i*4+1] - c->last[i*4+1], dz = pos[i*4+2] - c->last[i*4+2]; sum += sqrt(dx*dx + dy*dy + dz*dz); }
        sum /= c->n; trmm = (float)(sum * 1000);
        if (sum < 0.5) { if (step) { c->mStep += sum; c->nStep++; } else { c->mHeld += sum; c->nHeld++; } }
    }
    tr_add(c, step ? 'S' : 'H', a, trmm, trcs);
    if (c->lastOk) { memcpy(c->last2, c->last, (size_t)c->n * 16); c->lastOk2 = 1; }
    memcpy(c->last, pos, (size_t)c->n * 16); c->lastOk = 1;
}
static void bd_clean(ClothBuf *c, int n, float *pos) {   // take out offsets left by the dev11 mode
    if (usable_at(c, n, pos)) unblend(c, pos);
    if (c) c->valid = 0;
}

static void bd_late_restore(int idx);
static char run_job(uint8_t *job, int hold) {
    void *jinst = *(void **)(job + 0x30);
    JobCtx ctx = { inst_find(jinst), hold, 0.0f, 0.0f, 0, 0, 0 };
#ifdef CLOTHFIX_DEV
    if (jinst == g_excl) ctx.idx = -1;
#endif
    int64_t oldSim = 0, oldPrev = 0;
    if (ctx.idx >= 0) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        oldSim = g_inst[ctx.idx].simQpc; oldPrev = g_inst[ctx.idx].prevSim;
        {
            int64_t iv2 = oldSim - oldPrev;
            if (iv2 < g_qpf / 250) iv2 = g_qpf / 250;
            if (iv2 > g_qpf / 2) iv2 = g_qpf / 2;
            float a2 = (float)((double)(now.QuadPart - oldSim) / (double)iv2);
            ctx.alpha2 = a2 < 0 ? 0 : a2 > 1 ? 1 : a2;
        }
        if (!hold && now.QuadPart - g_inst[ctx.idx].simQpc > g_qpf / 1000) { g_inst[ctx.idx].prevSim = g_inst[ctx.idx].simQpc; g_inst[ctx.idx].simQpc = now.QuadPart; }
        int64_t iv = g_inst[ctx.idx].simQpc - g_inst[ctx.idx].prevSim, per = (int64_t)((double)g_qpf / g_ref);
        if (iv < per) iv = per;                // blend over the actual physics interval
        if (iv > g_qpf / 2) iv = g_qpf / 2;
        float a = (float)((double)(now.QuadPart - g_inst[ctx.idx].simQpc) / (double)iv);
        ctx.alpha = a < 0 ? 0 : a > 1 ? 1 : a;
    }
    if (ctx.idx >= 0 && g_alphaCredit && !g_inst[ctx.idx].gr) { float cr = g_inst[ctx.idx].credit; ctx.alpha = cr < 0 ? 0 : cr > 1 ? 1 : cr; }
    if (ctx.idx >= 0) bd_late_restore(ctx.idx);
    TlsSetValue(g_tls, &ctx);
    char r = ((char (*)(uint8_t *))g_jobFn)(job);
    TlsSetValue(g_tls, NULL);
    // The game itself skips the simulation call on some frames (world cloth such as gun straps is often
    // simulated only every few frames). If it skipped a job we picked for a physics step, give the step
    // back so it lands on the next frame where the game really simulates (otherwise the two patterns
    // beat against each other and the cloth updates only a few times per second).
    if (ctx.idx >= 0 && !hold && !ctx.called) {
        float c = g_inst[ctx.idx].credit + 1.0f;
        g_inst[ctx.idx].credit = c > 1.5f ? 1.5f : c;
        g_inst[ctx.idx].simQpc = oldSim; g_inst[ctx.idx].prevSim = oldPrev;
#ifdef CLOTHFIX_DEV
        InterlockedDecrement(&g_inst[ctx.idx].sims);   // stats: count only real physics steps
#endif
    }
    return r;
}
static char hold_job(uint8_t *job) { return run_job(job, 1); }
static char sim_job(uint8_t *job) { return run_job(job, 0); }

// Called at the simulation call. 0 = pass through, 1 = held (done, skip the call), 2 = simulate then post.
int __attribute__((used)) clothfix_pre(int path) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (ctx) ctx->called = 1;
    if (!ctx || ctx->idx < 0) return ctx && ctx->hold ? 1 : 0;
    int idx = ctx->idx;
    ctx->path = path;
    g_inst[idx].pk = path ? 2 : 1;
    if (path && g_bd && !inst_animal(idx)) {
        if (!ctx->hold) {   // real step: positions hold the simulation state (restored after last frame's render copy)
            for (int k = 0; k < g_inst[idx].ncl; k++) bd_clean(cb_get(g_inst[idx].cloths[k], 0), g_inst[idx].ncnt[k], (float *)g_inst[idx].cloths[k]);
            g_inst[idx].ncl = 0;
            return 2;
        }
        int ok = g_inst[idx].ncl > 0;
        for (int k = 0; k < g_inst[idx].ncl && ok; k++) {
            ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0);
            if (!c || c->n != g_inst[idx].ncnt[k] || c->bdHave < 1) ok = 0;
        }
        if (!ok) { InterlockedIncrement(&g_bdPlain); InterlockedIncrement(&g_holdB); for (int k = 0; k < g_inst[idx].ncl; k++) { ClothBuf *pc = cb_get(g_inst[idx].cloths[k], 0); if (pc && pc->n == g_inst[idx].ncnt[k]) { tr_add(pc, 'P', ctx->alpha, -1, 2); pc->lastOk = pc->lastOk2 = 0; } } return 1; }   // nothing to compose yet: plain hold
        for (int k = 0; k < g_inst[idx].ncl; k++) {
            ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0); float *pos = (float *)g_inst[idx].cloths[k];
            bd_clean(c, c->n, pos);
            memcpy(c->sim, pos, (size_t)c->n * 16); c->tgFresh = 0;
        }
        InterlockedIncrement(&g_holdB);
        ctx->pinOnly = 1;   // the game's simulation call without the physics core: fresh body targets
        return 2;
    }
    if (ctx->hold && path && g_pinFollow && g_inst[idx].ncl > 0) {
        // Character cloth with pinned vertices: run the game's simulation call with the physics core skipped,
        // so the pinned vertices follow the body this frame; clothfix_post puts the free vertices back.
        int ok = 1, any = 0;
        for (int k = 0; k < g_inst[idx].ncl && ok; k++) {
            ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0);
            if (!usable_at(c, g_inst[idx].ncnt[k], (float *)g_inst[idx].cloths[k]) || c->pinObs < 10 || (c->npin > 0 && (pin_shape(c), is_mane(c)))) ok = 0;   // mane: plain hold
            else if (c->npin > 0) any = 1;
        }
        if (ok && any) {
            InterlockedIncrement(&g_holdB); InterlockedIncrement(&g_pinFrames);
            for (int k = 0; k < g_inst[idx].ncl; k++) {
                ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0); float *pos = (float *)g_inst[idx].cloths[k];
                unblend(c, pos);
                memcpy(c->pre, pos, (size_t)c->n * 16);
            }
            ctx->pinOnly = 1;
            return 2;
        }
    }
    if (ctx->hold) {
        InterlockedIncrement(path ? &g_holdB : &g_holdA);
        for (int k = 0; k < g_inst[idx].ncl; k++) {
            ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0);
            if (!usable_at(c, g_inst[idx].ncnt[k], (float *)g_inst[idx].cloths[k])) continue;
            float target = (g_interpOn && (path ? g_interpB : g_interpA)) ? 1.0f - ctx->alpha - g_lead : 0.0f;
            blend_to(c, (float *)g_inst[idx].cloths[k], target);
            InterlockedIncrement(&g_interp);
        }
        return 1;
    }
    // physics frame: take our blend offset out before the game simulates
    for (int k = 0; k < g_inst[idx].ncl; k++) {
        ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0);
        if (!usable_at(c, g_inst[idx].ncnt[k], (float *)g_inst[idx].cloths[k])) continue;
        unblend(c, (float *)g_inst[idx].cloths[k]);
    }
    g_inst[idx].ncl = 0;    // re-recorded by the core step hooks during this simulation
    return 2;
}
// dev17n: the game builds the cloth's render normals inside the simulation call (0x29f8cd0, from the
// simulation state, into [arg2+0x10], copied to [obj+0xc8] by 0x29f92b8). Body display shows other
// positions, so on step frames the light came from the new step and on held frames from the held state:
// a one-frame light pop at every step ("shimmer"). Rebuild the normals from the shown positions.
typedef void (*NormFn)(void *ctrl, uint64_t a2, void *a3, uint64_t n, float *pos, float *out);
static NormFn g_normFn = NULL;
static volatile LONG g_bdNormals = 1, g_normDone = 0;
static void bd_normals(void *ctrl, uint8_t *a2) {
    if (!g_normFn || !g_bdNormals || !ctrl || !a2) return;
    uint8_t *cc = (uint8_t *)ctrl; int lod = *(int8_t *)(cc + 0x54);
    if (lod < 0 || lod > 3) return;
    uint8_t *vc = *(uint8_t **)(cc + 0x20 + lod * 8); float *out = *(float **)(a2 + 0x10);
    if (!vc || !out) return;
    float *pos = *(float **)(vc + 0x80); int n = *(uint16_t *)(vc + 0xa0);
    ClothBuf *c = pos ? cb_get(pos, 0) : NULL;
    if (!c || !c->disp || c->n != n) return;
    g_normFn(ctrl, 0, NULL, (uint64_t)n, pos, out);
    InterlockedIncrement(&g_normDone);
}
static void clothfix_post_bd(JobCtx *ctx, int idx) {
        if (ctx->pinOnly) {   // held frame: undo everything the core-less call changed, compose from fresh targets
            ctx->pinOnly = 0;
            for (int k = 0; k < g_inst[idx].ncl; k++) {
                float *pos = (float *)g_inst[idx].cloths[k]; ClothBuf *c = cb_get(pos, 0);
                if (!c || c->n != g_inst[idx].ncnt[k]) continue;
                memcpy(pos, c->sim, (size_t)c->n * 16);
                if (c->tgFresh) bd_compose(c, pos, ctx->alpha, 0); else { InterlockedIncrement(&g_bdNoSkin); tr_add(c, 'N', ctx->alpha, -1, 2); c->lastOk = c->lastOk2 = 0; }
            }
            return;
        }
        if (g_inst[idx].ncl == 0) { if (g_inst[idx].norec < 100) g_inst[idx].norec++; } else g_inst[idx].norec = 0;
        for (int k = 0; k < g_inst[idx].ncl; k++) {
            float *pos = (float *)g_inst[idx].cloths[k]; int n = g_inst[idx].ncnt[k];
            ClothBuf *c = cb_get(pos, 1);
            if (!c || n <= 0 || n > 16384 || !cb_ensure(c, n)) continue;
            c->valid = 0;
            if (!c->tgFresh) { c->bdHave = 0; InterlockedIncrement(&g_bdNoSkin); tr_add(c, 'n', ctx->alpha, -1, 2); c->lastOk = c->lastOk2 = 0; continue; }   // no body data this step
            bd_offsets(c, pos); InterlockedIncrement(&g_bdSteps);
            bd_compose(c, pos, ctx->alpha, 1);
            c->tgFresh = 0;
        }
}
void __attribute__((used)) clothfix_post(void *ctrl, uint8_t *a2) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0) return;
    int idx = ctx->idx;
    if (ctx->path && g_bd && !inst_animal(idx)) { clothfix_post_bd(ctx, idx); bd_normals(ctrl, a2); return; }
    if (ctx->pinOnly) {   // held frame with pins following the body: free vertices back to the held state, then blend
        ctx->pinOnly = 0;
        float target = (g_interpOn && g_interpB) ? 1.0f - ctx->alpha - g_lead : 0.0f;
        for (int k = 0; k < g_inst[idx].ncl; k++) {
            float *pos = (float *)g_inst[idx].cloths[k];
            ClothBuf *c = cb_get(pos, 0);
            if (!c || c->n != g_inst[idx].ncnt[k] || !c->pre) continue;
            for (int i = 0; i < c->n; i++) if (!c->pin[i]) memcpy(pos + i * 4, c->pre + i * 4, 16);
            if (c->fm) follow_apply(c, pos, target);
            else { memcpy(c->pw, pos, (size_t)c->n * 16); blend_to(c, pos, target); }
            InterlockedIncrement(&g_interp);
        }
        return;
    }
    // Character cloth whose simulation never reaches the core step we record from (e.g. the winter coat):
    // we can't smooth it, so after a few such steps it runs at the game's own rate (see the scheduler).
    if (ctx->path) { if (g_inst[idx].ncl == 0) { if (g_inst[idx].norec < 100) g_inst[idx].norec++; } else g_inst[idx].norec = 0; }
    for (int k = 0; k < g_inst[idx].ncl; k++) {
        float *pos = (float *)g_inst[idx].cloths[k]; int n = g_inst[idx].ncnt[k];
        ClothBuf *c = cb_get(pos, 1);
        if (!c || n <= 0 || n > 16384 || !pos) continue;   // sanity: real cloth has a few hundred verts
        if (!cb_ensure(c, n)) continue;
        c->okind = g_inst[idx].okind;
        c->strap = !ctx->path && g_inst[idx].ty == 8;
        if (c->valid) memcpy(c->pold, c->pnew, (size_t)n * 16); else memcpy(c->pold, pos, (size_t)n * 16);
        memcpy(c->pnew, pos, (size_t)n * 16);
        c->valid = 1;
        memset(c->kv, 0, (size_t)n * 4); memset(c->kd, 0, (size_t)n * 4);
        float k0 = (g_interpOn && (ctx->path ? g_interpB : g_interpA)) ? 1.0f - ctx->alpha - g_lead : 0.0f;
        {
            if (ctx->path && c->pinObs >= 10 && c->npin > 0) pin_shape(c);
            c->fm = ctx->path && g_pinFollow && c->pinObs >= 10 && c->npin > 0 && (pin_shape(c), !is_mane(c));
            if (c->fm) { follow_setup(c); follow_apply(c, pos, k0); }
            else shift(c, pos, k0);
        }
        memset(c->kd, 0, (size_t)n * 4);   // only judge the small per-frame blend steps, not this first jump
    }
}
void __attribute__((used)) clothfix_record(void *cloth) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0 || ctx->hold || !cloth) return;
    void *pos = *(void **)cloth; int cnt = *(int *)((uint8_t *)cloth + 0x50);
    if (!pos || cnt <= 0 || cnt >= 65536) return;
    int idx = ctx->idx, n = g_inst[idx].ncl;
    for (int k = 0; k < n; k++) if (g_inst[idx].cloths[k] == pos) { g_inst[idx].ncnt[k] = cnt; return; }
    if (n < MAX_CLOTHS) { g_inst[idx].cloths[n] = pos; g_inst[idx].ncnt[n] = cnt; g_inst[idx].ncl = n + 1; }
}

// World cloth (path A) skip: the game simulates small world cloth such as gun straps only every few
// frames and jumps over the simulation call (at 0x29fa44f) on the others, but still updates the render
// data. On those frames the blend moves toward the newest state, like on our own held frames.
void __attribute__((used)) clothfix_skipped(void) {
    InterlockedIncrement(&g_skipSeen);
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0 || !g_interpOn || !g_interpA) return;
    int idx = ctx->idx;
    float a = ctx->hold ? ctx->alpha : ctx->alpha2;
    for (int k = 0; k < g_inst[idx].ncl; k++) {
        ClothBuf *c = cb_get(g_inst[idx].cloths[k], 0);
        if (!usable_at(c, g_inst[idx].ncnt[k], (float *)g_inst[idx].cloths[k])) continue;
        blend_to(c, (float *)g_inst[idx].cloths[k], 1.0f - a - g_lead);
        InterlockedIncrement(&g_skipBlend);
    }
}
uint64_t g_skipCont = 0, g_skipBack = 0;   // continue (simulate) / skip targets in the game (used by asm)
// Replaces 17 bytes at 0x29fa44b: mov r15,[rdx+rax*8]; cmp byte [rbp+0xcf],r12b (r12 = 0); jne skip.
// Entered by jmp inside the game function; the stack is realigned here (rbx is saved and used as frame).
__attribute__((naked)) void clothfix_skiphook(void) {
    __asm__ volatile(
        "mov (%rdx,%rax,8), %r15\n"
        "cmpb $0, 0xcf(%rbp)\n"
        "jne 1f\n"
        "jmp *g_skipCont(%rip)\n"
        "1: push %rbx\n mov %rsp, %rbx\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n"
        "and $-16, %rsp\n sub $0x80, %rsp\n"
        "movups %xmm0, 0x20(%rsp)\n movups %xmm1, 0x30(%rsp)\n movups %xmm2, 0x40(%rsp)\n"
        "movups %xmm3, 0x50(%rsp)\n movups %xmm4, 0x60(%rsp)\n movups %xmm5, 0x70(%rsp)\n"
        "call clothfix_skipped\n"
        "movups 0x20(%rsp), %xmm0\n movups 0x30(%rsp), %xmm1\n movups 0x40(%rsp), %xmm2\n"
        "movups 0x50(%rsp), %xmm3\n movups 0x60(%rsp), %xmm4\n movups 0x70(%rsp), %xmm5\n"
        "lea -0x38(%rbx), %rsp\n"
        "pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n pop %rax\n pop %rbx\n"
        "jmp *g_skipBack(%rip)\n");
}

// Wrapper for a simulation call (stack arguments are copied, 16 qwords).
#define SIM_WRAP(name, path, target) \
__attribute__((naked)) void name(void) { __asm__ volatile( \
    "push %%rbp\n mov %%rsp, %%rbp\n push %%rbx\n push %%rsi\n push %%rdi\n push %%r12\n sub $0x120, %%rsp\n" \
    "mov %%rcx, 0xa0(%%rsp)\n mov %%rdx, 0xa8(%%rsp)\n mov %%r8, 0xb0(%%rsp)\n mov %%r9, 0xb8(%%rsp)\n" \
    "movups %%xmm0, 0xc0(%%rsp)\n movups %%xmm1, 0xd0(%%rsp)\n movups %%xmm2, 0xe0(%%rsp)\n movups %%xmm3, 0xf0(%%rsp)\n" \
    "mov $" #path ", %%ecx\n call clothfix_pre\n" \
    "cmp $1, %%eax\n je 2f\n cmp $2, %%eax\n je 3f\n" \
    "mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n mov 0xb0(%%rsp), %%r8\n mov 0xb8(%%rsp), %%r9\n" \
    "movups 0xc0(%%rsp), %%xmm0\n movups 0xd0(%%rsp), %%xmm1\n movups 0xe0(%%rsp), %%xmm2\n movups 0xf0(%%rsp), %%xmm3\n" \
    "lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n jmp *" #target "(%%rip)\n" \
    "2: lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n ret\n" \
    "3: xor %%eax, %%eax\n 4: mov 0x30(%%rbp,%%rax,8), %%rbx\n mov %%rbx, 0x20(%%rsp,%%rax,8)\n inc %%eax\n cmp $16, %%eax\n jb 4b\n" \
    "mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n mov 0xb0(%%rsp), %%r8\n mov 0xb8(%%rsp), %%r9\n" \
    "movups 0xc0(%%rsp), %%xmm0\n movups 0xd0(%%rsp), %%xmm1\n movups 0xe0(%%rsp), %%xmm2\n movups 0xf0(%%rsp), %%xmm3\n" \
    "call *" #target "(%%rip)\n mov %%rax, 0x100(%%rsp)\n mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n call clothfix_post\n mov 0x100(%%rsp), %%rax\n" \
    "lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n ret\n" ::: "memory"); }
SIM_WRAP(clothfix_simA_hook, 0, g_simA)
SIM_WRAP(clothfix_simB_hook, 1, g_simB)

// Per-frame cloth correction (rva 0x28c92a4, called from 0x29f7764 / 0x29f77d8 in the job, outside the
// simulation call): pulls vertices back toward the body every frame. On held frames it would act on a
// frozen cloth several times per physics step, so it is held too.
static int g_holdProj = 1;
static int g_holdOther = 0;   // world cloth (path A): 0 game rate, 1 all held, 2 all but static cloth held
static volatile LONG g_projHeld = 0;
uint64_t g_projA = 0, g_projB = 0;
int __attribute__((used)) clothfix_projcheck(void) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0) InterlockedIncrement(&g_corrNoCtx); else InterlockedIncrement(ctx->rendSeen ? &g_corrAfter : &g_corrBefore);
    if (!g_holdProj || !ctx || !ctx->hold) return 0;
    if (g_mountMode == 2 && ctx->idx >= 0 && g_inst[ctx->idx].mounted) return 0;
    if (g_corrFollow && ctx->idx >= 0 && g_inst[ctx->idx].ncl > 0) {
        ClothBuf *fc = cb_get(g_inst[ctx->idx].cloths[0], 0);
        if (fc && fc->fm) return 0;
    }
    if (g_maneGame == 1 && ctx->idx >= 0 && g_inst[ctx->idx].ncl > 0) {   // dev8 test: manes keep the per-frame correction
        ClothBuf *mc = cb_get(g_inst[ctx->idx].cloths[0], 0);
        if (mc && mc->shapeN >= 0 && is_mane(mc)) return 0;
    }
    InterlockedIncrement(&g_projHeld); return 1;
}
#define SKIP_HOOK(name, check, target) \
__attribute__((naked)) void name(void) { __asm__ volatile( \
    "push %%rcx\n push %%rdx\n push %%r8\n push %%r9\n sub $0x68, %%rsp\n" \
    "movups %%xmm0, 0x20(%%rsp)\n movups %%xmm1, 0x30(%%rsp)\n movups %%xmm2, 0x40(%%rsp)\n movups %%xmm3, 0x50(%%rsp)\n" \
    "call " #check "\n" \
    "movups 0x20(%%rsp), %%xmm0\n movups 0x30(%%rsp), %%xmm1\n movups 0x40(%%rsp), %%xmm2\n movups 0x50(%%rsp), %%xmm3\n" \
    "add $0x68, %%rsp\n pop %%r9\n pop %%r8\n pop %%rdx\n pop %%rcx\n" \
    "test %%eax, %%eax\n jnz 1f\n jmp *" #target "(%%rip)\n 1: ret\n" ::: "memory"); }
SKIP_HOOK(clothfix_projA_hook, clothfix_projcheck, g_projA)
SKIP_HOOK(clothfix_projB_hook, clothfix_projcheck, g_projB)

// probe1: path B per-frame update call 0x2d2c0f0 -> 0x29f92b8(rcx = obj). After the simulation call it copies
// the positions [[[obj+0x20]+0x20]+0x80] (NumVerts u16 at +0xa0) into [obj+0xa0] (w replaced) every frame.
uint64_t g_rend = 0;
void __attribute__((used)) clothfix_rendpre(uint8_t *obj) {
    InterlockedIncrement(&g_rdCalls);
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0 || !obj) { InterlockedIncrement(&g_rdNoCtx); return; }
    ctx->rendSeen = 1;
    if (*(void **)(obj + 0xa0)) InterlockedIncrement(&g_rdDest);
    uint8_t *p = *(uint8_t **)(obj + 0x20); if (!p) return;
    uint8_t *v = *(uint8_t **)(p + 0x20); if (!v) return;
    void *pos = *(void **)(v + 0x80);
    for (int k = 0; k < g_inst[ctx->idx].ncl; k++) if (g_inst[ctx->idx].cloths[k] == pos) { InterlockedIncrement(&g_rdMatch); break; }
}
// After the render copy: put the simulation state back for every piece that showed composed positions.
void __attribute__((used)) clothfix_rendpost(void) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0) return;
    int idx = ctx->idx;
    for (int k = 0; k < g_inst[idx].ncl; k++) {
        float *pos = (float *)g_inst[idx].cloths[k]; ClothBuf *c = cb_get(pos, 0);
        if (!c || !c->disp || c->n != g_inst[idx].ncnt[k] || g_late) continue;
        memcpy(pos, c->sim, (size_t)c->n * 16); c->disp = 0; InterlockedIncrement(&g_bdRestore);
    }
}
// Late mode: at the start of this piece's next job, before the game's body correction and simulation run.
// If something else changed the shown positions in between (teleport, reset), leave them and start over.
static void bd_late_restore(int idx) {
    for (int k = 0; k < g_inst[idx].ncl; k++) {
        float *pos = (float *)g_inst[idx].cloths[k]; ClothBuf *c = cb_get(pos, 0);
        if (!c || !c->disp) continue;
        c->disp = 0;
        if (c->n != g_inst[idx].ncnt[k]) continue;
        int same = 1, ix[3] = {0, c->n / 2, c->n - 1};
        for (int j = 0; j < 3; j++) if (memcmp(pos + ix[j] * 4, c->last + ix[j] * 4, 12)) same = 0;
        if (!same) { c->bdHave = 0; c->lastOk = 0; c->lastOk2 = 0; InterlockedIncrement(&g_lateSkip); tr_add(c, 'R', -1, -1, 2); continue; }
        memcpy(pos, c->sim, (size_t)c->n * 16); InterlockedIncrement(&g_bdRestore);
    }
}
__attribute__((naked)) void clothfix_rend_hook(void) { __asm__ volatile(
    "push %%rbp\n mov %%rsp, %%rbp\n push %%rbx\n push %%rsi\n push %%rdi\n push %%r12\n sub $0x120, %%rsp\n"
    "mov %%rcx, 0xa0(%%rsp)\n mov %%rdx, 0xa8(%%rsp)\n mov %%r8, 0xb0(%%rsp)\n mov %%r9, 0xb8(%%rsp)\n"
    "movups %%xmm0, 0xc0(%%rsp)\n movups %%xmm1, 0xd0(%%rsp)\n movups %%xmm2, 0xe0(%%rsp)\n movups %%xmm3, 0xf0(%%rsp)\n"
    "call clothfix_rendpre\n"
    "xor %%eax, %%eax\n 4: mov 0x30(%%rbp,%%rax,8), %%rbx\n mov %%rbx, 0x20(%%rsp,%%rax,8)\n inc %%eax\n cmp $16, %%eax\n jb 4b\n"
    "mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n mov 0xb0(%%rsp), %%r8\n mov 0xb8(%%rsp), %%r9\n"
    "movups 0xc0(%%rsp), %%xmm0\n movups 0xd0(%%rsp), %%xmm1\n movups 0xe0(%%rsp), %%xmm2\n movups 0xf0(%%rsp), %%xmm3\n"
    "call *g_rend(%%rip)\n mov %%rax, 0x100(%%rsp)\n call clothfix_rendpost\n mov 0x100(%%rsp), %%rax\n"
    "lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n ret\n" ::: "memory"); }

// Core step call: record rdx (cloth), then continue to the game's function.
#define CORE_HOOK(name, target) \
__attribute__((naked)) void name(void) { __asm__ volatile( \
    "push %%rcx\n push %%rdx\n push %%r8\n push %%r9\n sub $0x68, %%rsp\n" \
    "movups %%xmm0, 0x20(%%rsp)\n movups %%xmm1, 0x30(%%rsp)\n movups %%xmm2, 0x40(%%rsp)\n movups %%xmm3, 0x50(%%rsp)\n" \
    "mov %%rdx, %%rcx\n call clothfix_record\n" \
    "movups 0x20(%%rsp), %%xmm0\n movups 0x30(%%rsp), %%xmm1\n movups 0x40(%%rsp), %%xmm2\n movups 0x50(%%rsp), %%xmm3\n" \
    "add $0x68, %%rsp\n pop %%r9\n pop %%r8\n pop %%rdx\n pop %%rcx\n jmp *" #target "(%%rip)\n" ::: "memory"); }
CORE_HOOK(clothfix_coreA_hook, g_coreA)
// Path B core step: wrapped (call + post) to find pinned vertices, and skipped on pin-follow frames.
int __attribute__((used)) clothfix_corepre(void *cloth) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0 || !cloth) return 0;
    if (ctx->pinOnly) return 1;                       // held frame: no physics, only the game's pinning
    clothfix_record(cloth);
    if (ctx->hold) return 0;
    float *pos = *(float **)cloth; int cnt = *(int *)((uint8_t *)cloth + 0x50);
    if (!pos || cnt <= 0 || cnt > 16384) return 0;
    ClothBuf *c = cb_get(pos, 1);
    if (!c || !cb_ensure(c, cnt)) return 0;
    memcpy(c->pre, pos, (size_t)cnt * 16);
    return 2;
}
void __attribute__((used)) clothfix_corepost(void *cloth) {
    float *pos = *(float **)cloth; int cnt = *(int *)((uint8_t *)cloth + 0x50);
    ClothBuf *c = pos ? cb_get(pos, 0) : NULL;
    if (!c || c->n != cnt || !c->pre) return;
    int np = 0;
    for (int i = 0; i < cnt; i++) {
        if (c->pin[i] && memcmp(pos + i * 4, c->pre + i * 4, 12) != 0) c->pin[i] = 0;
        np += c->pin[i];
    }
    c->npin = np; c->pinObs++;
}
__attribute__((naked)) void clothfix_coreB_hook(void) { __asm__ volatile(
    "push %%rbp\n mov %%rsp, %%rbp\n push %%rbx\n push %%rsi\n push %%rdi\n push %%r12\n sub $0x120, %%rsp\n"
    "mov %%rcx, 0xa0(%%rsp)\n mov %%rdx, 0xa8(%%rsp)\n mov %%r8, 0xb0(%%rsp)\n mov %%r9, 0xb8(%%rsp)\n"
    "movups %%xmm0, 0xc0(%%rsp)\n movups %%xmm1, 0xd0(%%rsp)\n movups %%xmm2, 0xe0(%%rsp)\n movups %%xmm3, 0xf0(%%rsp)\n"
    "mov %%rdx, %%rcx\n call clothfix_corepre\n"
    "cmp $1, %%eax\n je 2f\n cmp $2, %%eax\n je 3f\n"
    "mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n mov 0xb0(%%rsp), %%r8\n mov 0xb8(%%rsp), %%r9\n"
    "movups 0xc0(%%rsp), %%xmm0\n movups 0xd0(%%rsp), %%xmm1\n movups 0xe0(%%rsp), %%xmm2\n movups 0xf0(%%rsp), %%xmm3\n"
    "lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n jmp *g_coreB(%%rip)\n"
    "2: xor %%eax, %%eax\n lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n ret\n"
    "3: xor %%eax, %%eax\n 4: mov 0x30(%%rbp,%%rax,8), %%rbx\n mov %%rbx, 0x20(%%rsp,%%rax,8)\n inc %%eax\n cmp $16, %%eax\n jb 4b\n"
    "mov 0xa0(%%rsp), %%rcx\n mov 0xa8(%%rsp), %%rdx\n mov 0xb0(%%rsp), %%r8\n mov 0xb8(%%rsp), %%r9\n"
    "movups 0xc0(%%rsp), %%xmm0\n movups 0xd0(%%rsp), %%xmm1\n movups 0xe0(%%rsp), %%xmm2\n movups 0xf0(%%rsp), %%xmm3\n"
    "call *g_coreB(%%rip)\n mov %%rax, 0x100(%%rsp)\n mov 0xa8(%%rsp), %%rcx\n call clothfix_corepost\n mov 0x100(%%rsp), %%rax\n"
    "lea -0x20(%%rbp), %%rsp\n pop %%r12\n pop %%rdi\n pop %%rsi\n pop %%rbx\n pop %%rbp\n ret\n" ::: "memory"); }

// The game's skinning call inside the path B simulation (0x29f987f -> 0x29f9040, rcx = characterClothController),
// used only to read the pin count. Controller: lod = (s8)[ctrl+0x54], phVerletCloth = [ctrl+0x20+lod*8]:
// +0x80 positions, +0xa0 u16 NumVerts, +0xa2 u16 NumPinVerts (pins = the first NumPinVerts verts).
typedef void (*SkinFn)(void *, uint64_t, void *, uint64_t, void *, void *, uint64_t, void *, void *);
static SkinFn g_skinFn;
// probe1 (read only): are the skinning call's inputs the same pointers every frame (so we could call the pure
// skinning function 0x29f9040 ourselves between steps), and does its output move every frame?
static void probe_skin(JobCtx *ctx, void *ctrl, uint64_t a2, void *mats, uint64_t nv, void *orig, void *bind, uint64_t a7, void *out, void *owner) {
    uint8_t *cc = (uint8_t *)ctrl; int lod = *(int8_t *)(cc + 0x54);
    if (lod < 0 || lod > 3) return;
    uint8_t *vc = *(uint8_t **)(cc + 0x20 + lod * 8);
    if (!vc) return;
    float *pos = *(float **)(vc + 0x80); int n = *(uint16_t *)(vc + 0xa0);
    if (!pos || n <= 0 || n > 16384 || n != (int)(uint32_t)nv || !out) return;
    ClothBuf *c = cb_get(pos, 0);
    if (!c || c->n != n) return;
    uint64_t a[8] = { (uint64_t)ctrl, a2, (uint64_t)mats, nv, (uint64_t)orig, (uint64_t)bind, a7, (uint64_t)owner };
    void *ownM = owner ? *(void **)((uint8_t *)owner + 8) : NULL;
    InterlockedIncrement(&c->skCalls);
    if (ctx->hold) InterlockedIncrement(&c->skHeld);
    if (c->skHave) {
        LONG m = 0;
        for (int i = 0; i < 8; i++) if (a[i] != c->sk[i]) m |= 1 << i;
        if (ownM != c->skOwnM) m |= 256;
        if (m) { InterlockedIncrement(&c->skChg); InterlockedOr(&c->skChgMask, m); }
    }
    if (c->skN != n) { free(c->skPrev); c->skPrev = malloc((size_t)n * 16); c->skN = c->skPrev ? n : 0; c->skHave = 0; }
    if (!c->skPrev) return;
    const float *o = (const float *)out;
    if (c->skHave) {
        float mx = 0;
        for (int i = 0; i < n; i++) { float dx = o[i*4] - c->skPrev[i*4], dy = o[i*4+1] - c->skPrev[i*4+1], dz = o[i*4+2] - c->skPrev[i*4+2]; float d = dx*dx + dy*dy + dz*dz; if (d > mx) mx = d; }
        mx = sqrtf(mx);
        c->skMotSum += mx; c->skMotN++; if (mx > c->skMotMax) c->skMotMax = mx;
    }
    memcpy(c->skPrev, out, (size_t)n * 16);
    memcpy(c->sk, a, sizeof a); c->skOwnM = ownM; c->skHave = 1;
}
static int g_gamePins = 1;
static void clothfix_skin(void *ctrl, uint64_t a2, void *mats, uint64_t nv, void *orig, void *bind, uint64_t a7, void *out, void *owner) {
    g_skinFn(ctrl, a2, mats, nv, orig, bind, a7, out, owner);
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!ctx || ctx->idx < 0 || !g_gamePins || !ctrl) return;
    probe_skin(ctx, ctrl, a2, mats, nv, orig, bind, a7, out, owner);
    uint8_t *cc = (uint8_t *)ctrl; int lod = *(int8_t *)(cc + 0x54);
    if (lod < 0 || lod > 3) return;
    uint8_t *vc = *(uint8_t **)(cc + 0x20 + lod * 8);
    if (!vc) return;
    float *pos = *(float **)(vc + 0x80); int n = *(uint16_t *)(vc + 0xa0), np = *(uint16_t *)(vc + 0xa2);
    if (!pos || n <= 0 || n > 16384 || n != (int)(uint32_t)nv || np > n) return;
    ClothBuf *c = cb_get(pos, 1);
    if (!c || !cb_ensure(c, n)) return;
    // Game pins, still ANDed with "never moved by the physics core" (corepost): a few of the game's pins are
    // only partly pinned (the mane has 55 game pins, 3 of them move), and treating those as fixed made it shimmer.
    if (c->gpin != np) { c->gpin = np; for (int i = 0; i < n; i++) c->pin[i] = i < np; c->npin = np; c->nearN = -1; if (c->pinObs < 10) c->pinObs = 10; }
    if (g_bd && ctx->path && out && owner && ctx->idx >= 0 && !inst_animal(ctx->idx)) {   // exp14: body targets of this call (model space) and the owner rotation
        const float *M = *(const float **)((uint8_t *)owner + 8);
        if (M) {
            memcpy(c->tg, out, (size_t)n * 16);
            for (int a = 0; a < 3; a++) { c->R[a] = M[a]; c->R[3 + a] = M[4 + a]; c->R[6 + a] = M[8 + a]; }
            c->tgFresh = 1;
        }
    }
    InterlockedIncrement(&g_skinCalls);
}

// Called from the job queue (once per cloth instance per frame): xmm0 = job step value
// (returned unchanged), rdx = job. Decides whether this instance simulates or holds this frame.
float __attribute__((used)) clothfix_scale(float base, uint8_t *job) {
    g_hits++;
    if (!g_enabled || base < 1.0f) return base;            // off, or slow motion: vanilla
    void *inst = *(void **)(job + 0x30);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    int64_t t = now.QuadPart, period = (int64_t)((double)g_qpf / g_ref);
    uint64_t h = ((uintptr_t)inst >> 4) * 0x9E3779B97F4A7C15ull;
    int idx = -1;
    for (int k = 0; k < 32; k++) {
        int i = (int)((h >> 54) + k) & (INST_N - 1);
        if (g_inst[i].key == inst) { idx = i; break; }
        if (idx < 0 && (g_inst[i].key == NULL || t - g_inst[i].slot > 2 * g_qpf)) idx = i;   // free or stale (>2 s)
    }
    if (idx < 0) return base;                                // table busy: vanilla
    if (g_inst[idx].key != inst) {
        memset(&g_inst[idx], 0, sizeof g_inst[idx]);
        g_inst[idx].key = inst; g_inst[idx].slot = t - period; g_inst[idx].credit = 1.0f;
    }
    else if (t - g_inst[idx].slot > g_qpf / 4) g_inst[idx].ncl = 0;   // not queued for a while: forget its cloth arrays
#ifdef CLOTHFIX_DEV
    g_inst[idx].calls++;
#define SIM_STAT() g_inst[idx].sims++
#else
#define SIM_STAT() ((void)0)
#endif
    // Each piece earns RefHz * (real time since it was last queued) steps and simulates when it has one,
    // so cloth queued every frame steps at RefHz. Calls in the same frame as a simulated one (within 1.5 ms)
    // simulate too. World cloth (path A) runs at the game's own rate unless HoldOther is 1 or 2.
    // Instance type ([inst+0x204]): 1 = static world cloth (tents, flags, awnings), 8 = cloth on moving props
    // (gun straps and other gear), 2 = character cloth (clothes, horse manes). The game reads the matrix at [inst+0x160] only for types 1, 8
    // and 32, so only those are read here; a type-1 piece that moves more than 1 m counts as moving.
    g_inst[idx].ty = *(int *)((uint8_t *)inst + 0x204);
    if ((g_inst[idx].ty & ~0x10) == 2) {   // character cloth: owner ped (re-checked every 2 s, the address may be reused)
        void *ow = *(void **)((uint8_t *)inst + g_offOwner);
        if (ow != g_inst[idx].owner || !g_inst[idx].otime || t - g_inst[idx].otime > 2 * g_qpf) {
            uint32_t mdl, sp; int k = owner_kind(ow, &mdl, &sp);
            int changed = ow != g_inst[idx].owner || k != g_inst[idx].okind || mdl != g_inst[idx].omodel || !g_inst[idx].otime;
            g_inst[idx].oent = (k == OW_PLAYER || k == OW_HUMAN) ? g_lastEnt : NULL;
            g_inst[idx].owner = ow; g_inst[idx].okind = k; g_inst[idx].omodel = mdl; g_inst[idx].ospecies = sp; g_inst[idx].otime = t;
#ifdef CLOTHFIX_DEV
            if (changed) {   // bone list of the cloth controller ([[[inst+0x198]+0x48]+0x20]), raw values, for later
                g_inst[idx].nbone = 0;
                uint8_t *x = *(uint8_t **)((uint8_t *)inst + 0x198), *ob, *ct, *sh;
                if (x && readable(x + 0x48, 8) && (ob = *(uint8_t **)(x + 0x48)) && readable(ob + 0x20, 8) && (ct = *(uint8_t **)(ob + 0x20)) && readable(ct, 0x110)) {
                    sh = *(uint8_t **)(ct + 0xf0); if (!sh || !readable(sh, 0x110)) sh = ct;
                    int nb = *(uint16_t *)(sh + 0x108); int *ids = *(int **)(ct + 0x100);
                    g_inst[idx].nbone = nb;
                    for (int b = 0; b < 8; b++) g_inst[idx].bones[b] = (b < nb && ids && readable(ids + b, 4)) ? ids[b] : -1;
                }
                g_inst[idx].onew = 1;
            }
#else
            (void)changed;
#endif
        }
    }
    g_inst[idx].mounted = (g_inst[idx].ty & ~0x10) == 2 && g_mountMode ? ped_mounted(g_inst[idx].oent) : 0;
    if (g_inst[idx].ty == 1) {
        float *m = *(float **)((uint8_t *)inst + 0x160);
        if (m) { float x = m[12], y = m[13], z = m[14];
            if (x == x && y == y && z == z && fabsf(x) < 1e5f && fabsf(y) < 1e5f && fabsf(z) < 1e5f) {
#ifdef CLOTHFIX_DEV
                g_inst[idx].pc[0] = x; g_inst[idx].pc[1] = y; g_inst[idx].pc[2] = z;
#endif
                if (!g_inst[idx].hasP) { g_inst[idx].p0[0] = x; g_inst[idx].p0[1] = y; g_inst[idx].p0[2] = z; g_inst[idx].hasP = 1; }
                else { float dx = x - g_inst[idx].p0[0], dy = y - g_inst[idx].p0[1], dz = z - g_inst[idx].p0[2]; if (dx*dx + dy*dy + dz*dz > 1.0f) g_inst[idx].mob = 1; } } }
    }
    // World cloth (path A): HoldOther 0 = game rate, 1 = all held to RefHz, 2 = all but static type-1 cloth held.
    // A piece whose path is not known yet (pk 0) also runs at the game rate until its first simulation call.
    int gameRate = (g_inst[idx].pk != 2 && (g_holdOther == 0 || (g_holdOther == 2 && g_inst[idx].ty == 1 && !g_inst[idx].mob)))
                   || (g_inst[idx].pk == 2 && g_inst[idx].norec >= 3);
    if (!gameRate && g_maneGame == 2 && g_inst[idx].pk == 2 && g_inst[idx].ncl > 0) {
        ClothBuf *mc = cb_get(g_inst[idx].cloths[0], 0);
        if (mc && mc->shapeN >= 0 && is_mane(mc)) gameRate = 1;
    }   // character cloth we can't smooth: game rate
#ifdef CLOTHFIX_DEV
    if (inst == g_excl) gameRate = 1;
#endif
    if (g_mountMode == 1 && g_inst[idx].mounted) gameRate = 1;
    g_inst[idx].gr = gameRate;
    if (gameRate) { g_inst[idx].slot = t; g_inst[idx].lastSim = t; g_inst[idx].credit = 1.0f; SIM_STAT(); *(void **)job = (void *)&sim_job; return base; }
    if (t - g_inst[idx].lastSim < g_qpf * 3 / 2000) { SIM_STAT(); *(void **)job = (void *)&sim_job; return base; }
    {
        float ft = (float)((double)(t - g_inst[idx].slot) / (double)g_qpf);  // real time since this piece was last queued
        if (ft > 0.5f) ft = 0.5f;
        float c = g_inst[idx].credit + ft * g_ref;
        if (c >= 0.999f) {
            g_inst[idx].credit = c - 1.0f > 0.5f ? 0.5f : c - 1.0f;
            g_inst[idx].lastSim = t; g_inst[idx].slot = t; SIM_STAT();
            *(void **)job = (void *)&sim_job; return base;
        }
        g_inst[idx].credit = c;
        g_inst[idx].slot = t;
    }
#ifdef CLOTHFIX_DEV
    g_inst[idx].held++;
#endif
    *(void **)job = (void *)&hold_job;
    g_skips++;
    return base;
}

// Trampoline: entered by an absolute jmp from the game. The stack is realigned to 16 bytes here instead of
// assuming the game's alignment (true in b1491.50, but not guaranteed in other builds).
__attribute__((naked)) void clothfix_tramp(void) {
    __asm__ volatile(
        "push %rbp\n mov %rsp, %rbp\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n"
        "and $-16, %rsp\n sub $0x80, %rsp\n"
        "movups %xmm1, 0x20(%rsp)\n movups %xmm2, 0x30(%rsp)\n movups %xmm3, 0x40(%rsp)\n"
        "movups %xmm4, 0x50(%rsp)\n movups %xmm5, 0x60(%rsp)\n"
        "mov %rcx, %rdx\n call clothfix_scale\n"
        "movups 0x20(%rsp), %xmm1\n movups 0x30(%rsp), %xmm2\n movups 0x40(%rsp), %xmm3\n"
        "movups 0x50(%rsp), %xmm4\n movups 0x60(%rsp), %xmm5\n"
        "lea -0x38(%rbp), %rsp\n"
        "pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n pop %rax\n pop %rbp\n"
        // the 16 original bytes we replaced
        "movss %xmm0, 0x40(%rcx)\n"
        "mov %r10d, 0x48(%rcx)\n"
        "mov 0x100(%r9), %rax\n"
        "jmp *g_back(%rip)\n");
}

// First match of pat at or after base. pat[0] must be a fixed byte.
static uint8_t *scan1(uint8_t *base, size_t size, const int *pat, size_t n) {
    uint8_t *p = base, *end = base + size;
    while (p + n <= end && (p = memchr(p, pat[0], (size_t)(end - p) - n + 1)) != NULL) {
        size_t j = 1;
        for (; j < n; j++) if (pat[j] >= 0 && p[j] != (uint8_t)pat[j]) break;
        if (j == n) return p;
        p++;
    }
    return NULL;
}
// The single match of pat, or NULL if it is missing or matches more than once (ambiguous: unknown build).
// Each scan also appends "NAME=+rva", "NAME=missing" or "NAME=ambiguous" to g_patlog for the log.
static int g_ambiguous = 0;
static char g_patlog[512];
static uint8_t *scan(uint8_t *base, size_t size, const int *pat, size_t n, const char *name) {
    uint8_t *a = scan1(base, size, pat, n), *mod = (uint8_t *)GetModuleHandleA(NULL);
    size_t l = strlen(g_patlog);
    if (a && scan1(a + 1, size - (size_t)(a + 1 - base), pat, n)) {
        g_ambiguous++; snprintf(g_patlog + l, sizeof g_patlog - l, "%s%s=ambiguous", l ? ", " : "", name); return NULL;
    }
    if (a) snprintf(g_patlog + l, sizeof g_patlog - l, "%s%s=+%#llx", l ? ", " : "", name, (unsigned long long)(a - mod));
    else snprintf(g_patlog + l, sizeof g_patlog - l, "%s%s=missing", l ? ", " : "", name);
    return a;
}
#define SCAN(pat) scan(text, size, pat, sizeof pat / sizeof *pat, #pat + 4)
static void *rip(uint8_t *ins, int dispOff, int insLen) { return ins + insLen + *(int32_t *)(ins + dispOff); }

static int text_range(uint8_t **start, size_t *size) {
    uint8_t *mod = (uint8_t *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(mod + ((IMAGE_DOS_HEADER *)mod)->e_lfanew);
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (memcmp(s->Name, ".text", 5) == 0) { *start = mod + s->VirtualAddress; *size = s->Misc.VirtualSize; return 1; }
    return 0;
}

// cloth job queue: movss [rcx+40h],xmm0 ; mov [rcx+48h],r10d ; mov rax,[r9+100h]
static const int PAT_SITE[] = {0xF3,0x0F,0x11,0x41,0x40, 0x44,0x89,0x51,0x48, 0x49,0x8B,0x81,0x00,0x01,0x00,0x00};
static const int PAT_SIMA[] = {0xF3,0x0F,0x11,0x54,0x24,0x20, 0xE8,-1,-1,-1,-1, 0x8A,0x9D,0xDF,0x00,0x00,0x00, 0x84,0xDB};
static const int PAT_SIMB[] = {0x8A,0x84,0x24,0xD0,0x00,0x00,0x00, 0x88,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1, 0xEB};
// path A skip test: mov r15,[rdx+rax*8]; cmp [rbp+0CFh],r12b; jne +0C6h
static const int PAT_SKIPA[] = {0x4C,0x8B,0x3C,0xC2, 0x44,0x38,0xA5,0xCF,0x00,0x00,0x00, 0x0F,0x85,0xC6,0x00,0x00,0x00};
// the two calls of the per-frame correction rva 0x28c92a4
static const int PAT_PROJA[] = {0xC6,0x44,0x24,0x28,0x00, 0xF3,0x0F,0x11,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1, 0x48,0x83,0xC4,0x68, 0xC3};
static const int PAT_PROJB[] = {0xF3,0x0F,0x11,0x5C,0x24,0x20, 0xF3,0x0F,0x7F,0x44,0x24,0x50, 0xE8,-1,-1,-1,-1, 0x48,0x83,0xC4,0x60, 0x5B, 0xC3};
// the two calls of the core cloth step rva 0x28ccc48 (rdx = cloth object)
static const int PAT_COREA[] = {0x48,0x8B,0xD1, 0x33,0xC9, 0xF3,0x0F,0x7F,0x45,0xBF, 0xE8,-1,-1,-1,-1, 0x48,0x81,0xC4,0xF0,0x00,0x00,0x00, 0x5D, 0xC3};
// path B skinning call: mov rax,[r8+0xb0]; mov r8,r13; mov [rsp+0x20],rax; call 0x29f9040
static const int PAT_SKIN[] = {0x49,0x8B,0x80,0xB0,0x00,0x00,0x00, 0x4D,0x8B,0xC5, 0x48,0x89,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1};
static const int PAT_REND[] = {0x8A,0x85,0x68,0x0D,0x00,0x00, 0x40,0x88,0x7C,0x24,0x28, 0x88,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1, 0xF3,0x0F,0x10,0x45,0x3C};
// exp15 owner lookup (optional). Game code, b1491.50: IS_PED_HUMAN body +0xfda3e5, IS_PED_A_PLAYER body +0xcc8cec,
// _IS_THIS_MODEL_A_HORSE body +0xfde634, cloth callback +0x6d68cb (model hash), cloth job +0x2d2b8ea (owner field).
static const int PAT_OWHUMAN[] = {0x48,0x85,0xC0, 0x74,-1, 0x8B,0x80,0x9C,0x00,0x00,0x00, 0x25,0xFF,0xFF,0x01,0x00, 0x2B,0x05,-1,-1,-1,-1, 0x48,0x69,0xC8,0x48,0x01,0x00,0x00, 0x48,0x8B,0x05,-1,-1,-1,-1, 0x48,0x83,0x3C,0x01,0x00, 0x0F,0x94,0xC3};
static const int PAT_OWPLAYER[] = {0x8B,0x81,0x9C,0x00,0x00,0x00, 0x25,0xFF,0xFF,0x01,0x00, 0x2B,0x05,-1,-1,-1,-1, 0x48,0x69,0xC8,0x48,0x01,0x00,0x00, 0x48,0x8B,0x05,-1,-1,-1,-1, 0x48,0x83,0xBC,0x01,0xF0,0x00,0x00,0x00,0x00, 0x0F,0x95,0xC0, 0xC3};
static const int PAT_OWHORSE[] = {0x8A,0x8A,0xA3,0x00,0x00,0x00, 0x80,0xE1,0x07, 0x80,0xF9,0x06, 0x75,-1, 0x81,0xBA,0x00,0x03,0x00,0x00, -1,-1,-1,-1, 0x0F,0x94,0xC0};
static const int PAT_NORMALS[] = {0x48,0x8B,0xC4,0x48,0x89,0x58,0x08,0x48,0x89,0x68,0x10,0x48,0x89,0x70,0x18,0x48,0x89,0x78,0x20,0x41,0x56,0x48,0x83,0xEC,0x50,0x48,0x8B,0xBC,0x24,0x88,0x00,0x00,0x00,0x48,0x8B,0xD9};
static const int PAT_OWMODEL[] = {0x49,0x8B,0x40,0x20, 0x48,0x85,0xC0, 0x74,0x03, 0x8B,0x40,0x60, 0x3B,0x05};
static const int PAT_OWNER[] = {0x48,0x8B,0x05,-1,-1,-1,-1, 0x44,0x88,0x75,0x08, 0x48,0x85,0xC0, 0x74,-1, 0x48,0x8B,0x8E,0xC0,0x01,0x00,0x00, 0x48,0x8D,0x55,0x08, 0xFF,0xD0};
static const int PAT_COREB[] = {0xB1,0x01, 0x66,0x0F,0x7F,0xA4,0x24,0xA0,0x00,0x00,0x00, 0xE8,-1,-1,-1,-1, 0x48,0x81,0xC4,0xB8,0x00,0x00,0x00, 0xC3};

static int patch_bytes(uint8_t *at, const void *bytes, size_t n) {
#ifdef CLOTHFIX_HOT
    return g_h->patch(g_h, at, bytes, n);
#else
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return 1;
#endif
}
static void *alloc_near(uint8_t *mod) {
#ifdef CLOTHFIX_HOT
    return g_h->alloc_near(g_h, mod, 256);
#endif
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    uintptr_t base = ((uintptr_t)mod) & ~(gran - 1);
    for (uintptr_t d = gran; d < 0x70000000; d += gran) {
        void *p = VirtualAlloc((void *)(base - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p) return p;
    }
    return NULL;
}

// Point a 5-byte "call rel32" at a stub (in near memory) that jumps to hook; returns the old target.
static int redirect_call(uint8_t *call, uint8_t *stub, void *hook, uint64_t *origOut) {
    if (call[0] != 0xE8) return 0;
    *origOut = (uint64_t)rip(call, 1, 5);
    stub[0] = 0xFF; stub[1] = 0x25; memset(stub + 2, 0, 4); uint64_t t = (uint64_t)hook; memcpy(stub + 6, &t, 8);
    intptr_t disp = (intptr_t)(stub - (call + 5));
    if (disp > INT32_MAX || disp < INT32_MIN) return 0;
    int32_t d32 = (int32_t)disp;
    return patch_bytes(call + 1, &d32, 4);
}

static int write_jmp(uint8_t *at, size_t len, void *to) {
    uint8_t patch[64]; memset(patch, 0x90, len);
    patch[0] = 0xFF; patch[1] = 0x25; memset(patch + 2, 0, 4);
    uint64_t t = (uint64_t)to; memcpy(patch + 6, &t, 8);
    return patch_bytes(at, patch, len);
}

// Cheap check used while waiting for the game to unpack its code: is the job-queue site there yet?
static int code_ready(void) {
    uint8_t *text; size_t size;
    return text_range(&text, &size) && scan1(text, size, PAT_SITE, sizeof PAT_SITE / sizeof *PAT_SITE) != NULL;
}
// One log line about the game exe, for bug reports: version, size, PE timestamp, which store files sit next to it.
static void log_game_info(const char *ver) {
    char exe[MAX_PATH], dir[MAX_PATH], f[MAX_PATH + 32];
    if (!GetModuleFileNameA(NULL, exe, MAX_PATH)) return;
    snprintf(dir, sizeof dir, "%s", exe); char *sl = strrchr(dir, '\\'); if (sl) *sl = 0;
    WIN32_FILE_ATTRIBUTE_DATA fa; unsigned long long sz = 0;
    if (GetFileAttributesExA(exe, GetFileExInfoStandard, &fa)) sz = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    uint8_t *mod = (uint8_t *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(mod + ((IMAGE_DOS_HEADER *)mod)->e_lfanew);
    static const char *marks[] = {"steam_api64.dll", "EOSSDK-Win64-Shipping.dll", "PlayRDR2.exe"};
    char found[160] = ""; size_t l = 0;
    for (int i = 0; i < 3; i++) {
        snprintf(f, sizeof f, "%s\\%s", dir, marks[i]);
        if (GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES) l += snprintf(found + l, sizeof found - l, "%s%s", l ? " " : "", marks[i]);
    }
    logf_("game: %s, version %s, size %llu, PE time %#lx, store files: %s", strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : exe,
          ver[0] ? ver : "unknown", sz, (unsigned long)nt->FileHeader.TimeDateStamp, l ? found : "none");
}
// Game exe file version as "a.b.c.d" (empty if unknown).
static void game_version(char *out, size_t cap) {
    char exe[MAX_PATH]; DWORD h = 0, n;
    out[0] = 0;
    if (!GetModuleFileNameA(NULL, exe, MAX_PATH) || !(n = GetFileVersionInfoSizeA(exe, &h))) return;
    void *buf = malloc(n); VS_FIXEDFILEINFO *fi; UINT len;
    if (buf && GetFileVersionInfoA(exe, 0, n, buf) && VerQueryValueA(buf, "\\", (void **)&fi, &len) && len >= sizeof *fi)
        snprintf(out, cap, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    free(buf);
}

static int install(void) {
    uint8_t *text; size_t size;
    if (!text_range(&text, &size)) return 0;
    g_ambiguous = 0; g_patlog[0] = 0;
    uint8_t *site = SCAN(PAT_SITE), *sa = SCAN(PAT_SIMA), *sb = SCAN(PAT_SIMB), *ca = SCAN(PAT_COREA), *cb = SCAN(PAT_COREB);
    uint8_t *pa = SCAN(PAT_PROJA), *pb = SCAN(PAT_PROJB);
    if (g_ambiguous) { logf_("game code matched in more than one place (%d patterns): not installed, game runs unmodified. Patterns: %s", g_ambiguous, g_patlog); return -1; }
    if (!site || !sa || !sb || !ca || !cb || !pa || !pb) {
#ifdef CLOTHFIX_HOT
        logf_("game code not found (job %d sim %d %d core %d %d corr %d %d). Is ClothFix.asi still in the game folder? Remove it and restart.",
              !!site, !!sa, !!sb, !!ca, !!cb, !!pa, !!pb);
        return -1;
#endif
        return 0;
    }
    uint8_t *sk = SCAN(PAT_SKIPA);   // optional: without it world cloth is not smoothed
    uint8_t *mod = (uint8_t *)GetModuleHandleA(NULL);
    if (site[-0x2f] != 0x48 || site[-0x2e] != 0x8D || site[-0x2d] != 0x05) { logf_("job wrapper lea not found"); return -1; }
    g_jobFn = rip(site - 0x2f, 3, 7);
    {
        static const uint8_t wrapHead[] = {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x59,0x50};
        if (memcmp(g_jobFn, wrapHead, sizeof wrapHead) != 0) { logf_("job wrapper layout unexpected"); return -1; }
    }
    uint8_t *stubs = alloc_near(mod);
    if (!stubs) { logf_("stub alloc failed"); return -1; }
#ifndef CLOTHFIX_HOT
    DWORD o2;
    if (!VirtualProtect(stubs, 4096, PAGE_EXECUTE_READWRITE, &o2)) { logf_("stub alloc failed"); return -1; }
#endif
    if (g_tls == TLS_OUT_OF_INDEXES) g_tls = TlsAlloc();
    if (g_tls == TLS_OUT_OF_INDEXES) { logf_("TlsAlloc failed"); return -1; }
    if (!redirect_call(ca + 10, stubs + 32, (void *)&clothfix_coreA_hook, &g_coreA) ||
        !redirect_call(cb + 11, stubs + 48, (void *)&clothfix_coreB_hook, &g_coreB) ||
        !redirect_call(pa + 11, stubs + 64, (void *)&clothfix_projA_hook, &g_projA) ||
        !redirect_call(pb + 12, stubs + 80, (void *)&clothfix_projB_hook, &g_projB) ||
        !redirect_call(sa + 6, stubs, (void *)&clothfix_simA_hook, &g_simA) ||
        !redirect_call(sb + 11, stubs + 16, (void *)&clothfix_simB_hook, &g_simB)) { logf_("patching failed"); return -1; }
    uint8_t *skn = SCAN(PAT_SKIN);
    if (!skn || !redirect_call(skn + 15, stubs + 96, (void *)&clothfix_skin, (uint64_t *)&g_skinFn)) { g_gamePins = 0; logf_("skinning call not found: pins are inferred"); }
    {   uint8_t *rd = SCAN(PAT_REND);
        if (rd && redirect_call(rd + 15, stubs + 112, (void *)&clothfix_rend_hook, &g_rend)) logf_("probe: render copy call +%#llx hooked", (unsigned long long)(rd + 15 - mod));
        else logf_("probe: render copy call not found");
    }
    if (sk) {
        g_skipCont = (uint64_t)(sk + 17); g_skipBack = (uint64_t)(sk + 17 + 0xC6);
        if (!write_jmp(sk, 17, (void *)&clothfix_skiphook)) sk = NULL;
    }
    if (!sk) logf_("world cloth skip site not found or not patched: world cloth is not smoothed");
    g_back = (uint64_t)(site + 16);
    if (!write_jmp(site, 16, (void *)&clothfix_tramp)) { logf_("patching job queue failed"); return -1; }
    logf_("hooks: job +%#llx, sim +%#llx +%#llx, skip +%#llx, core +%#llx +%#llx, correction +%#llx +%#llx",
          (unsigned long long)(site - mod), (unsigned long long)(sa + 6 - mod), (unsigned long long)(sb + 11 - mod),
          (unsigned long long)(sk ? sk - mod : 0),
          (unsigned long long)(ca + 10 - mod), (unsigned long long)(cb + 11 - mod), (unsigned long long)(pa + 11 - mod), (unsigned long long)(pb + 12 - mod));
    logf_("patterns: %s", g_patlog);
    {   uint8_t *nf = SCAN(PAT_NORMALS); g_normFn = (NormFn)nf;
        logf_("normals +%#llx (%s)", (unsigned long long)(nf ? nf - mod : 0), nf ? "rebuilt from the shown cloth" : "not found: game normals"); }
    logf_("skin +%#llx (game pin data %s)", (unsigned long long)(skn ? skn + 15 - mod : 0), g_gamePins ? "on" : "off");
    {   // exp15: owner lookup (optional: without it owners are "unknown" and the owner rule is off)
        uint8_t *ph = SCAN(PAT_OWHUMAN), *pp = SCAN(PAT_OWPLAYER), *ps = SCAN(PAT_OWHORSE), *pm = SCAN(PAT_OWMODEL), *po = SCAN(PAT_OWNER);
        if (ph && ps && pm && po) {
            g_pedBase = (int32_t *)rip(ph + 16, 2, 6); g_pedTab = (uint8_t **)rip(ph + 29, 3, 7);
            g_offPedIdx = *(int32_t *)(ph + 7); g_idxMask = *(uint32_t *)(ph + 12); g_pedEnt = *(int32_t *)(ph + 25);
            g_offMiType = *(int32_t *)(ps + 2); g_miMask = ps[8]; g_miPed = ps[11]; g_offSpecies = *(int32_t *)(ps + 16); g_horseSpecies = *(uint32_t *)(ps + 20);
            g_offArch = pm[3]; g_offHash = pm[11]; g_pzGlobal = (uint32_t *)rip(pm + 12, 2, 6);
            g_offOwner = *(int32_t *)(po + 19);
            if (pp && rip(pp + 11, 2, 6) == (void *)g_pedBase && rip(pp + 24, 3, 7) == (void *)g_pedTab) g_slotPlayer = *(int32_t *)(pp + 35);
            g_ownOk = g_offOwner > 0 && g_offOwner < 0x400 && g_pedEnt > 0 && g_pedEnt < 0x1000 && g_offSpecies > 0 && g_offSpecies < 0x1000 && g_offPedIdx > 0 && g_offPedIdx < 0x1000;
            if (g_pzGlobal && readable(g_pzGlobal, 4)) g_playerZero = *g_pzGlobal;
        }
        logf_("owner lookup %s: owner +%#x, archetype +%#x, model +%#x, type +%#x&%d==%d, species +%#x (horse %08x), ped table +%#llx/+%#llx entry %#x, player slot %#x, player_zero %08x",
              g_ownOk ? "on" : "OFF (owners unknown, owner rule off)", g_offOwner, g_offArch, g_offHash, g_offMiType, g_miMask, g_miPed, g_offSpecies, g_horseSpecies,
              (unsigned long long)(g_pedBase ? (uint8_t *)g_pedBase - mod : 0), (unsigned long long)(g_pedTab ? (uint8_t *)g_pedTab - mod : 0), g_pedEnt, g_slotPlayer, g_playerZero);
    }
    return 1;
}

static DWORD WINAPI worker(LPVOID unused) {
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart; }
    char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%s\\ClothFix.ini", g_dir);
    char buf[64];
    GetPrivateProfileStringA("ClothFix", "RefHz", "30", buf, sizeof buf, ini); g_ref = (float)atof(buf);
    if (!(g_ref >= 10.0f && g_ref <= 240.0f)) g_ref = 30.0f;
    GetPrivateProfileStringA("ClothFix", "BlendLead", "0.5", buf, sizeof buf, ini); g_lead = (float)atof(buf);
    if (!(g_lead >= 0.0f && g_lead <= 1.0f)) g_lead = 0.5f;
    g_enabled = GetPrivateProfileIntA("ClothFix", "Enabled", 1, ini) != 0;
    g_interpOn = GetPrivateProfileIntA("ClothFix", "Interpolation", 1, ini) != 0;
    g_interpB = GetPrivateProfileIntA("ClothFix", "InterpolateCharacter", 1, ini) != 0;
    g_interpA = GetPrivateProfileIntA("ClothFix", "SmoothWorldCloth", 1, ini) != 0;
    g_pinFollow = GetPrivateProfileIntA("ClothFix", "PinFollow", 1, ini) != 0;
    { char b[32]; GetPrivateProfileStringA("ClothFix", "PinLineShape", "0.3", b, sizeof b, ini); g_lineShape = (float)atof(b); }
    g_holdProj = GetPrivateProfileIntA("ClothFix", "HoldCorrection", 1, ini) != 0;
    g_holdOther = GetPrivateProfileIntA("ClothFix", "HoldOther", 0, ini);
    if (g_holdOther < 0 || g_holdOther > 2) g_holdOther = 0;
    g_logStats = GetPrivateProfileIntA("ClothFix", "LogStats", 0, ini) != 0;
    int toggleKey = GetPrivateProfileIntA("ClothFix", "ToggleKey", VK_F8, ini);
    GetPrivateProfileStringA("ClothFix", "ToggleModifier", "none", buf, sizeof buf, ini);
    int toggleMod = !_stricmp(buf, "alt") ? VK_MENU : !_stricmp(buf, "ctrl") ? VK_CONTROL : !_stricmp(buf, "shift") ? VK_SHIFT : 0;

    {
        char ver[64]; game_version(ver, sizeof ver);
        log_game_info(ver);
        if (!strcmp(ver, CF_TESTED)) logf_("game version %s (tested)", ver);
        else logf_("WARNING: game version %s is not tested (tested: %s). ClothFix still tries to install; "
                   "if the game crashes or cloth looks wrong, remove ClothFix.asi.", ver[0] ? ver : "unknown", CF_TESTED);
    }
    // The game unpacks its code after start: wait (cheap probe, 100 ms for 30 s, then 1 s, at most 2 min).
    int r = 0;
    for (DWORD t0 = GetTickCount(); ; ) {
        if (code_ready()) { r = install(); if (r) break; }
        DWORD el = GetTickCount() - t0;
        if (el > 120000) break;
#ifdef CLOTHFIX_HOT
        if (g_stop) break;
#endif
        Sleep(el < 30000 ? 100 : 1000);
    }
    if (r == 0) r = install();   // last full try (also logs which part is missing in the hot build)
    if (r != 1) { logf_("not installed (game code not found or ambiguous). Game build may differ; the game runs unmodified. Patterns: %s",
                        g_patlog[0] ? g_patlog : "game code never appeared (job site not found within 2 min)"); return 0; }
    logf_("installed: RefHz=%.0f, interpolation %s (character %d, world %d), lead %.2f, HoldOther %d, fix %s",
          g_ref, g_interpOn ? "on" : "off", g_interpB, g_interpA, g_lead, g_holdOther, g_enabled ? "ON" : "OFF");
#ifdef CLOTHFIX_DEV
    g_logStats = 1;
    int fdown[4] = {0, 0, 0, 0};
#endif

    uint64_t lastHits = 0, lastSkips = 0; DWORD lastT = GetTickCount(); int down = 0;
#ifdef CLOTHFIX_HOT
    while (!g_stop) {
#else
    for (;;) {
#endif
        Sleep(50);
        // keys count only while the game window is in front
        DWORD fgPid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
        int focus = fgPid == GetCurrentProcessId();
        int k = focus && toggleKey && (GetAsyncKeyState(toggleKey) & 0x8000) != 0 && (!toggleMod || (GetAsyncKeyState(toggleMod) & 0x8000) != 0);
        if (k && !down) { g_enabled = !g_enabled; logf_("fix %s", g_enabled ? "ON" : "OFF (vanilla)"); Beep(g_enabled ? 880 : 440, 80); }
        down = k;
#ifdef CLOTHFIX_DEV
        {   // F9: world cloth smoothing, F12: exclude one active piece at a time (runs like vanilla)
            int f9 = focus && (GetAsyncKeyState(VK_F9) & 0x8000), f12 = focus && (GetAsyncKeyState(VK_F12) & 0x8000);
            if (f9 && !fdown[0]) { g_bdNormals = !g_bdNormals; logf_("F9: normals %s", g_bdNormals ? "rebuilt from the shown cloth" : "game (from the simulation state)");
                if (g_bdNormals) { Beep(1000, 80); Beep(1000, 80); } else Beep(500, 200); }
            if (f12 && !fdown[2]) { g_alphaCredit = !g_alphaCredit; logf_("F12: blend progress %s", g_alphaCredit ? "from step credit (exact phase)" : "old (time / last interval)");
                if (g_alphaCredit) { Beep(1200, 80); Beep(1200, 80); } else Beep(400, 200); }
            for (int i = 0; i < INST_N; i++) if (g_inst[i].onew) {   // new or changed owner of a character cloth piece
                g_inst[i].onew = 0;
                char bl[96]; int o = 0; bl[0] = 0;
                for (int b = 0; b < 8 && b < g_inst[i].nbone && o < (int)sizeof bl - 12; b++) o += snprintf(bl + o, sizeof bl - o, "%s%x", b ? " " : "", (unsigned)g_inst[i].bones[b]);
                uint32_t m = g_inst[i].omodel;
                logf_("owner: inst %p -> %s (ped %p, model %08x%s, species %08x), verts %d, bones %d [%s]", g_inst[i].key, OW_NAME[g_inst[i].okind],
                      g_inst[i].owner, m, m && m == g_playerZero ? " player_zero" : m == 0x00b69710u ? " player_three" : "", g_inst[i].ospecies,
                      g_inst[i].ncl ? g_inst[i].ncnt[0] : 0, g_inst[i].nbone, bl);
            }
            int f10 = focus && (GetAsyncKeyState(VK_F10) & 0x8000);   // F10: pinned vertices follow the body / body-relative blend
            if (f10 && !fdown[3]) { g_mountMode = (g_mountMode + 1) % 3;
                logf_("F10: while riding %s", g_mountMode == 0 ? "same as on foot" : g_mountMode == 1 ? "game rate" : "keep the per-frame correction");
                for (int b = 0; b <= g_mountMode; b++) Beep(1000, 80); }
            int f7 = focus && (GetAsyncKeyState(VK_F7) & 0x8000);
            if (f7 && !fdown[1] && g_trN >= 400) { g_trDone = 0; g_trN = 0; logf_("F7: trace started"); Beep(1500, 60); }
            fdown[1] = f7 != 0;
            if (g_trDone) { g_trDone = 0;
                logf_("trace (S step, H held, N/n no body data, P plain hold, R late restore skipped; a = blend progress, mm = mean shown motion since last frame, cos = direction vs last frame's motion):");
                int64_t q0 = g_tr[0].q;
                for (int i = 0; i < 400; i += 4) { char b[400]; int o = 0;
                    for (int j = i; j < i + 4 && j < 400; j++) o += snprintf(b + o, sizeof b - o, "| %7.1fms %dv %c a%.2f %5.2fmm cos%+.2f ", (double)(g_tr[j].q - q0) * 1000.0 / g_qpf, g_tr[j].n, g_tr[j].k, g_tr[j].a, g_tr[j].mm, g_tr[j].cs);
                    logf_("%s", b); }
                Beep(800, 60); }
            fdown[0] = f9 != 0; fdown[2] = f12 != 0; fdown[3] = f10 != 0;
        }
#endif
        DWORD now = GetTickCount();
        if (g_logStats && now - lastT >= 10000) {
            uint64_t h = g_hits, sk = g_skips; double secs = (now - lastT) / 1000.0;
            logf_("cloth jobs %.1f/s, simulated %.1f/s, held A %ld B %ld, blended %ld, frozen verts %ld, corrections held %ld, "
                  "game skips %ld (smoothed %ld), pin-follow frames %ld (%s), game pin reads %ld, gun strap ends found %ld, fix %s",
                  (h - lastHits) / secs, ((h - lastHits) - (sk - lastSkips)) / secs, (long)g_holdA, (long)g_holdB,
                  (long)g_interp, (long)g_frozen, (long)g_projHeld, (long)g_skipSeen, (long)g_skipBlend, (long)g_pinFrames, g_pinFollow ? "on" : "off",
                  (long)g_skinCalls, (long)g_strapEnds, g_enabled ? "ON" : "OFF");
#ifdef CLOTHFIX_DEV
            for (int i = 0; i < INST_N; i++) if (g_inst[i].key && g_inst[i].calls) {
                ClothBuf *cb0 = g_inst[i].ncl ? cb_get(g_inst[i].cloths[0], 0) : NULL;
                logf_("   inst %p: queued %.1f/s, simulated %.1f/s, held %.1f/s, cloths %d (verts %d, pinned %d, game pins %d, pin shape %.3f), path %s, type %d, %s%s, pos %.1f %.1f %.1f, owner %s %08x%s",
                      g_inst[i].key, g_inst[i].calls / secs, g_inst[i].sims / secs, g_inst[i].held / secs, g_inst[i].ncl, g_inst[i].ncl ? g_inst[i].ncnt[0] : 0, cb0 && cb0->pinObs ? cb0->npin : -1, cb0 ? cb0->gpin : -1, cb0 && cb0->shapeN >= 0 ? cb0->shape : -1.0f,
                      g_inst[i].pk == 2 ? "B" : g_inst[i].pk == 1 ? "A" : "?", g_inst[i].ty, g_inst[i].mob ? "moving" : "static", g_inst[i].norec >= 3 ? ", unsmoothable (game rate)" : "", g_inst[i].pc[0], g_inst[i].pc[1], g_inst[i].pc[2], (g_inst[i].ty & ~0x10) == 2 ? OW_NAME[g_inst[i].okind] : "-", g_inst[i].omodel, g_inst[i].mounted ? " riding" : "");
                g_inst[i].calls = g_inst[i].sims = g_inst[i].held = 0;
            }
#endif
            logf_("probe: per-frame update calls %ld (no ctx %ld), render copy target set %ld, positions = recorded cloth %ld; body corrections before copy %ld, after %ld, no ctx %ld",
                  (long)g_rdCalls, (long)g_rdNoCtx, (long)g_rdDest, (long)g_rdMatch, (long)g_corrBefore, (long)g_corrAfter, (long)g_corrNoCtx);
            g_rdCalls = g_rdNoCtx = g_rdDest = g_rdMatch = g_corrBefore = g_corrAfter = g_corrNoCtx = 0;
            logf_("body display %s: steps %ld, composed frames %ld, restored %ld, plain holds %ld, no body data %ld, aborted (>2 m) %ld",
                  g_bd ? "ON" : "OFF", (long)g_bdSteps, (long)g_bdFrames, (long)g_bdRestore, (long)g_bdPlain, (long)g_bdNoSkin, (long)g_bdAbort);
            g_bdSteps = g_bdFrames = g_bdRestore = g_bdPlain = g_bdNoSkin = g_bdAbort = 0;
            logf_("restore mode %s, late restores skipped (game changed the cloth) %ld, normals rebuilt %ld", g_late ? "late" : "early", (long)g_lateSkip, (long)g_normDone); g_lateSkip = 0; g_normDone = 0;
            for (int b = 0; b < CB_N; b++) { ClothBuf *c = &g_cb[b]; if (!c->cloth || c->nStep + c->nHeld < 30) continue;
                logf_("   shown motion %dv: step frames %.2f mm (%d), held frames %.2f mm (%d)", c->n,
                      c->nStep ? c->mStep / c->nStep * 1000 : 0.0, c->nStep, c->nHeld ? c->mHeld / c->nHeld * 1000 : 0.0, c->nHeld);
                c->mStep = c->mHeld = 0; c->nStep = c->nHeld = 0; }
            for (int b = 0; b < CB_N; b++) { ClothBuf *c = &g_cb[b]; if (!c->cloth || !c->skCalls) continue;
                logf_("   skin %dv: calls %ld (held frames %ld), arg changes %ld (mask %#lx: 1 ctrl 2 a2 4 mats 8 nv 16 orig 32 bind 64 start 128 owner 256 owner matrix), target motion per call mean %.1f mm max %.1f mm",
                      c->n, (long)c->skCalls, (long)c->skHeld, (long)c->skChg, (unsigned long)c->skChgMask, c->skMotN ? c->skMotSum / c->skMotN * 1000 : 0.0f, c->skMotMax * 1000);
                c->skCalls = c->skHeld = c->skChg = c->skChgMask = c->skMotN = 0; c->skMotSum = c->skMotMax = 0; }
            g_holdA = g_holdB = g_interp = g_projHeld = g_frozen = g_skipSeen = g_skipBlend = g_pinFrames = 0;
            g_skinCalls = 0;
            lastHits = h; lastSkips = sk; lastT = now;
        }
    }
    return 0;
}

#ifdef CLOTHFIX_HOT
CF_EXPORT int HotLoad(const HotHost *h) {
    g_h = h;
    snprintf(g_dir, sizeof g_dir, "%s", h->dir);
    char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%s\\ClothFixDev16.log", g_dir);
    g_log = fopen(lp, "w");
    logf_("RDR2 ClothFix " CF_VER " hot plugin (keys F8 on/off, F7 coat trace, F9 normals from shown cloth / game, F10 riding mode, F12 blend progress credit / old) loaded");
    g_stop = 0;
    g_thr = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    return 0;
}
CF_EXPORT void HotUnload(void) {
    g_stop = 1;
    if (g_thr) { WaitForSingleObject(g_thr, 5000); CloseHandle(g_thr); g_thr = NULL; }
    logf_("unloaded (game code restored by DiagLoader)");
    if (g_log) { fclose(g_log); g_log = NULL; }
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID unused) {
    (void)unused; if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);
    return TRUE;
}
#else
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID unused) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        GetModuleFileNameA(h, g_dir, MAX_PATH);
        char *s = strrchr(g_dir, '\\'); if (s) *s = 0;
        char lp[MAX_PATH]; snprintf(lp, sizeof lp, "%s\\ClothFix.log", g_dir);
        g_log = fopen(lp, "w");
#ifdef CLOTHFIX_DEV
        logf_("RDR2 ClothFix " CF_VER " test build (keys F9/F10/F12) loaded");
#else
        logf_("RDR2 ClothFix " CF_VER " loaded");
#endif
        CloseHandle(CreateThread(NULL, 0, worker, NULL, 0, NULL));
    }
    return TRUE;
}
#endif
