// RDR2 High-FPS Cloth Fix (version: CF_VER below)
// Makes cloth (coats, straps, manes...) behave at any frame rate like it does at 30 FPS, smoothly.
//
// Build: -DCLOTHFIX_DEV = per-piece statistics in the log, -DCLOTHFIX_HOT = DiagLoader hot plugin.
//
// Verified against RDR2 1.0.1491.50 (Steam). All game locations are found by byte patterns that must match exactly
// once. Other game versions are not blocked (the log warns): the patterns do not cover the structure offsets
// below, so an untested version can crash.
//
// How it works:
//  * The game simulates every cloth piece once per rendered frame with a fixed step, so above 30 FPS cloth runs too
//    many steps per second and goes limp/stiff.
//  * Character cloth (clothes, horse manes) is simulated only RefHz times per second per piece. On the frames in
//    between ("held" frames) the game's cloth job still runs (render copies, flags, bookkeeping), but its simulation
//    call and its per-frame correction are skipped.
//  * World cloth (tents, flags, gun straps, gear) keeps the game's own rate by default: the game already simulates
//    it only every few frames. Wagon covers are the exception: they are simulated on every frame.
//  * Clothes of people are shown by "body display": the body's pose of this frame plus the cloth's offset from the
//    body, blended between the last two steps.
//  * Animal cloth (manes) and world cloth get a "plain blend" between the last two simulated shapes.
//  * Either way the real simulation state is put back before the game simulates again.
//  * Slow motion (Dead Eye etc.) is left to the game.
//
// Game locations (b1491.50 rvas): job queue 0x2d272b7, job wrapper 0x2d28a5c, simulation calls 0x29fa51d (path A,
// world cloth -> 0x29fa7b8) and 0x29f9365 (path B, character cloth -> 0x29f94b8), path A skip test 0x29fa44b, core
// step calls 0x28cd9bf / 0x28ccc3a (-> 0x28ccc48), per-frame correction calls 0x29f77cd / 0x29f7883 (-> 0x28c92a4),
// skinning call 0x29f987f (-> 0x29f9040), render normals 0x29f8cd0.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#ifdef CLOTHFIX_HOT
// DiagLoader hot plugin: load/unload/reload while the game runs. All code patches go through the loader, so they
// are undone on unload. Needs ClothFix.asi removed from the game folder (both patch the same places; this one
// refuses to install next to it).
#include "hotplug.h"
static const HotHost *g_h;
static volatile LONG g_stop = 0;
static HANDLE g_thr;
#define CF_EXPORT __declspec(dllexport)
#endif

#define CF_VER "1.6-beta4"
#define CF_TESTED "1.0.1491.50"

// ---- game structures (b1491.50) ----
enum {
    JOB_INST = 0x30,            // cloth job -> cloth instance
    INST_MATRIX = 0x160,        // instance -> prop matrix (valid for types 1, 8 and 32 only)
    INST_TYPE = 0x204,          // instance: cloth type (CT_*)
    CORE_POS = 0x00,            // cloth object of the core step: positions, float[4] per vertex
    CORE_COUNT = 0x50,          //   and vertex count (int)
    CTRL_VERLET = 0x20,         // characterClothController: phVerletCloth pointer per lod
    CTRL_LOD = 0x54,            //   and current lod (int8)
    VERLET_POS = 0x80,          // phVerletCloth: positions
    VERLET_COUNT = 0xa0,        //   and vertex count (uint16)
    OWNER_ROT = 8,              // skinning call, owner argument -> owner rotation (3 rows of 4 floats)
    SIMB_NORMALS = 0x10,        // path B simulation call, 2nd argument -> render normals
};
enum { CT_STATIC = 1, CT_CHARACTER = 2, CT_PROP = 8 };   // tents, flags, awnings / clothes, manes / gun straps, gear
#define MAX_VERTS 16384         // sanity limit; real cloth has a few hundred vertices
#define COVER_MIN_VERTS 100     // CT_PROP pieces this large are wagon covers (585 vertices); gun straps have about 40
#define AT(type, p, off) (*(type *)((uint8_t *)(p) + (off)))
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---- settings (ClothFix.ini) ----
static volatile LONG g_enabled = 1;
static float g_ref = 30.0f;     // RefHz
static float g_lead = 0.5f;     // BlendLead, plain blend only: 0 = one step behind, 1 = predicts ahead
static int g_blendWorld = 1, g_blendChar = 1;   // Interpolation with SmoothWorldCloth / InterpolateCharacter
static int g_holdCorr = 1;      // HoldCorrection
static int g_holdOther = 0;     // HoldOther, world cloth: 0 game rate, 1 all held, 2 all but static cloth held
static int g_logStats = 0;

// ---- state ----
static int64_t g_qpf = 1;
static char g_dir[MAX_PATH];
static FILE *g_log;
static DWORD g_tls = TLS_OUT_OF_INDEXES;   // JobCtx of the cloth job running on this thread
static char (*g_jobFn)(uint8_t *);         // the game's cloth job wrapper

// Statistics, written to the log every 10 s with LogStats=1 (then reset).
static struct {
    volatile LONG jobs, held, heldWorld, heldChar, corrHeld;        // scheduler
    volatile LONG blended, frozen, gameSkips, skipsBlended;         // plain blend
    volatile LONG coverSims;                                        // wagon covers: simulations the game would skip
    volatile LONG bdSteps, bdShown, bdRestored, bdPlain, bdNoData, bdAbort, bdChanged, normals;   // body display
} g_st;
static volatile LONG g_strapEnds = 0;      // gun strap vertices found to be moved by the game every frame (8 per strap)
#define COUNT(field) InterlockedIncrement(&g_st.field)

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

// ---- cloth instances ----
#define INST_BITS 10
#define INST_N (1 << INST_BITS)
#define INST_PROBES 32
#define MAX_CLOTHS 4            // cloth arrays tracked per instance
enum { PATH_UNKNOWN = 0, PATH_WORLD, PATH_CHARACTER };
enum { OW_UNKNOWN = 0, OW_PLAYER, OW_HUMAN, OW_HORSE, OW_ANIMAL, OW_NONE };

typedef struct {
    void *key;                      // the game's instance pointer, NULL = free
    // scheduler
    int64_t queued, lastSim;        // last time it was queued / picked for a physics step
    float credit;                   // physics steps owed
    int gameRate;                   // runs at the game's own rate (never held)
    int64_t simQpc, prevSim;        // times of its last two real simulations
    int noData;                     // simulations in a row we got nothing to smooth from
    // what it is
    int path, type;                 // PATH_*, CT_*
    int moved, hasPos; float pos0[3];   // static cloth that moved is not static
    void *owner; int64_t ownerTime; int okind; uint32_t omodel;   // owner ped, when it was looked up, OW_*, model hash
    // position arrays of its last simulation
    float *cloths[MAX_CLOTHS]; int ncnt[MAX_CLOTHS]; int ncl;
#ifdef CLOTHFIX_DEV
    volatile LONG calls, sims, held;
#endif
} Inst;
static Inst g_inst[INST_N];
#ifdef CLOTHFIX_DEV
#define DEV_COUNT(in, field) ((void)InterlockedIncrement(&(in)->field))
#else
#define DEV_COUNT(in, field) ((void)0)
#endif

// First table slot to probe for a pointer: the top bits of a multiplicative hash.
static int hash_slot(const void *p, int bits) { return (int)((((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - bits)); }

static Inst *inst_find(const void *key) {
    int h = hash_slot(key, INST_BITS);
    for (int k = 0; k < INST_PROBES; k++) { Inst *in = &g_inst[(h + k) & (INST_N - 1)]; if (in->key == key) return in; }
    return NULL;
}
// As inst_find, but takes a free or stale (not queued for 2 s) slot for a new piece. NULL = table busy.
static Inst *inst_get(void *key, int64_t now) {
    Inst *in = inst_find(key);
    if (in) return in;
    int h = hash_slot(key, INST_BITS);
    for (int k = 0; k < INST_PROBES; k++) {
        in = &g_inst[(h + k) & (INST_N - 1)];
        if (in->key && now - in->queued <= 2 * g_qpf) continue;
        memset(in, 0, sizeof *in);
        in->key = key; in->credit = 1.0f;
        in->queued = now - (int64_t)((double)g_qpf / g_ref);
        return in;
    }
    return NULL;
}
static int is_animal(const Inst *in) { return in->okind == OW_HORSE || in->okind == OW_ANIMAL; }
// Known from its first simulation on (the vertex count comes from there).
static int is_cover(const Inst *in) { return in->type == CT_PROP && in->ncl > 0 && in->ncnt[0] >= COVER_MIN_VERTS; }

// Per-job context (thread local while the game's job runs).
typedef struct {
    Inst *in;                       // NULL = unknown piece
    int hold;                       // held frame
    int path;                       // simulation call it reached: 0 = A world cloth, 1 = B character cloth
    int called;                     // the game reached the simulation call
    int coreless;                   // the simulation call runs without the physics core
    float alpha;                    // blend progress to the next physics step, 0..1
    float alphaSkip;                // the same for frames where the game itself skips world cloth
} JobCtx;
static JobCtx *job_ctx(void) { JobCtx *ctx = TlsGetValue(g_tls); return ctx && ctx->in ? ctx : NULL; }
// Clothes of people are shown by body display, everything else by the plain blend.
static int uses_bd(const Inst *in, int path) { return path && !is_animal(in); }

// ---- blend buffers: one per position array ----
#define CB_BITS 11
#define CB_N (1 << CB_BITS)         // world cloth is blended too, and towns have ~300 cloth instances
#define CB_PROBES 64
#define CB_GAP_MS 250               // not handled for this long: the saved shapes are out of date
#define CB_FREE_MS 10000            // not handled for this long: the slot can be reused

typedef struct {
    float *key; uint64_t used;      // the game's position array, last time we handled it
    int n; void *mem;               // vertices, the one allocation behind all arrays below
    // plain blend: shown = real + (pold - pnew) * kv
    int valid;                      // pold/pnew hold the last two simulated shapes
    int strap;                      // gun strap
    float *pold, *pnew, *pw;        // last two simulated shapes, positions after our last write
    float *kv, *kd;                 // per vertex: blend factor applied, its last change (KD_FROZEN = leave alone)
    uint8_t *gdrv;                  // per vertex: skipped frames on which the game moved it (gun straps)
    // body display: shown = body target + offset
    int bdHave;                     // offsets available: 0, 1 (newest only) or 2
    int tgFresh;                    // tg and R come from the current simulation call
    int disp;                       // the game's array holds the shown shape, sim holds the real state
    float R[9];                     // owner rotation
    float *tg, *bo, *bn;            // body targets, offsets of the last two steps
    float *sim, *shown;             // real simulation state, shape we left in the game's array
} ClothBuf;
#define KD_FROZEN 1e30f
static ClothBuf g_cb[CB_N];
static SRWLOCK g_cbLock = SRWLOCK_INIT;

static void cb_forget(ClothBuf *c) { c->valid = c->bdHave = c->tgFresh = c->disp = 0; }

static ClothBuf *cb_get(float *key, int create) {
    ClothBuf *r = NULL, *spare = NULL; uint64_t now = GetTickCount64();
    int h = hash_slot(key, CB_BITS);
    AcquireSRWLockExclusive(&g_cbLock);
    for (int k = 0; k < CB_PROBES && !r; k++) {
        ClothBuf *c = &g_cb[(h + k) & (CB_N - 1)];
        if (c->key == key) r = c;
        else if (!spare && (!c->key || now - c->used > CB_FREE_MS)) spare = c;
    }
    if (r && now - r->used > CB_GAP_MS) cb_forget(r);   // e.g. after Dead Eye: never blend from a shape that old
    if (!r && create && spare) { r = spare; r->key = key; r->n = 0; cb_forget(r); }
    if (r) r->used = now;
    ReleaseSRWLockExclusive(&g_cbLock);
    return r;
}
// (Re)allocate a buffer's arrays for n vertices. Returns 0 on failure.
static int cb_ensure(ClothBuf *c, int n) {
    if (c->n == n) return 1;
    enum { VEC4_ARRAYS = 8, VERT_BYTES = VEC4_ARRAYS * 16 + 2 * 4 + 1 };
    free(c->mem); c->n = 0; cb_forget(c);
    c->mem = calloc((size_t)n, VERT_BYTES);
    if (!c->mem) return 0;
    float *f = c->mem; size_t v = (size_t)n * 4;
    c->pold = f; c->pnew = f + v; c->pw = f + 2 * v; c->tg = f + 3 * v;
    c->bo = f + 4 * v; c->bn = f + 5 * v; c->sim = f + 6 * v; c->shown = f + 7 * v;
    c->kv = f + 8 * v; c->kd = c->kv + n; c->gdrv = (uint8_t *)(c->kd + n);
    c->n = n;
    return 1;
}
static size_t cb_bytes(const ClothBuf *c) { return (size_t)c->n * 16; }

// Buffer of an instance's k-th recorded array, or NULL if it has none that fits.
static ClothBuf *inst_buf(const Inst *in, int k) {
    ClothBuf *c = cb_get(in->cloths[k], 0);
    return c && c->n > 0 && c->n == in->ncnt[k] ? c : NULL;
}

// ---- plain blend (animal cloth, world cloth) ----
// The game also adjusts the positions outside the simulation step (collisions etc.), so the blend is applied as an
// offset on top of whatever is there: shown = real + (old - new) * k, with k going from 1 - lead to -lead.
// Before the next simulation the offset is taken out again, so physics sees the real state.
//
// Gun straps: the game re-attaches a strap's ends to the weapon EVERY frame (0x114a65c writes vertices 0-7 from two
// strap bones of the weapon), also on frames where it skips the strap simulation. Those vertices must stay exactly
// where the game puts them. A strap vertex the game changes on two skipped frames counts as game-driven. The count is
// kept on purpose: with the weapon at rest the game writes the same position again, which looks like "not moved".
static int game_driven(const ClothBuf *c, int i) { return c->strap && c->gdrv[i] >= 2; }

static void add_blend(ClothBuf *c, float *pos, int i, float k) {
    float *p = pos + i * 4; const float *o = c->pold + i * 4, *w = c->pnew + i * 4;
    p[0] += (o[0] - w[0]) * k; p[1] += (o[1] - w[1]) * k; p[2] += (o[2] - w[2]) * k;
}
// New physics step: save the shape and apply the first blend factor.
static void blend_start(ClothBuf *c, float *pos, float k) {
    if (c->valid) { float *t = c->pold; c->pold = c->pnew; c->pnew = t; }
    else memcpy(c->pold, pos, cb_bytes(c));
    memcpy(c->pnew, pos, cb_bytes(c));
    c->valid = 1;
    for (int i = 0; i < c->n; i++) {
        c->kv[i] = c->kd[i] = 0;     // kd stays 0: only the small per-frame steps are judged in blend_to, not this first jump
        if (game_driven(c, i)) continue;
        add_blend(c, pos, i, k); c->kv[i] = k;
    }
    memcpy(c->pw, pos, cb_bytes(c));
}
// Frame without physics: move every vertex to blend factor 'target', except vertices whose last blend step the
// game pushed back (collision with the body): those keep their factor until the next physics step.
static void blend_to(ClothBuf *c, float *pos, float target) {
    for (int i = 0; i < c->n; i++) {
        const float *p = pos + i * 4, *o = c->pold + i * 4, *w = c->pnew + i * 4, *q = c->pw + i * 4;
        float nx = p[0] - q[0], ny = p[1] - q[1], nz = p[2] - q[2];     // what the game did since our last write
        if (c->strap && c->gdrv[i] < 2 && (fabsf(nx) > 1e-5f || fabsf(ny) > 1e-5f || fabsf(nz) > 1e-5f) && ++c->gdrv[i] == 2) {
            c->kd[i] = 0; InterlockedIncrement(&g_strapEnds);
        }
        if (game_driven(c, i) || c->kd[i] == KD_FROZEN) continue;
        float dx = (o[0] - w[0]) * c->kd[i], dy = (o[1] - w[1]) * c->kd[i], dz = (o[2] - w[2]) * c->kd[i];   // our last step
        float dd = dx * dx + dy * dy + dz * dz, dot = nx * dx + ny * dy + nz * dz;
        if (dd > 1e-12f && dot < -0.25f * dd) { c->kd[i] = KD_FROZEN; COUNT(frozen); continue; }
        float k = target - c->kv[i];
        add_blend(c, pos, i, k); c->kv[i] += k; c->kd[i] = k;
    }
    memcpy(c->pw, pos, cb_bytes(c));
}
static void blend_remove(ClothBuf *c, float *pos) {
    for (int i = 0; i < c->n; i++) {
        if (game_driven(c, i)) continue;
        add_blend(c, pos, i, -c->kv[i]); c->kv[i] = c->kd[i] = 0;
    }
}
// Safe to write into pos only if the game's array still holds about what we left there (the game moves vertices by a
// few cm per frame at most). If the cloth was freed or reused, drop its saved shapes.
static int blend_usable(ClothBuf *c, const float *pos) {
    if (!c || !c->valid) return 0;
    const int probe[3] = {0, c->n / 2, c->n - 1};
    for (int j = 0; j < 3; j++) {
        const float *p = pos + probe[j] * 4, *q = c->pw + probe[j] * 4;
        float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
        if (!(dx * dx + dy * dy + dz * dz < 4.0f)) { c->valid = 0; return 0; }
    }
    return 1;
}
// Blend factor for progress a. With blending switched off the newest shape is shown.
static float blend_factor(int character, float a) { return (character ? g_blendChar : g_blendWorld) ? 1.0f - a - g_lead : 0.0f; }

static void blend_all(Inst *in, float target, volatile LONG *counter) {
    for (int k = 0; k < in->ncl; k++) {
        ClothBuf *c = inst_buf(in, k);
        if (!blend_usable(c, in->cloths[k])) continue;
        blend_to(c, in->cloths[k], target);
        InterlockedIncrement(counter);
    }
}
static void blend_remove_all(Inst *in) {
    for (int k = 0; k < in->ncl; k++) {
        ClothBuf *c = inst_buf(in, k);
        if (blend_usable(c, in->cloths[k])) blend_remove(c, in->cloths[k]);
    }
}

// ---- body display (clothes of people) ----
// Snapshot, at each real step: every vertex's offset from its own body target in the owner's model frame:
//   m_i = R * pos_i - tg_i   (tg = the game's skinning output for this step, R = owner rotation)
// Compose, every frame: shown_i = (tg_now_i + m_old_i + (m_new_i - m_old_i) * alpha) rotated back by R_now.
// The shown positions stay in the game's array for its render copy; the real state goes back at the start of the
// piece's next job (bd_restore), before the game's body correction and simulation run.
// Held frames get fresh body targets from the game's own simulation call run with the physics core skipped;
// everything that call changes is undone. Pinned vertices have m = 0 and need no special care.
static void bd_snapshot(ClothBuf *c, const float *pos) {
    float *t = c->bo; c->bo = c->bn; c->bn = t;
    const float *R = c->R;
    for (int i = 0; i < c->n; i++) {
        const float *p = pos + i * 4, *g = c->tg + i * 4; float *m = c->bn + i * 4;
        for (int a = 0; a < 3; a++) m[a] = R[a * 3] * p[0] + R[a * 3 + 1] * p[1] + R[a * 3 + 2] * p[2] - g[a];
    }
    c->bdHave = c->bdHave ? 2 : 1;
}
static void bd_compose(ClothBuf *c, float *pos, float a) {   // pos holds the simulation state
    memcpy(c->sim, pos, cb_bytes(c));
    if (!g_blendChar) a = 1.0f;     // no blending: the newest offset, still on the body's current pose
    const float *R = c->R;
    for (int i = 0; i < c->n; i++) {
        const float *g = c->tg + i * 4, *mn = c->bn + i * 4, *mo = c->bdHave >= 2 ? c->bo + i * 4 : mn;
        float v[3], *p = pos + i * 4;
        for (int k = 0; k < 3; k++) v[k] = g[k] + mo[k] + (mn[k] - mo[k]) * a;
        float x = v[0] * R[0] + v[1] * R[3] + v[2] * R[6];
        float y = v[0] * R[1] + v[1] * R[4] + v[2] * R[7];
        float z = v[0] * R[2] + v[1] * R[5] + v[2] * R[8];
        float dx = x - p[0], dy = y - p[1], dz = z - p[2];
        if (!(dx * dx + dy * dy + dz * dz < 4.0f)) {   // > 2 m off (teleport, cut, bad data): show the simulation
            memcpy(pos, c->sim, cb_bytes(c)); c->disp = 0; COUNT(bdAbort); return;
        }
        p[0] = x; p[1] = y; p[2] = z;
    }
    memcpy(c->shown, pos, cb_bytes(c)); c->disp = 1; COUNT(bdShown);
}
// If something else changed the shown positions in between (teleport, reset), leave them and start over.
static void bd_restore(Inst *in) {
    for (int k = 0; k < in->ncl; k++) {
        float *pos = in->cloths[k]; ClothBuf *c = inst_buf(in, k);
        if (!c || !c->disp) continue;
        c->disp = 0;
        const int probe[3] = {0, c->n / 2, c->n - 1}; int same = 1;
        for (int j = 0; j < 3; j++) if (memcmp(pos + probe[j] * 4, c->shown + probe[j] * 4, 12)) same = 0;
        if (same) { memcpy(pos, c->sim, cb_bytes(c)); COUNT(bdRestored); }
        else { c->bdHave = 0; COUNT(bdChanged); }
    }
}
// Before the simulation call. Same results as clothfix_pre.
static int bd_pre(JobCtx *ctx) {
    Inst *in = ctx->in;
    int ok = in->ncl > 0;
    for (int k = 0; k < in->ncl; k++) {   // owner just became known: take out a plain blend from before
        ClothBuf *c = inst_buf(in, k);
        if (blend_usable(c, in->cloths[k])) blend_remove(c, in->cloths[k]);
        if (c) c->valid = 0;
        if (!c || !c->bdHave) ok = 0;
    }
    if (!ctx->hold) { in->ncl = 0; return 2; }   // recorded again by the core step hooks
    COUNT(heldChar);
    if (!ok) { COUNT(bdPlain); return 1; }       // nothing to compose from yet
    for (int k = 0; k < in->ncl; k++) {
        ClothBuf *c = inst_buf(in, k); if (!c) continue;
        memcpy(c->sim, in->cloths[k], cb_bytes(c)); c->tgFresh = 0;
    }
    ctx->coreless = 1;
    return 2;
}
static void bd_post(JobCtx *ctx) {
    Inst *in = ctx->in;
    if (ctx->coreless) {   // held frame: undo what the call changed, compose from the fresh targets
        ctx->coreless = 0;
        for (int k = 0; k < in->ncl; k++) {
            ClothBuf *c = inst_buf(in, k); if (!c) continue;
            memcpy(in->cloths[k], c->sim, cb_bytes(c));
            if (c->tgFresh) bd_compose(c, in->cloths[k], ctx->alpha); else COUNT(bdNoData);
        }
        return;
    }
    int got = 0;
    for (int k = 0; k < in->ncl; k++) {
        ClothBuf *c = cb_get(in->cloths[k], 1);
        if (!c || !cb_ensure(c, in->ncnt[k])) continue;
        if (!c->tgFresh) { c->bdHave = 0; COUNT(bdNoData); continue; }
        bd_snapshot(c, in->cloths[k]); COUNT(bdSteps);
        bd_compose(c, in->cloths[k], ctx->alpha);
        c->tgFresh = 0; got = 1;
    }
    in->noData = got ? 0 : in->noData + 1;
}

// A character cloth controller's current position array and vertex count. 0 = none.
static int ctrl_positions(const void *ctrl, float **pos, int *n) {
    int lod = AT(int8_t, ctrl, CTRL_LOD);
    if (lod < 0 || lod > 3) return 0;
    const uint8_t *verlet = AT(uint8_t *, ctrl, CTRL_VERLET + lod * 8);
    if (!verlet) return 0;
    *pos = AT(float *, verlet, VERLET_POS); *n = AT(uint16_t, verlet, VERLET_COUNT);
    return *pos && *n > 0 && *n <= MAX_VERTS;
}
// The game builds the render normals inside the simulation call, from the simulation state. Body display shows other
// positions, which made the light pop at every step, so the normals are rebuilt from the shown cloth.
typedef void (*NormFn)(void *ctrl, uint64_t a2, void *a3, uint64_t n, float *pos, float *out);
static NormFn g_normFn;
static void bd_normals(void *ctrl, uint8_t *a2) {
    float *pos; int n;
    if (!g_normFn || !ctrl || !a2 || !ctrl_positions(ctrl, &pos, &n)) return;
    float *out = AT(float *, a2, SIMB_NORMALS);
    ClothBuf *c = cb_get(pos, 0);
    if (!out || !c || !c->disp || c->n != n) return;
    g_normFn(ctrl, 0, NULL, (uint64_t)n, pos, out);
    COUNT(normals);
}

// ---- the game's cloth job ----
static char run_job(uint8_t *job, int hold) {
    JobCtx ctx = { .in = inst_find(AT(void *, job, JOB_INST)), .hold = hold };
    Inst *in = ctx.in;
    int64_t oldSim = 0, oldPrev = 0;
    if (in) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        oldSim = in->simQpc; oldPrev = in->prevSim;
        int64_t iv = oldSim - oldPrev;      // progress over the piece's last real interval, 4 to 500 ms
        if (iv < g_qpf / 250) iv = g_qpf / 250;
        if (iv > g_qpf / 2) iv = g_qpf / 2;
        ctx.alphaSkip = clampf((float)((double)(now.QuadPart - oldSim) / (double)iv), 0.0f, 1.0f);
        // Exact phase to the next step. A piece at the game's rate has just stepped whenever this is used.
        ctx.alpha = in->gameRate ? 0.0f : clampf(in->credit, 0.0f, 1.0f);
        if (!hold && now.QuadPart - oldSim > g_qpf / 1000) { in->prevSim = oldSim; in->simQpc = now.QuadPart; }
        bd_restore(in);
    }
    void *outer = TlsGetValue(g_tls);
    TlsSetValue(g_tls, &ctx);
    char r = g_jobFn(job);
    TlsSetValue(g_tls, outer);
    // The game itself skips the simulation call on some frames (world cloth such as gun straps is often
    // simulated only every few frames). If it skipped a job we picked for a physics step, give the step
    // back so it lands on the next frame where the game really simulates (otherwise the two patterns
    // beat against each other and the cloth updates only a few times per second).
    if (in && !hold && !ctx.called) {
        in->credit = fminf(in->credit + 1.0f, 1.5f);
        in->simQpc = oldSim; in->prevSim = oldPrev;
    }
    return r;
}
static char hold_job(uint8_t *job) { return run_job(job, 1); }
static char sim_job(uint8_t *job) { return run_job(job, 0); }
// First job after the fix was turned off or slow motion began: give the game its real simulation state back.
static char release_job(uint8_t *job) {
    Inst *in = inst_find(AT(void *, job, JOB_INST));
    if (in) {
        bd_restore(in);
        blend_remove_all(in);
        for (int k = 0; k < in->ncl; k++) { ClothBuf *c = inst_buf(in, k); if (c) cb_forget(c); }
        in->ncl = 0;
    }
    return g_jobFn(job);
}

// Around the game's simulation call (path: 0 = A world cloth, 1 = B character cloth).
// Returns 0 = pass through, 1 = skip the call, 2 = call, then clothfix_post.
int __attribute__((used)) clothfix_pre(int path) {
    JobCtx *ctx = job_ctx();
    if (!ctx) return 0;
    Inst *in = ctx->in;
    ctx->called = 1; ctx->path = path;
    in->path = path ? PATH_CHARACTER : PATH_WORLD;
    if (uses_bd(in, path)) return bd_pre(ctx);
    if (ctx->hold) {
        if (path) COUNT(heldChar); else COUNT(heldWorld);
        blend_all(in, blend_factor(path, ctx->alpha), &g_st.blended);
        return 1;
    }
    blend_remove_all(in);
    in->ncl = 0;                    // recorded again by the core step hooks during this simulation
    return 2;
}
void __attribute__((used)) clothfix_post(void *ctrl, uint8_t *a2) {
    JobCtx *ctx = job_ctx();
    if (!ctx) return;
    Inst *in = ctx->in;
    if (uses_bd(in, ctx->path)) { bd_post(ctx); bd_normals(ctrl, a2); return; }
    if (ctx->path) in->noData = in->ncl ? 0 : in->noData + 1;
    for (int k = 0; k < in->ncl; k++) {
        ClothBuf *c = cb_get(in->cloths[k], 1);
        if (!c || !cb_ensure(c, in->ncnt[k])) continue;
        c->strap = !ctx->path && in->type == CT_PROP;
        blend_start(c, in->cloths[k], blend_factor(ctx->path, ctx->alpha));
    }
}
// At the core step call (rdx = cloth object): remember which arrays this simulation moves.
// Returns 1 = skip the physics core (body display, held frame).
int __attribute__((used)) clothfix_core(void *unused, void *cloth) {
    (void)unused;
    JobCtx *ctx = job_ctx();
    if (!ctx || !cloth) return 0;
    if (ctx->coreless) return 1;
    if (ctx->hold) return 0;
    float *pos = AT(float *, cloth, CORE_POS); int n = AT(int, cloth, CORE_COUNT);
    if (!pos || n <= 0 || n > MAX_VERTS) return 0;
    Inst *in = ctx->in;
    int k = 0;
    while (k < in->ncl && in->cloths[k] != pos) k++;
    if (k == MAX_CLOTHS) return 0;
    in->cloths[k] = pos; in->ncnt[k] = n;
    if (k == in->ncl) in->ncl++;
    return 0;
}
// At the game's per-frame correction (called in the job, outside the simulation call): it pulls vertices back toward
// the body every frame. On held frames it would act on a frozen cloth several times per physics step, so it is held too.
int __attribute__((used)) clothfix_correction(void) {
    JobCtx *ctx = TlsGetValue(g_tls);
    if (!g_holdCorr || !ctx || !ctx->hold) return 0;
    COUNT(corrHeld); return 1;
}
// At the game's own skip of a world cloth simulation. Returns 1 = simulate anyway, 0 = skip.
// On a skipped frame the game still updates the render data, so the blend moves toward the newest state, like on our
// own held frames.
// Wagon covers don't skip: they hang on hoop bones that wobble on every frame, and at the game's ~60 simulations per
// second the cover trails them by a frame and clips through the wood. Gun straps keep the skips: simulated on every
// frame they look stiff. With the fix off or in slow motion a job has no context, so the game's choice stands.
int __attribute__((used)) clothfix_skipped(void) {
    JobCtx *ctx = job_ctx();
    if (ctx && is_cover(ctx->in)) {
        if (!ctx->hold) COUNT(coverSims);
        return 1;
    }
    COUNT(gameSkips);
    if (ctx && g_blendWorld) blend_all(ctx->in, blend_factor(0, ctx->hold ? ctx->alpha : ctx->alphaSkip), &g_st.skipsBlended);
    return 0;
}
// The game's skinning call inside the path B simulation (rcx = characterClothController): keep its output (body
// targets in model space) and the owner rotation for body display.
typedef void (*SkinFn)(void *, uint64_t, void *, uint64_t, void *, void *, uint64_t, void *, void *);
static SkinFn g_skinFn;
static void clothfix_skin(void *ctrl, uint64_t a2, void *mats, uint64_t nv, void *orig, void *bind, uint64_t a7, void *out, void *owner) {
    g_skinFn(ctrl, a2, mats, nv, orig, bind, a7, out, owner);
    JobCtx *ctx = job_ctx(); float *pos; int n;
    if (!ctx || !uses_bd(ctx->in, ctx->path) || !ctrl || !out || !owner) return;
    if (!ctrl_positions(ctrl, &pos, &n) || n != (int)(uint32_t)nv) return;
    const float *M = AT(const float *, owner, OWNER_ROT);
    if (!M) return;
    ClothBuf *c = cb_get(pos, 1);
    if (!c || !cb_ensure(c, n)) return;
    memcpy(c->tg, out, cb_bytes(c));
    for (int a = 0; a < 3; a++) { c->R[a] = M[a]; c->R[3 + a] = M[4 + a]; c->R[6 + a] = M[8 + a]; }
    c->tgFresh = 1;
}

// ---- owner lookup (read from the game) ----
// [inst + owner] = owner ped of a character cloth instance. The checks copy the game's natives: IS_PED_HUMAN (ped
// table slot 0 empty), IS_PED_A_PLAYER (slot 0xf0 set), _IS_THIS_MODEL_A_HORSE (archetype type == ped and species ==
// "species_horse"). Every offset is read from the game code by pattern at install; if one is missing, owners stay
// "unknown" and animal cloth is treated like clothes.
#ifdef CLOTHFIX_DEV
static const char *const OW_NAME[] = { "unknown", "player", "human", "horse", "animal", "none" };
#endif
static struct {
    int ok;
    int owner, arch, model, pedIdx, entSize, playerSlot, miType, miMask, miPed, species;
    uint32_t idxMask, horse;
    int32_t *pedBase; uint8_t **pedTab;
} g_own = { .playerSlot = -1 };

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
static int max2(int a, int b) { return a > b ? a : b; }
static int owner_kind(void *ped, uint32_t *model) {
    *model = 0;
    if (!ped) return OW_NONE;
    if (!g_own.ok || ((uintptr_t)ped & 7) || !readable(ped, (size_t)max2(g_own.pedIdx, g_own.arch) + 8)) return OW_UNKNOWN;
    uint8_t *arch = AT(uint8_t *, ped, g_own.arch);
    if (!arch || ((uintptr_t)arch & 7) || !readable(arch, (size_t)max2(max2(g_own.species, g_own.model), g_own.miType) + 4)) return OW_UNKNOWN;
    *model = AT(uint32_t, arch, g_own.model);
    if ((arch[g_own.miType] & g_own.miMask) != g_own.miPed) return OW_UNKNOWN;   // owner is not a ped
    if (AT(uint32_t, arch, g_own.species) == g_own.horse) return OW_HORSE;
    uint8_t *tab = *g_own.pedTab;
    uint32_t id = (AT(uint32_t, ped, g_own.pedIdx) & g_own.idxMask) - (uint32_t)*g_own.pedBase;
    if (!tab || id > g_own.idxMask) return OW_UNKNOWN;
    uint8_t *e = tab + (size_t)id * (size_t)g_own.entSize;
    if (!readable(e, (size_t)g_own.entSize)) return OW_UNKNOWN;
    if (AT(void *, e, 0) != NULL) return OW_ANIMAL;   // IS_PED_HUMAN is false
    return g_own.playerSlot >= 0 && AT(void *, e, g_own.playerSlot) != NULL ? OW_PLAYER : OW_HUMAN;
}

// ---- scheduler ----
// Refresh what we know about a piece: type, owner (character cloth), whether static cloth moves.
static void inst_identify(Inst *in, void *inst, int64_t now) {
    in->type = AT(int, inst, INST_TYPE);
    if ((in->type & ~0x10) == CT_CHARACTER && g_own.ok) {
        void *owner = AT(void *, inst, g_own.owner);
        if (owner != in->owner || !in->ownerTime || now - in->ownerTime > 2 * g_qpf) {   // the address may be reused
            in->okind = owner_kind(owner, &in->omodel); in->owner = owner; in->ownerTime = now;
        }
    } else if (in->type == CT_STATIC) {
        const float *m = AT(const float *, inst, INST_MATRIX);
        if (!m || !(fabsf(m[12]) < 1e5f && fabsf(m[13]) < 1e5f && fabsf(m[14]) < 1e5f)) return;
        if (!in->hasPos) { memcpy(in->pos0, m + 12, sizeof in->pos0); in->hasPos = 1; }
        float dx = m[12] - in->pos0[0], dy = m[13] - in->pos0[1], dz = m[14] - in->pos0[2];
        if (dx * dx + dy * dy + dz * dz > 1.0f) in->moved = 1;   // more than 1 m
    }
}
static int wants_game_rate(const Inst *in) {
    if (in->path == PATH_CHARACTER) return in->noData >= 3;   // cloth we can't smooth
    // World cloth. A piece whose path is not known yet also runs at the game rate until its first simulation call.
    return g_holdOther == 0 || (g_holdOther == 2 && in->type == CT_STATIC && !in->moved);
}
// Each piece earns RefHz * (real time since it was last queued) steps and simulates when it has one.
static int take_step(Inst *in, int64_t now) {
    if (!in->gameRate) {
        // Queued again in the frame of its step (within 1.5 ms): simulate too. Times stay, so the window can't stretch.
        if (now - in->lastSim < g_qpf * 3 / 2000) return 1;
        double dt = fmin((double)(now - in->queued) / (double)g_qpf, 0.5);
        float c = in->credit + (float)dt * g_ref;
        in->queued = now;
        if (c < 0.999f) { in->credit = c; return 0; }
        in->credit = fminf(c - 1.0f, 0.5f);
    } else in->credit = 1.0f;
    in->queued = in->lastSim = now;
    return 1;
}
// Called from the job queue (once per cloth instance per frame): xmm0 = job step value (returned unchanged),
// rdx = job. Decides whether this instance simulates or holds this frame by swapping the job's function.
float __attribute__((used)) clothfix_schedule(float step, uint8_t *job) {
    COUNT(jobs);
    void *inst = AT(void *, job, JOB_INST), **jobFn = (void **)job;
    LARGE_INTEGER q; QueryPerformanceCounter(&q); int64_t now = q.QuadPart;
    if (!g_enabled || step < 1.0f) {                       // off, or slow motion: vanilla
        Inst *in = inst_find(inst);
        if (in && in->ncl && now - in->queued <= g_qpf / 4) *jobFn = (void *)&release_job;
        return step;
    }
    Inst *in = inst_get(inst, now);
    if (!in) return step;                                  // table busy: vanilla
    if (now - in->queued > g_qpf / 4) in->ncl = 0;         // not queued for a while: forget its cloth arrays
    DEV_COUNT(in, calls);
    inst_identify(in, inst, now);
    in->gameRate = wants_game_rate(in);
    int sim = take_step(in, now);
    if (sim) DEV_COUNT(in, sims); else { COUNT(held); DEV_COUNT(in, held); }
    *jobFn = sim ? (void *)&sim_job : (void *)&hold_job;
    return step;
}

// ---- assembly glue ----
uint64_t g_back = 0;                        // return address after the job queue patch
uint64_t g_skipCont = 0, g_skipBack = 0;    // continue (simulate) / skip targets of the path A skip test
uint64_t g_simA = 0, g_simB = 0, g_coreA = 0, g_coreB = 0, g_corrA = 0, g_corrB = 0;   // original call targets

// Path A skip test. Replaces 17 bytes at 0x29fa44b: mov r15,[rdx+rax*8]; cmp byte [rbp+0xcf],r12b (r12 = 0); jne skip.
// [rbp+0xcf] is the game's skip flag. If clothfix_skipped wants the simulation, the flag is cleared and tested again.
// Entered by jmp inside the game function; the stack is realigned here (rbx is saved and used as frame). The mov, movups,
// lea and pop after "test" leave its result in the flags.
__attribute__((naked)) void clothfix_skiphook(void) {
    __asm__ volatile(
        "mov (%rdx,%rax,8), %r15\n"
        "1: cmpb $0, 0xcf(%rbp)\n jne 2f\n"
        "jmp *g_skipCont(%rip)\n"
        "2: push %rbx\n mov %rsp, %rbx\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n"
        "and $-16, %rsp\n sub $0x80, %rsp\n"
        "movups %xmm0, 0x20(%rsp)\n movups %xmm1, 0x30(%rsp)\n movups %xmm2, 0x40(%rsp)\n"
        "movups %xmm3, 0x50(%rsp)\n movups %xmm4, 0x60(%rsp)\n movups %xmm5, 0x70(%rsp)\n"
        "call clothfix_skipped\n test %eax, %eax\n"
        "movups 0x20(%rsp), %xmm0\n movups 0x30(%rsp), %xmm1\n movups 0x40(%rsp), %xmm2\n"
        "movups 0x50(%rsp), %xmm3\n movups 0x60(%rsp), %xmm4\n movups 0x70(%rsp), %xmm5\n"
        "lea -0x38(%rbx), %rsp\n"
        "pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n pop %rax\n pop %rbx\n"
        "jz 3f\n"
        "movb $0, 0xcf(%rbp)\n jmp 1b\n"
        "3: jmp *g_skipBack(%rip)\n");
}

// Wrapper for a simulation call: clothfix_pre, then maybe the call, then maybe clothfix_post. Stack arguments are
// copied (16 qwords).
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

// Wrapper for a call that can be skipped: check(rcx, rdx) != 0 = return 'ret' instead of calling.
#define CHECK_HOOK(name, check, ret, target) \
__attribute__((naked)) void name(void) { __asm__ volatile( \
    "push %%rcx\n push %%rdx\n push %%r8\n push %%r9\n sub $0x68, %%rsp\n" \
    "movups %%xmm0, 0x20(%%rsp)\n movups %%xmm1, 0x30(%%rsp)\n movups %%xmm2, 0x40(%%rsp)\n movups %%xmm3, 0x50(%%rsp)\n" \
    "call " #check "\n" \
    "movups 0x20(%%rsp), %%xmm0\n movups 0x30(%%rsp), %%xmm1\n movups 0x40(%%rsp), %%xmm2\n movups 0x50(%%rsp), %%xmm3\n" \
    "add $0x68, %%rsp\n pop %%r9\n pop %%r8\n pop %%rdx\n pop %%rcx\n" \
    "test %%eax, %%eax\n jnz 1f\n jmp *" #target "(%%rip)\n 1: mov $" #ret ", %%eax\n ret\n" ::: "memory"); }
CHECK_HOOK(clothfix_corrA_hook, clothfix_correction, 1, g_corrA)
CHECK_HOOK(clothfix_corrB_hook, clothfix_correction, 1, g_corrB)
CHECK_HOOK(clothfix_coreA_hook, clothfix_core, 0, g_coreA)
CHECK_HOOK(clothfix_coreB_hook, clothfix_core, 0, g_coreB)

// Job queue trampoline: entered by an absolute jmp from the game. The stack is realigned to 16 bytes here instead of
// assuming the game's alignment (true in b1491.50, but not guaranteed in other builds).
__attribute__((naked)) void clothfix_tramp(void) {
    __asm__ volatile(
        "push %rbp\n mov %rsp, %rbp\n"
        "push %rax\n push %rcx\n push %rdx\n push %r8\n push %r9\n push %r10\n push %r11\n"
        "and $-16, %rsp\n sub $0x80, %rsp\n"
        "movups %xmm1, 0x20(%rsp)\n movups %xmm2, 0x30(%rsp)\n movups %xmm3, 0x40(%rsp)\n"
        "movups %xmm4, 0x50(%rsp)\n movups %xmm5, 0x60(%rsp)\n"
        "mov %rcx, %rdx\n call clothfix_schedule\n"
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

// ---- install ----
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
static const int PAT_CORRA[] = {0xC6,0x44,0x24,0x28,0x00, 0xF3,0x0F,0x11,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1, 0x48,0x83,0xC4,0x68, 0xC3};
static const int PAT_CORRB[] = {0xF3,0x0F,0x11,0x5C,0x24,0x20, 0xF3,0x0F,0x7F,0x44,0x24,0x50, 0xE8,-1,-1,-1,-1, 0x48,0x83,0xC4,0x60, 0x5B, 0xC3};
// the two calls of the core cloth step rva 0x28ccc48 (rdx = cloth object)
static const int PAT_COREA[] = {0x48,0x8B,0xD1, 0x33,0xC9, 0xF3,0x0F,0x7F,0x45,0xBF, 0xE8,-1,-1,-1,-1, 0x48,0x81,0xC4,0xF0,0x00,0x00,0x00, 0x5D, 0xC3};
static const int PAT_COREB[] = {0xB1,0x01, 0x66,0x0F,0x7F,0xA4,0x24,0xA0,0x00,0x00,0x00, 0xE8,-1,-1,-1,-1, 0x48,0x81,0xC4,0xB8,0x00,0x00,0x00, 0xC3};
// path B skinning call: mov rax,[r8+0xb0]; mov r8,r13; mov [rsp+0x20],rax; call 0x29f9040
static const int PAT_SKIN[] = {0x49,0x8B,0x80,0xB0,0x00,0x00,0x00, 0x4D,0x8B,0xC5, 0x48,0x89,0x44,0x24,0x20, 0xE8,-1,-1,-1,-1};
// render normals function 0x29f8cd0 (optional)
static const int PAT_NORMALS[] = {0x48,0x8B,0xC4,0x48,0x89,0x58,0x08,0x48,0x89,0x68,0x10,0x48,0x89,0x70,0x18,0x48,0x89,0x78,0x20,0x41,0x56,0x48,0x83,0xEC,0x50,0x48,0x8B,0xBC,0x24,0x88,0x00,0x00,0x00,0x48,0x8B,0xD9};
// owner lookup (optional). IS_PED_HUMAN body +0xfda3e5, IS_PED_A_PLAYER body +0xcc8cec,
// _IS_THIS_MODEL_A_HORSE body +0xfde634, cloth callback +0x6d68cb (model hash), cloth job +0x2d2b8ea (owner field)
static const int PAT_OWHUMAN[] = {0x48,0x85,0xC0, 0x74,-1, 0x8B,0x80,0x9C,0x00,0x00,0x00, 0x25,0xFF,0xFF,0x01,0x00, 0x2B,0x05,-1,-1,-1,-1, 0x48,0x69,0xC8,0x48,0x01,0x00,0x00, 0x48,0x8B,0x05,-1,-1,-1,-1, 0x48,0x83,0x3C,0x01,0x00, 0x0F,0x94,0xC3};
static const int PAT_OWPLAYER[] = {0x8B,0x81,0x9C,0x00,0x00,0x00, 0x25,0xFF,0xFF,0x01,0x00, 0x2B,0x05,-1,-1,-1,-1, 0x48,0x69,0xC8,0x48,0x01,0x00,0x00, 0x48,0x8B,0x05,-1,-1,-1,-1, 0x48,0x83,0xBC,0x01,0xF0,0x00,0x00,0x00,0x00, 0x0F,0x95,0xC0, 0xC3};
static const int PAT_OWHORSE[] = {0x8A,0x8A,0xA3,0x00,0x00,0x00, 0x80,0xE1,0x07, 0x80,0xF9,0x06, 0x75,-1, 0x81,0xBA,0x00,0x03,0x00,0x00, -1,-1,-1,-1, 0x0F,0x94,0xC0};
static const int PAT_OWMODEL[] = {0x49,0x8B,0x40,0x20, 0x48,0x85,0xC0, 0x74,0x03, 0x8B,0x40,0x60, 0x3B,0x05};
static const int PAT_OWNER[] = {0x48,0x8B,0x05,-1,-1,-1,-1, 0x44,0x88,0x75,0x08, 0x48,0x85,0xC0, 0x74,-1, 0x48,0x8B,0x8E,0xC0,0x01,0x00,0x00, 0x48,0x8D,0x55,0x08, 0xFF,0xD0};

// Patches made so far, so a failed install can be undone.
static struct { uint8_t *at; size_t n; uint8_t orig[32]; } g_patch[16];
static int g_npatch = 0;
static int write_code(uint8_t *at, const void *bytes, size_t n) {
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
static int patch_bytes(uint8_t *at, const void *bytes, size_t n) {
    if (g_npatch == (int)(sizeof g_patch / sizeof *g_patch) || n > sizeof g_patch[0].orig) return 0;
    g_patch[g_npatch].at = at; g_patch[g_npatch].n = n; memcpy(g_patch[g_npatch].orig, at, n);
    if (!write_code(at, bytes, n)) return 0;
    g_npatch++;
    return 1;
}
static void undo_patches(void) {
    while (g_npatch > 0) { g_npatch--; write_code(g_patch[g_npatch].at, g_patch[g_npatch].orig, g_patch[g_npatch].n); }
}

// Executable memory for the call stubs, within rel32 reach below the game's module.
static uint8_t *alloc_stubs(uint8_t *mod) {
#ifdef CLOTHFIX_HOT
    return g_h->alloc_near(g_h, mod, 256);
#else
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity, base = (uintptr_t)mod & ~(gran - 1);
    for (uintptr_t d = gran; d < 0x70000000; d += gran) {
        void *p = VirtualAlloc((void *)(base - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (p) return p;
    }
    return NULL;
#endif
}
// Writes "jmp [rip+0]; to" (14 bytes).
static void put_jmp(uint8_t *at, void *to) {
    uint64_t t = (uint64_t)to;
    at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4); memcpy(at + 6, &t, 8);
}
// Point a 5-byte "call rel32" at a stub that jumps to hook; origOut gets the old target.
static int redirect_call(uint8_t *call, uint8_t *stub, void *hook, uint64_t *origOut) {
    if (call[0] != 0xE8) return 0;
    intptr_t disp = (intptr_t)(stub - (call + 5));
    if (disp > INT32_MAX || disp < INT32_MIN) return 0;
    *origOut = (uint64_t)rip(call, 1, 5);
    put_jmp(stub, hook);
    int32_t d32 = (int32_t)disp;
    return patch_bytes(call + 1, &d32, 4);
}
static int write_jmp(uint8_t *at, size_t len, void *to) {
    uint8_t patch[32]; memset(patch, 0x90, sizeof patch);
    put_jmp(patch, to);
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

static void find_owner_offsets(uint8_t *text, size_t size) {
    uint8_t *ph = SCAN(PAT_OWHUMAN), *pp = SCAN(PAT_OWPLAYER), *ps = SCAN(PAT_OWHORSE), *pm = SCAN(PAT_OWMODEL), *po = SCAN(PAT_OWNER);
    if (ph && ps && pm && po) {
        g_own.pedBase = (int32_t *)rip(ph + 16, 2, 6); g_own.pedTab = (uint8_t **)rip(ph + 29, 3, 7);
        g_own.pedIdx = AT(int32_t, ph, 7); g_own.idxMask = AT(uint32_t, ph, 12); g_own.entSize = AT(int32_t, ph, 25);
        g_own.miType = AT(int32_t, ps, 2); g_own.miMask = ps[8]; g_own.miPed = ps[11];
        g_own.species = AT(int32_t, ps, 16); g_own.horse = AT(uint32_t, ps, 20);
        g_own.arch = pm[3]; g_own.model = pm[11];
        g_own.owner = AT(int32_t, po, 19);
        if (pp && rip(pp + 11, 2, 6) == (void *)g_own.pedBase && rip(pp + 24, 3, 7) == (void *)g_own.pedTab) g_own.playerSlot = AT(int32_t, pp, 35);
        g_own.ok = g_own.owner > 0 && g_own.owner < 0x400;
    }
    logf_("owner lookup %s: owner +%#x, archetype +%#x, model +%#x, type +%#x&%d==%d, species +%#x (horse %08x), ped index +%#x, table entry %#x, player slot %d",
          g_own.ok ? "on" : "OFF (animal cloth is treated like clothes)", g_own.owner, g_own.arch, g_own.model, g_own.miType, g_own.miMask, g_own.miPed,
          g_own.species, g_own.horse, g_own.pedIdx, g_own.entSize, g_own.playerSlot);
}

// 1 = installed, 0 = game code not there (yet), -1 = can't install (nothing stays patched).
static int install(void) {
    uint8_t *text; size_t size;
    if (!text_range(&text, &size)) return 0;
    g_ambiguous = 0; g_patlog[0] = 0;
    uint8_t *site = SCAN(PAT_SITE), *sa = SCAN(PAT_SIMA), *sb = SCAN(PAT_SIMB), *ca = SCAN(PAT_COREA), *cb = SCAN(PAT_COREB);
    uint8_t *pa = SCAN(PAT_CORRA), *pb = SCAN(PAT_CORRB);
    if (g_ambiguous) { logf_("game code matched in more than one place (%d patterns)", g_ambiguous); return -1; }
    if (!site || !sa || !sb || !ca || !cb || !pa || !pb) {
#ifdef CLOTHFIX_HOT
        logf_("game code not found. Is ClothFix.asi still in the game folder? Remove it and restart.");
        return -1;
#else
        return 0;
#endif
    }
    static const uint8_t wrapHead[] = {0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x59,0x50};
    if (site[-0x2f] != 0x48 || site[-0x2e] != 0x8D || site[-0x2d] != 0x05) { logf_("job wrapper lea not found"); return -1; }
    uint8_t *wrap = rip(site - 0x2f, 3, 7);
    if (memcmp(wrap, wrapHead, sizeof wrapHead) != 0) { logf_("job wrapper layout unexpected"); return -1; }
    g_jobFn = (char (*)(uint8_t *))wrap;

    // Optional: the fix works without them, but shows less smoothly.
    uint8_t *skip = SCAN(PAT_SKIPA), *skin = SCAN(PAT_SKIN), *norm = SCAN(PAT_NORMALS);
    find_owner_offsets(text, size);
    logf_("patterns: %s", g_patlog);
    if (!skip) logf_("world cloth skip site not found: world cloth is not smoothed, wagon covers can clip");
    if (!skin) logf_("skinning call not found: clothes of people can't be smoothed and run at the game's rate");
    if (!norm) logf_("normals function not found: light on clothes can flicker");
    g_normFn = (NormFn)norm;

    uint8_t *stubs = alloc_stubs((uint8_t *)GetModuleHandleA(NULL));
    if (!stubs) { logf_("stub alloc failed"); return -1; }
    if (g_tls == TLS_OUT_OF_INDEXES && (g_tls = TlsAlloc()) == TLS_OUT_OF_INDEXES) { logf_("TlsAlloc failed"); return -1; }
    if (skip) { g_skipCont = (uint64_t)(skip + 17); g_skipBack = (uint64_t)(skip + 17 + 0xC6); }
    g_back = (uint64_t)(site + 16);
    // The job queue goes last: until then no job has a context and every other hook just passes through.
    if (!redirect_call(ca + 10, stubs, (void *)&clothfix_coreA_hook, &g_coreA) ||
        !redirect_call(cb + 11, stubs + 16, (void *)&clothfix_coreB_hook, &g_coreB) ||
        !redirect_call(pa + 11, stubs + 32, (void *)&clothfix_corrA_hook, &g_corrA) ||
        !redirect_call(pb + 12, stubs + 48, (void *)&clothfix_corrB_hook, &g_corrB) ||
        !redirect_call(sa + 6, stubs + 64, (void *)&clothfix_simA_hook, &g_simA) ||
        !redirect_call(sb + 11, stubs + 80, (void *)&clothfix_simB_hook, &g_simB) ||
        (skin && !redirect_call(skin + 15, stubs + 96, (void *)&clothfix_skin, (uint64_t *)&g_skinFn)) ||
        (skip && !write_jmp(skip, 17, (void *)&clothfix_skiphook)) ||
        !write_jmp(site, 16, (void *)&clothfix_tramp)) {
        undo_patches(); logf_("patching failed"); return -1;
    }
    return 1;
}

// ---- worker thread: settings, install, toggle key, statistics ----
static float ini_float(const char *ini, const char *key, float def, float lo, float hi) {
    char buf[64]; GetPrivateProfileStringA("ClothFix", key, "", buf, sizeof buf, ini);
    float v = buf[0] ? (float)atof(buf) : def;
    return v >= lo && v <= hi ? v : def;
}
static int ini_int(const char *ini, const char *key, int def) { return (int)GetPrivateProfileIntA("ClothFix", key, def, ini); }

static int g_toggleKey, g_toggleMod;
static void load_settings(void) {
    char ini[MAX_PATH + 16], buf[64]; snprintf(ini, sizeof ini, "%s\\ClothFix.ini", g_dir);
    g_enabled = ini_int(ini, "Enabled", 1) != 0;
    g_ref = ini_float(ini, "RefHz", 30.0f, 10.0f, 240.0f);
    g_lead = ini_float(ini, "BlendLead", 0.5f, 0.0f, 1.0f);
    int blend = ini_int(ini, "Interpolation", 1) != 0;
    g_blendChar = blend && ini_int(ini, "InterpolateCharacter", 1) != 0;
    g_blendWorld = blend && ini_int(ini, "SmoothWorldCloth", 1) != 0;
    g_holdCorr = ini_int(ini, "HoldCorrection", 1) != 0;
    g_holdOther = ini_int(ini, "HoldOther", 0);
    if (g_holdOther < 0 || g_holdOther > 2) g_holdOther = 0;
    g_logStats = ini_int(ini, "LogStats", 0) != 0;
#ifdef CLOTHFIX_DEV
    g_logStats = 1;
#endif
    g_toggleKey = ini_int(ini, "ToggleKey", VK_F8);
    GetPrivateProfileStringA("ClothFix", "ToggleModifier", "none", buf, sizeof buf, ini);
    g_toggleMod = !_stricmp(buf, "alt") ? VK_MENU : !_stricmp(buf, "ctrl") ? VK_CONTROL : !_stricmp(buf, "shift") ? VK_SHIFT : 0;
}

static int stopping(void) {
#ifdef CLOTHFIX_HOT
    return g_stop != 0;
#else
    return 0;
#endif
}
// The game unpacks its code after start: wait (cheap probe, 100 ms for 30 s, then 1 s, at most 2 min).
static int wait_and_install(void) {
    for (DWORD t0 = GetTickCount(), el = 0; el <= 120000 && !stopping(); el = GetTickCount() - t0) {
        int r = code_ready() ? install() : 0;
        if (r) return r;
        Sleep(el < 30000 ? 100 : 1000);
    }
    return stopping() ? 0 : install();   // last full try, also logs which part is missing
}

static int key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static void poll_toggle(void) {
    static int down = 0;
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);   // only while the game window is in front
    int k = pid == GetCurrentProcessId() && g_toggleKey && key_down(g_toggleKey) && (!g_toggleMod || key_down(g_toggleMod));
    if (k && !down) { g_enabled = !g_enabled; logf_("fix %s", g_enabled ? "ON" : "OFF (vanilla)"); Beep(g_enabled ? 880 : 440, 80); }
    down = k;
}

#define TAKE(field) ((long)InterlockedExchange(&g_st.field, 0))
static void log_stats(double secs) {
    long jobs = TAKE(jobs), held = TAKE(held);
    logf_("fix %s: cloth jobs %.1f/s, simulated %.1f/s, held frames world %ld people+animals %ld, corrections held %ld",
          g_enabled ? "ON" : "OFF", jobs / secs, (jobs - held) / secs, TAKE(heldWorld), TAKE(heldChar), TAKE(corrHeld));
    logf_("   plain blend: %ld on held frames, %ld on the game's own skips (of %ld), frozen verts %ld, gun strap ends found %ld",
          TAKE(blended), TAKE(skipsBlended), TAKE(gameSkips), TAKE(frozen), (long)g_strapEnds);
    logf_("   wagon covers: %.1f extra simulations/s", TAKE(coverSims) / secs);
    logf_("   body display: steps %ld, shown frames %ld, restored %ld, normals rebuilt %ld; plain holds %ld, no body data %ld, aborted (>2 m) %ld, changed by the game %ld",
          TAKE(bdSteps), TAKE(bdShown), TAKE(bdRestored), TAKE(normals), TAKE(bdPlain), TAKE(bdNoData), TAKE(bdAbort), TAKE(bdChanged));
#ifdef CLOTHFIX_DEV
    for (int i = 0; i < INST_N; i++) {
        Inst *in = &g_inst[i];
        if (!in->key || !in->calls) continue;
        logf_("   inst %p: queued %.1f/s, simulated %.1f/s, held %.1f/s, cloths %d (verts %d), path %s, type %d%s%s, owner %s %08x",
              in->key, in->calls / secs, in->sims / secs, in->held / secs, in->ncl, in->ncl ? in->ncnt[0] : 0,
              in->path == PATH_CHARACTER ? "B" : in->path == PATH_WORLD ? "A" : "?", in->type, in->moved ? ", moved" : "",
              in->noData >= 3 ? ", can't be smoothed (game rate)" : "", OW_NAME[in->okind], in->omodel);
        in->calls = in->sims = in->held = 0;
    }
#endif
}

static DWORD WINAPI worker(LPVOID unused) {
    (void)unused;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart;
    load_settings();
    char ver[64]; game_version(ver, sizeof ver);
    log_game_info(ver);
    if (!strcmp(ver, CF_TESTED)) logf_("game version %s (tested)", ver);
    else logf_("WARNING: game version %s is not tested (tested: %s). ClothFix still tries to install; "
               "if the game crashes or cloth looks wrong, remove ClothFix.asi.", ver[0] ? ver : "unknown", CF_TESTED);
    if (wait_and_install() != 1) {
        logf_("not installed: the game runs unmodified. Patterns: %s", g_patlog[0] ? g_patlog : "not searched");
        return 0;
    }
    logf_("installed: RefHz=%.0f, blending people+animals %s, world %s, lead %.2f, HoldCorrection %d, HoldOther %d, fix %s",
          g_ref, g_blendChar ? "on" : "off", g_blendWorld ? "on" : "off", g_lead, g_holdCorr, g_holdOther, g_enabled ? "ON" : "OFF");
    for (DWORD last = GetTickCount(); !stopping(); Sleep(50)) {
        poll_toggle();
        DWORD now = GetTickCount();
        if (g_logStats && now - last >= 10000) { log_stats((now - last) / 1000.0); last = now; }
    }
    return 0;
}

static void open_log(const char *name, const char *kind) {
    char path[MAX_PATH + 32]; snprintf(path, sizeof path, "%s\\%s", g_dir, name);
    g_log = fopen(path, "w");
    logf_("RDR2 ClothFix " CF_VER "%s loaded", kind);
}
#ifdef CLOTHFIX_HOT
CF_EXPORT int HotLoad(const HotHost *h) {
    g_h = h;
    snprintf(g_dir, sizeof g_dir, "%s", h->dir);
    open_log("ClothFixHot.log", " hot plugin");
    g_stop = 0;
    g_thr = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    return g_thr ? 0 : 1;
}
CF_EXPORT void HotUnload(void) {
    g_stop = 1;
    if (g_thr) { WaitForSingleObject(g_thr, 5000); CloseHandle(g_thr); g_thr = NULL; }
    logf_("unloaded (game code restored by DiagLoader)");
    if (g_log) { fclose(g_log); g_log = NULL; }
}
#endif
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID unused) {
    (void)unused;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(h);
#ifndef CLOTHFIX_HOT
    GetModuleFileNameA(h, g_dir, MAX_PATH);
    char *s = strrchr(g_dir, '\\'); if (s) *s = 0;
    open_log("ClothFix.log", "");
    HANDLE t = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    if (t) CloseHandle(t);
#endif
    return TRUE;
}
