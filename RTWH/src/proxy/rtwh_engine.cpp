// RTWH engine probe: low-overhead read-only hooks on the game's field/LOD event paths.
// Targets are RVAs in WILD HEARTS.exe (runtime image base + RVA). Each hook is installed only if
// the existing prologue bytes match the known build; otherwise the probe skips it (fail-closed).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>

#include "MinHook.h"
#include "rtwh_engine.h"

namespace {

RtwhEngineTraceFn g_trace = nullptr;
std::atomic<int> g_probe_on{0};
HMODULE g_main = nullptr;
uint64_t g_base = 0;

struct HookSlot
{
    const char* name;
    uint32_t rva;
    uint8_t expect[16];
    LPVOID target = nullptr;
    LPVOID trampoline = nullptr;
    bool installed = false;
};

// Prologue bytes read from WILD HEARTS.exe.dump.exe (image base 0x140000000).
HookSlot g_hooks[] = {
    {"field_look", 0x3d908a0, {0x40,0x55,0x48,0x8d,0x6c,0x24,0xa9,0x48,0x81,0xec,0x00,0x01,0x00,0x00,0x48,0xc7}},
    {"model_lod", 0x3d5ffc0, {0x48,0x85,0xd2,0x0f,0x84,0x36,0x03,0x00,0x00,0x4c,0x8b,0xdc,0x56,0x48,0x81,0xec}},
    {"look_loop", 0x3d94730, {0x48,0x89,0x5c,0x24,0x10,0x48,0x89,0x4c,0x24,0x08,0x56,0x48,0x83,0xec,0x60,0x80}},
    {"lod_pre", 0x3d26780, {0x48,0x8b,0xc4,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48}},
    {"vis_set", 0x3d862d0, {0x40,0x55,0x53,0x56,0x57,0x48,0x8d,0x6c,0x24,0xc1,0x48,0x81,0xec,0xa8,0x00,0x00}},
    {"update_cull", 0x3d88210, {0x48,0x85,0xc9,0x0f,0x84,0x1b,0x15,0x00,0x00,0x48,0x8b,0xc4,0x55,0x41,0x54,0x41}},
    {"cull_worker", 0x3d89760, {0x48,0x89,0x4c,0x24,0x08,0x55,0x53,0x56,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57}},
    {"field_pre", 0x3d95fc0, {0x40,0x53,0x48,0x83,0xec,0x30,0x48,0x8b,0x05,0x33,0x15,0xbc,0x02,0x48,0x8b,0xd9}},
    {"field_update", 0x3d95de0, {0x48,0x89,0x5c,0x24,0x18,0x57,0x48,0x83,0xec,0x30,0x48,0x83,0x3d,0x5e,0x01,0xbc}},
    {"gfx_cfg", 0x38cf3c0, {0x4c,0x8b,0xdc,0x55,0x56,0x48,0x8b,0xec,0x48,0x83,0xec,0x68,0x48,0x8b,0x05,0xfd}},
    // run 43 A/B: model_sys_v4 / model_sys_v3 hooks removed to test whether persistent fieldObjectLODDistScale=4 alone fixes LOD.
};

struct StackLog
{
    std::mutex mu;
    uint64_t hashes[24] = {};
    int n = 0;
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> logged{0};
};

StackLog g_st_chg, g_st_modellod, g_st_vis, g_st_loop;
std::atomic<int> g_loop_logged{0};
std::atomic<int> g_pre_calls{0};
std::atomic<int> g_vis_calls{0};
std::atomic<uint64_t> g_last_draw_ms{0};
std::atomic<int> g_draw_logs{0};

// Draw-submission call-stack capture (one stack per (PS, size-class) key) for target LOD families.
// Fast path is a lock-free atomic flag per key so steady-state cost per draw is one load.
struct DrawStackLog
{
    std::mutex mu;
    uint64_t stack_hashes[40] = {};
    int n = 0;
};
DrawStackLog g_draw_stacks;
std::atomic<uint8_t> g_draw_key_seen[12];

int TargetDrawPsSlot(uint64_t ps)
{
    switch (ps)
    {
    case 0xf9f98457b5a9c9fcULL: return 0; // staircase / tree T detailed & proxy
    case 0x95e232e309da5e12ULL: return 1; // tree T proxy / other
    case 0xa02f808c313df64dULL: return 2; // tree T detailed
    case 0xb20be35459a2018cULL: return 3; // tree T detailed
    case 0x12f58d21c2ade65bULL: return 4; // same-key family (staircase LOD?)
    case 0x395499330f6f745bULL: return 5; // same-key family
    default: return -1;
    }
}

void CaptureDrawStack(uint64_t ps, uint32_t idx, uint64_t vb_va, uint64_t ib_va)
{
    if (!g_trace || !g_base)
        return;
    const int slot = TargetDrawPsSlot(ps);
    if (slot < 0)
        return;
    const int ki = slot * 2 + (idx <= 32 ? 1 : 0);
    if (g_draw_key_seen[ki].load(std::memory_order_relaxed) != 0)
        return; // already recorded this (ps, proxy/big) key: no capture, no lock

    void* frames[40] = {};
    USHORT n = RtlCaptureStackBackTrace(1, 40, frames, nullptr);
    uint64_t rvas[32] = {};
    int rn = 0;
    const uint64_t end = g_base + 0x15720000ULL;
    for (int i = 0; i < (int)n && rn < 32; ++i)
    {
        uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
        if (a >= g_base && a < end)
            rvas[rn++] = a - g_base;
    }
    if (!rn)
        return;
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < rn; ++i)
    {
        h ^= rvas[i];
        h *= 1099511628211ULL;
    }
    std::lock_guard<std::mutex> lk(g_draw_stacks.mu);
    if (g_draw_key_seen[ki].exchange(1, std::memory_order_relaxed) != 0)
        return;
    int same = 0;
    for (int i = 0; i < g_draw_stacks.n; ++i)
        if (g_draw_stacks.stack_hashes[i] == h)
        {
            same = i + 1;
            break;
        }
    const int id = g_draw_stacks.n + 1;
    if (g_draw_stacks.n < 40)
    {
        g_draw_stacks.stack_hashes[g_draw_stacks.n++] = h;
    }
    char buf[1024];
    if (same)
    {
        // Same engine call path as an earlier stack: log the key mapping without re-spamming the addresses.
        std::snprintf(buf, sizeof(buf), "probe: drawstack #%d ps=%016llx idx=%u vb=%llx ib=%llx stack=(same as #%d)",
                      id, (unsigned long long)ps, idx, (unsigned long long)vb_va, (unsigned long long)ib_va, same);
    }
    else
    {
        int off = std::snprintf(buf, sizeof(buf), "probe: drawstack #%d ps=%016llx idx=%u vb=%llx ib=%llx stack=[",
                                id, (unsigned long long)ps, idx, (unsigned long long)vb_va, (unsigned long long)ib_va);
        for (int i = 0; i < rn && off < (int)sizeof(buf) - 32; ++i)
            off += std::snprintf(buf + off, sizeof(buf) - off, "%s+0x%llx", i ? "," : "", (unsigned long long)rvas[i]);
        std::snprintf(buf + off, sizeof(buf) - off, "]");
    }
    g_trace("%s", buf);
}

// CLevelOfDetailComponent (+0x32 id, +0x40 LOD level) diagnostics for PreUpdate.
std::atomic<int> g_lodchg_logs{0};
std::atomic<int> g_lodsum_logs{0};
std::atomic<uint64_t> g_lodchg_total{0};
std::atomic<int> g_lodcomp_dumped{0};
std::atomic<int> g_engine_lod_override{0}; // 0=read-only, 1..4 force level (mode-1)
std::atomic<float> g_engine_lod_scale{0.0f}; // >1: scale distance thresholds (500/1000/4500)
std::atomic<int> g_model_quality_floor{0}; // >0: floor gfx config modelQualityID (+0x28) to this value on load

// Config sweep overrides. Defaults: int -1 (off), float 0 (off).
std::atomic<int> g_cfg_sweep_int[RTWH_CFG_INT_COUNT] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
std::atomic<float> g_cfg_sweep_float[RTWH_CFG_FLOAT_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f};
struct CfgIntDef { int offset; bool is_byte; const char* name; };
const CfgIntDef kCfgSweepIntDefs[RTWH_CFG_INT_COUNT] = {
    {0x24, false, "configPresetID"},
    {0x28, false, "modelQualityID"},
    {0x2c, false, "textureFilteringID"},
    {0x30, false, "shadowQualityID"},
    {0x34, false, "reflectionQualityID"},
    {0x38, false, "globalIlluminationID"},
    {0x3c, false, "cloudQualityID"},
    {0x48, false, "particleVisibleNumType"},
    {0x4c, false, "proceduralDensityID"},
    {0x59, true, "enableHDR"},
    {0x5c, true, "enableDOF"},
    {0x5a, true, "enableMotionBlur"},
    {0x5b, true, "enableAmbientOcclusion"},
};
struct CfgFloatDef { int offset; const char* name; };
const CfgFloatDef kCfgSweepFloatDefs[RTWH_CFG_FLOAT_COUNT] = {
    {0x68, "RLRSampleScale"},
    {0x6c, "shadowClipDistScale"},
    {0x70, "fieldObjectClipDistScale"},
    {0x74, "fieldObjectLODDistScale"},
};
thread_local uint64_t tl_lod_ptrs[512];
thread_local uint32_t tl_lod_orig[512]; // last engine-computed (un-overridden) level per component
typedef float (*RtwhLodDistFn)(uint32_t*, uint16_t*);
RtwhLodDistFn g_lodDistFn = nullptr; // sub_143a59530: distance(camera, object id)

// ---- Hardware-read/write watchpoint on CLevelOfDetailComponent+0x40 (find the consumer) ----
std::atomic<int> g_watch_enable{0};
std::atomic<int> g_watch_armed{0};
std::atomic<int> g_watch_hits{0};
std::atomic<int> g_watch_chosen{0};
uint64_t g_watch_addrs[4] = {};
PVOID g_veh = nullptr;

void SetSelfWatchpoints(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    CONTEXT c;
    RtlCaptureContext(&c);
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    c.Dr0 = a0;
    c.Dr1 = a1;
    c.Dr2 = a2;
    c.Dr3 = a3;
    c.Dr6 = 0;
    uint64_t dr7 = 0;
    if (a0 || a1 || a2 || a3)
    {
        dr7 |= 0x100ULL; // LE
        const uint64_t addrs[4] = {a0, a1, a2, a3};
        for (int i = 0; i < 4; ++i)
        {
            if (!addrs[i])
                continue;
            dr7 |= (1ULL << (i * 2));                   // L_i local enable
            dr7 |= (3ULL << (16 + i * 4));              // RW_i = 11 (read/write)
            dr7 |= (3ULL << (18 + i * 4));              // LEN_i = 11 (4 bytes)
        }
    }
    c.Dr7 = dr7;
    SetThreadContext(GetCurrentThread(), &c);
}

LONG CALLBACK LodWatchVeh(PEXCEPTION_POINTERS ep)
{
    if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!g_watch_armed.load(std::memory_order_relaxed))
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    const uint64_t dr6 = c->Dr6;
    if ((dr6 & 0xFULL) == 0)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t rip = c->Rip;
    const uint64_t base = g_base;
    int slot = 0;
    for (int i = 0; i < 4; ++i)
        if (dr6 & (1ULL << i))
        {
            slot = i;
            break;
        }
    const uint64_t wa = g_watch_addrs[slot];
    c->Dr0 = c->Dr1 = c->Dr2 = c->Dr3 = 0;
    c->Dr6 = 0;
    c->Dr7 = 0;
    g_watch_armed.store(0, std::memory_order_relaxed);
    const int hit = g_watch_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_trace && hit <= 12)
    {
        void* frames[24] = {};
        USHORT n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        char buf[1400];
        int off = std::snprintf(buf, sizeof(buf), "probe: watch #%d slot=%d addr=%llx rip=+0x%llx dr6=%llx stack=[", hit, slot,
                                (unsigned long long)wa, (unsigned long long)(rip - base), (unsigned long long)dr6);
        const uint64_t end = base + 0x15720000ULL;
        bool first = true;
        for (int i = 0; i < (int)n && off < (int)sizeof(buf) - 32; ++i)
        {
            uint64_t v = reinterpret_cast<uint64_t>(frames[i]);
            if (v >= base && v < end)
            {
                off += std::snprintf(buf + off, sizeof(buf) - off, "%s+0x%llx", first ? "" : ",", (unsigned long long)(v - base));
                first = false;
            }
        }
        std::snprintf(buf + off, sizeof(buf) - off, "]");
        g_trace("%s", buf);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Original trampolines.
typedef uint64_t (*Fn2)(uint64_t, uint64_t);
typedef uint64_t (*Fn3)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (*Fn1)(uint64_t);
Fn2 g_origLookHandler = nullptr;
Fn2 g_origModelLod = nullptr;
Fn3 g_origLookLoop = nullptr;
Fn1 g_origLodPre = nullptr;
Fn1 g_origVisSet = nullptr;
Fn1 g_origUpdateCull = nullptr;
Fn1 g_origCullWorker = nullptr;
Fn1 g_origFieldPre = nullptr;
Fn1 g_origFieldUpdate = nullptr;
Fn3 g_origGfxCfg = nullptr;
Fn1 g_origModelV4 = nullptr;
Fn2 g_origModelV3 = nullptr;
std::atomic<int> g_modelv4_calls{0};
std::atomic<int> g_modelv3_calls{0};
std::atomic<int> g_update_cull_calls{0};
std::atomic<int> g_cull_worker_calls{0};
std::atomic<int> g_field_pre_calls{0};
std::atomic<int> g_field_update_calls{0};
std::mutex g_once_mu;
uint64_t g_once_done = 0;

uint64_t SafeRead64(uint64_t addr)
{
    if (!addr || IsBadReadPtr(reinterpret_cast<const void*>(addr), 8))
        return 0;
    return *reinterpret_cast<const uint64_t*>(addr);
}

uint32_t SafeRead32(uint64_t addr)
{
    if (!addr || IsBadReadPtr(reinterpret_cast<const void*>(addr), 4))
        return 0;
    return *reinterpret_cast<const uint32_t*>(addr);
}

uint64_t SafeRead8(uint64_t addr)
{
    if (!addr || IsBadReadPtr(reinterpret_cast<const void*>(addr), 1))
        return 0;
    return *reinterpret_cast<const uint8_t*>(addr);
}

bool IsReadableRange(uint64_t addr, size_t len);

void LogOnceStack(int bit, const char* tag, uint64_t a);

void CaptureStack(StackLog& sl, const char* tag, const char* extra)
{
    void* frames[28] = {};
    USHORT n = RtlCaptureStackBackTrace(1, 28, frames, nullptr);
    uint64_t rvas[20] = {};
    int rn = 0;
    uint64_t end = g_base + 0x15720000ULL;
    for (int i = 0; i < (int)n && rn < 20; ++i)
    {
        uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
        if (a >= g_base && a < end)
            rvas[rn++] = a - g_base;
    }
    if (!rn)
        return;
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < rn; ++i)
    {
        h ^= rvas[i];
        h *= 1099511628211ULL;
    }
    std::lock_guard<std::mutex> lk(sl.mu);
    for (int i = 0; i < sl.n; ++i)
        if (sl.hashes[i] == h)
            return;
    if (sl.n >= 24)
        return;
    sl.hashes[sl.n++] = h;
    char buf[1024];
    int off = std::snprintf(buf, sizeof(buf), "probe: %s #%d %s stack=[", tag, sl.n, extra ? extra : "");
    for (int i = 0; i < rn && off < (int)sizeof(buf) - 32; ++i)
        off += std::snprintf(buf + off, sizeof(buf) - off, "%s+0x%llx", i ? "," : "", (unsigned long long)rvas[i]);
    std::snprintf(buf + off, sizeof(buf) - off, "]");
    if (g_trace)
        g_trace("%s", buf);
    sl.logged.fetch_add(1, std::memory_order_relaxed);
}

// sub_143d908a0 (CFieldSystem ChangeLookPartsFadeEvent handler): (this, event)
uint64_t DetourLookHandler(uint64_t a, uint64_t b)
{
    g_st_chg.calls.fetch_add(1, std::memory_order_relaxed);
    uint64_t c = g_st_chg.calls.load(std::memory_order_relaxed);
    if (c <= 4 || (c % 2048) == 0)
    {
        char ex[256];
        uint32_t d1 = SafeRead32(b + 0x10);
        uint32_t d2 = SafeRead32(b + 0x14);
        uint32_t d3 = SafeRead32(b + 0x18);
        uint32_t d4 = SafeRead32(b + 0x1c);
        uint32_t d5 = SafeRead32(b + 0x20);
        uint32_t d6 = SafeRead32(b + 0x24);
        std::snprintf(ex, sizeof(ex), "n=%llu comp=%u ev=[%08x,%08x,%08x,%08x,%08x,%08x]",
                      (unsigned long long)c, (unsigned)(d1 & 0xffff), d1, d2, d3, d4, d5, d6);
        CaptureStack(g_st_chg, "chg", ex);
    }
    return g_origLookHandler(a, b);
}

// sub_143d5ffc0 (CModelSystem ModelLODCrossFade handler): (this, event)
uint64_t DetourModelLod(uint64_t a, uint64_t b)
{
    g_st_modellod.calls.fetch_add(1, std::memory_order_relaxed);
    uint64_t c = g_st_modellod.calls.load(std::memory_order_relaxed);
    if (c <= 4 || (c % 2048) == 0)
    {
        char ex[256];
        uint32_t d1 = SafeRead32(b + 0x10);
        uint32_t d2 = SafeRead32(b + 0x14);
        uint32_t d3 = SafeRead32(b + 0x18);
        uint32_t d4 = SafeRead32(b + 0x1c);
        uint32_t d5 = SafeRead32(b + 0x20);
        uint32_t d6 = SafeRead32(b + 0x24);
        std::snprintf(ex, sizeof(ex), "n=%llu comp=%u ev=[%08x,%08x,%08x,%08x,%08x,%08x]",
                      (unsigned long long)c, (unsigned)(d1 & 0xffff), d1, d2, d3, d4, d5, d6);
        CaptureStack(g_st_modellod, "modellod", ex);
    }
    return g_origModelLod(a, b);
}

// sub_143d94730 (field look-change processing loop): (index/self, fieldObj, flag)
uint64_t DetourLookLoop(uint64_t a, uint64_t b, uint64_t c)
{
    uint8_t f67 = SafeRead8(b + 0x67);
    if (f67 && g_loop_logged.load(std::memory_order_relaxed) < 32)
    {
        int n = g_loop_logged.fetch_add(1, std::memory_order_relaxed);
        if (n < 32 && g_trace)
        {
            uint16_t comp = (uint16_t)SafeRead32(b + 0x32);
            uint32_t l4c = SafeRead32(b + 0x4c);
            uint32_t l50 = SafeRead32(b + 0x50);
            uint32_t st54 = SafeRead32(b + 0x54) & 0xff;
            uint32_t st55 = SafeRead32(b + 0x55) & 0xff;
            uint32_t f65 = SafeRead8(b + 0x65);
            uint32_t f66 = SafeRead8(b + 0x66);
            uint32_t f79 = SafeRead8(b + 0x79);
            uint32_t f6c = SafeRead32(b + 0x6c);
            g_trace("probe: lookloop #%d a=0x%llx obj=0x%llx comp=%u look4c=%u look50=%u st54=%u st55=%u f65=%u f66=%u f67=%u f6c=%u f79=%u flag=%llu",
                    n + 1, (unsigned long long)a, (unsigned long long)b, comp, l4c, l50, st54, st55, f65, f66, f67, f6c, f79,
                    (unsigned long long)c);
        }
        CaptureStack(g_st_loop, "lookloop", "pending");
    }
    return g_origLookLoop(a, b, c);
}

// sub_143d26780 (CLevelOfDetailSystem::PreUpdate): (this)
uint64_t DetourLodPre(uint64_t a)
{
    // Disarm the watchpoint while our own code / PreUpdate accesses component+0x40.
    if (g_watch_armed.load(std::memory_order_relaxed))
    {
        SetSelfWatchpoints(0, 0, 0, 0);
        g_watch_armed.store(0, std::memory_order_relaxed);
    }
    int n = g_pre_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1)
        LogOnceStack(2, "lodpre", a);
    if (n == 1 || (n % 4096) == 0)
    {
        if (g_trace)
            g_trace("probe: lodpre n=%d self=0x%llx", n, (unsigned long long)a);
    }

    // Snapshot the component vector (this+0x30 begin, this+0x38 end) and their LOD levels.
    // Engine component objects live for the lifetime of the system and the vector is iterated by
    // PreUpdate itself right after us, so plain reads are safe here (no VirtualQuery/IsBadReadPtr
    // in the per-component hot path: that made the game unplayable in run 36).
    int ncomp = 0;
    const uint64_t begin = *reinterpret_cast<const uint64_t*>(a + 0x30);
    const uint64_t end = *reinterpret_cast<const uint64_t*>(a + 0x38);
    if (begin && end > begin && ((end - begin) & 7) == 0 && (end - begin) <= 8 * 512)
    {
        ncomp = (int)((end - begin) >> 3);
        const uint64_t* vec = reinterpret_cast<const uint64_t*>(begin);
        for (int i = 0; i < ncomp; ++i)
            tl_lod_ptrs[i] = vec[i];
    }

    uint64_t ret = g_origLodPre(a);

    const int ovr = g_engine_lod_override.load(std::memory_order_relaxed);
    const float scale = g_engine_lod_scale.load(std::memory_order_relaxed);
    if (ncomp > 0)
    {
        uint32_t hist[5] = {};
        int nchg = 0;
        for (int i = 0; i < ncomp; ++i)
        {
            const uint64_t p = tl_lod_ptrs[i];
            if (!p || p <= 0x10000)
                continue;
            const uint32_t id = *reinterpret_cast<const uint32_t*>(p + 0x32) & 0xffffu;
            const uint32_t lv = *reinterpret_cast<const uint32_t*>(p + 0x40);
            if (lv != tl_lod_orig[i])
            {
                nchg++;
                const uint64_t tot = g_lodchg_total.fetch_add(1, std::memory_order_relaxed) + 1;
                if (tot <= 600 && g_trace)
                {
                    const int lg = g_lodchg_logs.fetch_add(1, std::memory_order_relaxed);
                    if (lg < 600)
                    {
                        float dist = -1.0f;
                        if (g_lodDistFn && id <= 0xfffe)
                        {
                            uint32_t one = 1;
                            uint16_t id16 = (uint16_t)id;
                            dist = g_lodDistFn(&one, &id16);
                        }
                        g_trace("probe: lodchg #%llu n=%d i=%d comp=%u ptr=%llx lvl=%u->%u dist=%.0f", (unsigned long long)tot, n,
                                i, id, (unsigned long long)p, tl_lod_orig[i], lv, dist);
                    }
                }
                tl_lod_orig[i] = lv;
            }
            int applied = -1;
            if (ovr >= 1 && ovr <= 4)
            {
                applied = ovr - 1;
            }
            else if (scale > 1.0001f && g_lodDistFn && id <= 0xfffe)
            {
                uint32_t one = 1;
                uint16_t id16 = (uint16_t)id;
                const float d = g_lodDistFn(&one, &id16);
                const uint32_t nl = (d < 500.0f * scale) ? 0u : (d < 1000.0f * scale) ? 1u : (d < 4500.0f * scale) ? 2u : 3u;
                if (nl < lv)
                    applied = (int)nl;
            }
            if (applied >= 0)
                *reinterpret_cast<uint32_t*>(p + 0x40) = (uint32_t)applied;
            const uint32_t cur = applied >= 0 ? (uint32_t)applied : lv;
            hist[cur < 4 ? cur : 4]++;
        }
        // First time any level change happens: dump the whole component table once (packed 6 per line).
        if (nchg > 0 && g_lodcomp_dumped.load(std::memory_order_relaxed) == 0 &&
            g_lodcomp_dumped.exchange(1, std::memory_order_relaxed) == 0 && g_trace)
        {
            g_trace("probe: lodtable n=%d comps=%d", n, ncomp);
            char line[1400];
            int off = 0;
            int in_line = 0;
            uint32_t one = 1;
            for (int i = 0; i < ncomp; ++i)
            {
                const uint64_t p = tl_lod_ptrs[i];
                if (!p || p <= 0x10000)
                    continue;
                const uint32_t lv = *reinterpret_cast<const uint32_t*>(p + 0x40);
                const uint32_t id = *reinterpret_cast<const uint32_t*>(p + 0x32) & 0xffffu;
                float dist = -1.0f;
                if (g_lodDistFn && id <= 0xfffe)
                {
                    uint16_t id16 = (uint16_t)id;
                    dist = g_lodDistFn(&one, &id16);
                }
                if (in_line == 0)
                    off = std::snprintf(line, sizeof(line), "probe: lodtab i=%d id=%u lvl=%u d=%.0f", i, id, lv, dist);
                else
                    off += std::snprintf(line + off, sizeof(line) - off, " | i=%d id=%u lvl=%u d=%.0f", i, id, lv, dist);
                if (++in_line >= 6)
                {
                    g_trace("%s", line);
                    in_line = 0;
                }
            }
            if (in_line)
                g_trace("%s", line);
        }
        const bool sumdue = (n <= 2) || (n <= 3000 && (n % 300) == 0) || (n % 4096) == 0;
        if (sumdue && g_trace && g_lodsum_logs.fetch_add(1, std::memory_order_relaxed) < 160)
        {
            g_trace("probe: lodsum n=%d comps=%d hist=[%u,%u,%u,%u,other=%u] chg=%d chgtotal=%llu ovr=%d", n, ncomp,
                    hist[0], hist[1], hist[2], hist[3], hist[4], nchg,
                    (unsigned long long)g_lodchg_total.load(std::memory_order_relaxed), ovr);
        }
    }
    // Re-arm the hardware watchpoint on the 4 LOD components nearest to the camera (re-evaluated every frame),
    // so components of nearby/visible field objects are actually watched as the player walks around.
    if (g_watch_enable.load(std::memory_order_relaxed) && g_watch_hits.load(std::memory_order_relaxed) < 8 && ncomp > 0)
    {
        float bd[4] = {1e30f, 1e30f, 1e30f, 1e30f};
        uint64_t ba[4] = {0, 0, 0, 0};
        uint32_t one = 1;
        for (int i = 0; i < ncomp; ++i)
        {
            const uint64_t p = tl_lod_ptrs[i];
            if (!p || p <= 0x10000)
                continue;
            float d = 1e30f;
            if (g_lodDistFn)
            {
                const uint32_t id = *reinterpret_cast<const uint32_t*>(p + 0x32) & 0xffffu;
                if (id <= 0xfffe)
                {
                    uint16_t id16 = (uint16_t)id;
                    d = g_lodDistFn(&one, &id16);
                }
            }
            for (int k = 0; k < 4; ++k)
            {
                if (d < bd[k])
                {
                    for (int j = 3; j > k; --j)
                    {
                        bd[j] = bd[j - 1];
                        ba[j] = ba[j - 1];
                    }
                    bd[k] = d;
                    ba[k] = p + 0x40;
                    break;
                }
            }
        }
        if (ba[0] != 0)
        {
            bool changed = false;
            for (int k = 0; k < 4; ++k)
            {
                if (ba[k] != g_watch_addrs[k])
                    changed = true;
            }
            if (changed)
            {
                for (int k = 0; k < 4; ++k)
                    g_watch_addrs[k] = ba[k];
                static std::atomic<int> s_armlog{0};
                if (g_trace && s_armlog.fetch_add(1, std::memory_order_relaxed) < 24)
                    g_trace("probe: watch arm a0=%llx a1=%llx a2=%llx a3=%llx d=[%.0f,%.0f,%.0f,%.0f]", (unsigned long long)ba[0],
                            (unsigned long long)ba[1], (unsigned long long)ba[2], (unsigned long long)ba[3], bd[0], bd[1],
                            bd[2], bd[3]);
            }
            SetSelfWatchpoints(g_watch_addrs[0], g_watch_addrs[1], g_watch_addrs[2], g_watch_addrs[3]);
            g_watch_armed.store(1, std::memory_order_relaxed);
        }
    }
    return ret;
}

// sub_143d862d0 (CFieldSystem::UpdateOnChangedVisibilitySet): (this)
uint64_t DetourVisSet(uint64_t a)
{
    int n = g_vis_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || (n % 1024) == 0)
    {
        char ex[128];
        std::snprintf(ex, sizeof(ex), "n=%d self=0x%llx", n, (unsigned long long)a);
        CaptureStack(g_st_vis, "visset", ex);
    }
    return g_origVisSet(a);
}

void LogOnceStack(int bit, const char* tag, uint64_t a)
{
    if (g_once_done & (1ULL << bit))
        return;
    std::lock_guard<std::mutex> lk(g_once_mu);
    if (g_once_done & (1ULL << bit))
        return;
    g_once_done |= (1ULL << bit);
    char ex[128];
    std::snprintf(ex, sizeof(ex), "self=0x%llx", (unsigned long long)a);
    void* frames[24] = {};
    USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    char buf[1024];
    int off = std::snprintf(buf, sizeof(buf), "probe: %s first %s stack=[", tag, ex);
    uint64_t end = g_base + 0x15720000ULL;
    bool first = true;
    for (int i = 0; i < (int)n && off < (int)sizeof(buf) - 32; ++i)
    {
        uint64_t v = reinterpret_cast<uint64_t>(frames[i]);
        if (v >= g_base && v < end)
        {
            off += std::snprintf(buf + off, sizeof(buf) - off, "%s+0x%llx", first ? "" : ",", (unsigned long long)(v - g_base));
            first = false;
        }
    }
    std::snprintf(buf + off, sizeof(buf) - off, "]");
    if (g_trace)
        g_trace("%s", buf);
}

uint64_t DetourUpdateCull(uint64_t a)
{
    int n = g_update_cull_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 1024) == 0)
    {
        LogOnceStack(3, "update_cull", a);
        if (g_trace && (n % 4096) == 0)
            g_trace("probe: update_cull n=%d", n);
    }
    return g_origUpdateCull(a);
}

uint64_t DetourCullWorker(uint64_t a)
{
    int n = g_cull_worker_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 4096) == 0)
    {
        LogOnceStack(4, "cull_worker", a);
        if (g_trace && (n % 8192) == 0)
            g_trace("probe: cull_worker n=%d", n);
    }
    return g_origCullWorker(a);
}

uint64_t DetourFieldPre(uint64_t a)
{
    int n = g_field_pre_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 4096) == 0)
    {
        LogOnceStack(5, "field_pre", a);
        if (g_trace && (n % 4096) == 0)
            g_trace("probe: field_pre n=%d", n);
    }
    return g_origFieldPre(a);
}

uint64_t DetourFieldUpdate(uint64_t a)
{
    int n = g_field_update_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 4096) == 0)
    {
        LogOnceStack(6, "field_update", a);
        if (g_trace && (n % 4096) == 0)
            g_trace("probe: field_update n=%d", n);
    }
    return g_origFieldUpdate(a);
}

// CGameHardwareDependentGraphicsConfig entry loader (0x1438cf3c0): (configElem, assetData, index)
uint64_t DetourGfxCfg(uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t ret = g_origGfxCfg(a, b, c);
    if (IsReadableRange(a, 0x78))
    {
        if (g_trace)
        {
            char buf[1400];
            int off = std::snprintf(buf, sizeof(buf), "probe: gfxcgia ptr=0x%llx idx=%llu raw=", (unsigned long long)a,
                                    (unsigned long long)c);
            for (int i = 8; i < 0x78 && off < (int)sizeof(buf) - 16; i += 4)
            {
                uint32_t v = *reinterpret_cast<const uint32_t*>(a + i);
                off += std::snprintf(buf + off, sizeof(buf) - off, " %x:%08x", i, v);
            }
            std::snprintf(buf + off, sizeof(buf) - off, " | f68=%.6g f6c=%.6g f70=%.6g f74=%.6g",
                          *reinterpret_cast<const float*>(a + 0x68), *reinterpret_cast<const float*>(a + 0x6c),
                          *reinterpret_cast<const float*>(a + 0x70), *reinterpret_cast<const float*>(a + 0x74));
            g_trace("%s", buf);
        }
        // RTWH fix: floor modelQualityID (+0x28) so field objects keep their proper LOD distance proxy behaviour
        // on every config row (hardware default row has 2, saved High preset row has 3; <=2 reproduces the bug).
        const int mq_floor = g_model_quality_floor.load(std::memory_order_relaxed);
        if (mq_floor > 0)
        {
            const int old_mq = *reinterpret_cast<const int*>(a + 0x28);
            if (old_mq < mq_floor)
            {
                *reinterpret_cast<int*>(a + 0x28) = mq_floor;
                if (g_trace)
                    g_trace("probe: cfgfix idx=%llu modelQualityID(+0x28) %d -> %d", (unsigned long long)c, old_mq, mq_floor);
            }
        }

        // Sweep overrides (int first, then floats); applied after the row is filled.
        bool any_override = false;
        for (int i = 0; i < RTWH_CFG_INT_COUNT; ++i)
        {
            const int enc = g_cfg_sweep_int[i].load(std::memory_order_relaxed);
            if (enc == 0)
                continue;
            const int v = enc - 1;
            const CfgIntDef& d = kCfgSweepIntDefs[i];
            if (d.is_byte)
            {
                const unsigned oldv = *reinterpret_cast<const uint8_t*>(a + d.offset);
                const unsigned newv = (unsigned)(v ? 1 : 0);
                *reinterpret_cast<uint8_t*>(a + d.offset) = (uint8_t)newv;
                if (g_trace && oldv != newv)
                    g_trace("probe: cfgsweep idx=%llu %s(+0x%x) %u -> %u", (unsigned long long)c, d.name, d.offset, oldv, newv);
            }
            else
            {
                const int oldv = *reinterpret_cast<const int*>(a + d.offset);
                *reinterpret_cast<int*>(a + d.offset) = v;
                if (g_trace && oldv != v)
                    g_trace("probe: cfgsweep idx=%llu %s(+0x%x) %d -> %d", (unsigned long long)c, d.name, d.offset, oldv, v);
            }
            any_override = true;
        }
        for (int i = 0; i < RTWH_CFG_FLOAT_COUNT; ++i)
        {
            const float v = g_cfg_sweep_float[i].load(std::memory_order_relaxed);
            if (!(v > 0.0f))
                continue;
            const CfgFloatDef& d = kCfgSweepFloatDefs[i];
            const float oldv = *reinterpret_cast<const float*>(a + d.offset);
            *reinterpret_cast<float*>(a + d.offset) = v;
            if (g_trace && oldv != v)
                g_trace("probe: cfgsweep idx=%llu %s(+0x%x) %.6g -> %.6g", (unsigned long long)c, d.name, d.offset, oldv, v);
            any_override = true;
        }
        if (g_trace)
        {
            g_trace("probe: cfgnamed idx=%llu preset=%d model=%d texfilter=%d shadow=%d refl=%d gi=%d cloud=%d particles=%d "
                    "density=%d hdr=%u dof=%u mblur=%u ao=%u upsc=%u reflprobe=%u rlr=%.6g shadowclip=%.6g "
                    "fieldclip=%.6g fieldlod=%.6g%s",
                    (unsigned long long)c,
                    *reinterpret_cast<const int*>(a + 0x24), *reinterpret_cast<const int*>(a + 0x28),
                    *reinterpret_cast<const int*>(a + 0x2c), *reinterpret_cast<const int*>(a + 0x30),
                    *reinterpret_cast<const int*>(a + 0x34), *reinterpret_cast<const int*>(a + 0x38),
                    *reinterpret_cast<const int*>(a + 0x3c), *reinterpret_cast<const int*>(a + 0x48),
                    *reinterpret_cast<const int*>(a + 0x4c), (unsigned)*reinterpret_cast<const uint8_t*>(a + 0x59),
                    (unsigned)*reinterpret_cast<const uint8_t*>(a + 0x5c), (unsigned)*reinterpret_cast<const uint8_t*>(a + 0x5a),
                    (unsigned)*reinterpret_cast<const uint8_t*>(a + 0x5b), (unsigned)*reinterpret_cast<const int*>(a + 0x60),
                    (unsigned)*reinterpret_cast<const uint8_t*>(a + 0x64),
                    *reinterpret_cast<const float*>(a + 0x68), *reinterpret_cast<const float*>(a + 0x6c),
                    *reinterpret_cast<const float*>(a + 0x70), *reinterpret_cast<const float*>(a + 0x74),
                    any_override ? " [override]" : "");
        }
    }
    return ret;
}

// CModelSystem::UpdateModelObject-ish vfunc4 (0x143d66f00): iterates CModelComponent vector at this+0x488d0..0x488d8.
uint64_t DetourModelV4(uint64_t a)
{
    const int n = g_modelv4_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t ret = g_origModelV4(a);
    if (g_trace && (n <= 3 || (n % 2048) == 0))
    {
        const uint64_t vb = *reinterpret_cast<const uint64_t*>(a + 0x488d0);
        const uint64_t ve = *reinterpret_cast<const uint64_t*>(a + 0x488d8);
        int cnt = (vb && ve > vb && ((ve - vb) & 7) == 0 && (ve - vb) <= 8 * 4096) ? (int)((ve - vb) >> 3) : -1;
        if (g_trace)
            g_trace("probe: modelv4 n=%d vec=0x%llx..0x%llx cnt=%d", n, (unsigned long long)vb, (unsigned long long)ve, cnt);
        if (cnt > 0)
        {
            int shown = 0;
            for (int i = 0; i < cnt && shown < 8; ++i)
            {
                const uint64_t p = *reinterpret_cast<const uint64_t*>(vb + (uint64_t)i * 8);
                if (!p || p <= 0x10000)
                    continue;
                const uint32_t id = *reinterpret_cast<const uint32_t*>(p + 0x32) & 0xffffu;
                const uint8_t f3f0 = *reinterpret_cast<const uint8_t*>(p + 0x3f0);
                const uint8_t f3f1 = *reinterpret_cast<const uint8_t*>(p + 0x3f1);
                const uint8_t f404 = *reinterpret_cast<const uint8_t*>(p + 0x404);
                const uint8_t f406 = *reinterpret_cast<const uint8_t*>(p + 0x406);
                const uint8_t f407 = *reinterpret_cast<const uint8_t*>(p + 0x407);
                const uint8_t f408 = *reinterpret_cast<const uint8_t*>(p + 0x408);
                const float f3cc = *reinterpret_cast<const float*>(p + 0x3cc);
                const float f40c = *reinterpret_cast<const float*>(p + 0x40c);
                const float f410 = *reinterpret_cast<const float*>(p + 0x410);
                const float f414 = *reinterpret_cast<const float*>(p + 0x414);
                const float f418 = *reinterpret_cast<const float*>(p + 0x418);
                const float f41c = *reinterpret_cast<const float*>(p + 0x41c);
                const uint32_t h368 = *reinterpret_cast<const uint32_t*>(p + 0x368);
                g_trace("probe: modelc i=%d id=%u h=%08x fl=%u,%u,%u,%u,%u,%u f=[%.3f %.3f %.3f %.3f %.3f %.3f]",
                        i, id, h368, (unsigned)f3f0, (unsigned)f3f1, (unsigned)f404, (unsigned)f406, (unsigned)f407,
                        (unsigned)f408, f3cc, f40c, f410, f414, f418, f41c);
                shown++;
            }
        }
    }
    return ret;
}

uint64_t DetourModelV3(uint64_t a, uint64_t b)
{
    const int n = g_modelv3_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_trace && (n == 1 || (n % 4096) == 0))
        g_trace("probe: modelv3 n=%d vec=0x%llx..0x%llx", n,
                (unsigned long long)*reinterpret_cast<const uint64_t*>(a + 0x488d0),
                (unsigned long long)*reinterpret_cast<const uint64_t*>(a + 0x488d8));
    return g_origModelV3(a, b);
}

bool IsReadableRange(uint64_t addr, size_t len)
{
    if (!addr)
        return false;
    uint64_t cur = addr;
    uint64_t end = addr + len;
    while (cur < end)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) != sizeof(mbi))
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        DWORD p = mbi.Protect & 0xff;
        if (p == PAGE_NOACCESS || p == PAGE_GUARD || (mbi.Protect & PAGE_GUARD))
            return false;
        if (p != PAGE_READONLY && p != PAGE_READWRITE && p != PAGE_WRITECOPY && p != PAGE_EXECUTE_READ &&
            p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            return false;
        uint64_t r_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (r_end <= cur)
            return false;
        cur = r_end;
    }
    return true;
}

bool InstallSlot(HookSlot& h)
{
    uint8_t* target = reinterpret_cast<uint8_t*>(g_base + h.rva);
    if (!IsReadableRange(reinterpret_cast<uint64_t>(target), sizeof(h.expect)))
    {
        if (g_trace)
            g_trace("probe: skip %s target 0x%llx not readable", h.name, (unsigned long long)(uint64_t)target);
        return false;
    }
    if (std::memcmp(target, h.expect, sizeof(h.expect)) != 0)
    {
        if (g_trace)
            g_trace("probe: skip %s rva=0x%x prologue mismatch got=%02x%02x%02x%02x want=%02x%02x%02x%02x",
                    h.name, h.rva, target[0], target[1], target[2], target[3], h.expect[0], h.expect[1], h.expect[2], h.expect[3]);
        return false;
    }
    LPVOID detour = nullptr;
    if (std::strcmp(h.name, "field_look") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourLookHandler);
    else if (std::strcmp(h.name, "model_lod") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourModelLod);
    else if (std::strcmp(h.name, "look_loop") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourLookLoop);
    else if (std::strcmp(h.name, "lod_pre") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourLodPre);
    else if (std::strcmp(h.name, "vis_set") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourVisSet);
    else if (std::strcmp(h.name, "update_cull") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourUpdateCull);
    else if (std::strcmp(h.name, "cull_worker") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourCullWorker);
    else if (std::strcmp(h.name, "field_pre") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourFieldPre);
    else if (std::strcmp(h.name, "field_update") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourFieldUpdate);
    else if (std::strcmp(h.name, "gfx_cfg") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourGfxCfg);
    else if (std::strcmp(h.name, "model_sys_v4") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourModelV4);
    else if (std::strcmp(h.name, "model_sys_v3") == 0)
        detour = reinterpret_cast<LPVOID>(&DetourModelV3);
    if (!detour)
        return false;
    MH_STATUS s = MH_CreateHook(target, detour, &h.trampoline);
    if (s != MH_OK)
    {
        if (g_trace)
            g_trace("probe: MH_CreateHook %s failed %d", h.name, (int)s);
        return false;
    }
    s = MH_EnableHook(target);
    if (s != MH_OK)
    {
        if (g_trace)
            g_trace("probe: MH_EnableHook %s failed %d", h.name, (int)s);
        MH_RemoveHook(target);
        return false;
    }
    h.target = target;
    h.installed = true;
    if (std::strcmp(h.name, "field_look") == 0)
        g_origLookHandler = reinterpret_cast<Fn2>(h.trampoline);
    else if (std::strcmp(h.name, "model_lod") == 0)
        g_origModelLod = reinterpret_cast<Fn2>(h.trampoline);
    else if (std::strcmp(h.name, "look_loop") == 0)
        g_origLookLoop = reinterpret_cast<Fn3>(h.trampoline);
    else if (std::strcmp(h.name, "lod_pre") == 0)
        g_origLodPre = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "vis_set") == 0)
        g_origVisSet = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "update_cull") == 0)
        g_origUpdateCull = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "cull_worker") == 0)
        g_origCullWorker = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "field_pre") == 0)
        g_origFieldPre = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "field_update") == 0)
        g_origFieldUpdate = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "gfx_cfg") == 0)
        g_origGfxCfg = reinterpret_cast<Fn3>(h.trampoline);
    else if (std::strcmp(h.name, "model_sys_v4") == 0)
        g_origModelV4 = reinterpret_cast<Fn1>(h.trampoline);
    else if (std::strcmp(h.name, "model_sys_v3") == 0)
        g_origModelV3 = reinterpret_cast<Fn2>(h.trampoline);
    return true;
}

} // namespace

void RtwhEngineProbeInit(RtwhEngineTraceFn trace, int enabled)
{
    g_trace = trace;
    static std::atomic<int> s_inited{0};
    if (s_inited.exchange(1, std::memory_order_acq_rel) != 0)
        return;
    g_main = GetModuleHandleW(nullptr);
    g_base = reinterpret_cast<uint64_t>(g_main);
    if (!g_main || g_base < 0x10000)
    {
        if (g_trace)
            g_trace("probe: no main module base=%llx", (unsigned long long)g_base);
        return;
    }
    if (enabled)
        g_probe_on.store(1, std::memory_order_relaxed);
    // gfx_cfg (modelQualityID floor fix) is always installed; the diagnostic probe hooks only when enabled.
    int okFix = 0, okProbe = 0, totalProbe = 0;
    for (HookSlot& h : g_hooks)
    {
        const bool isBase = (std::strcmp(h.name, "gfx_cfg") == 0);
        if (!isBase)
        {
            totalProbe++;
            if (!enabled)
                continue;
        }
        if (InstallSlot(h))
        {
            if (isBase)
                okFix++;
            else
                okProbe++;
        }
    }
    g_lodDistFn = reinterpret_cast<RtwhLodDistFn>(g_base + 0x3a59530ULL);
    if (g_trace)
        g_trace("probe: init base=0x%llx lodfix=%d/1 probe_hooks=%d/%d probe=%s", (unsigned long long)g_base, okFix, okProbe,
                totalProbe, enabled ? "on" : "off");
}

void RtwhEngineProbeSetLodOverride(int mode)
{
    if (mode < 0)
        mode = 0;
    if (mode > 4)
        mode = 4;
    g_engine_lod_override.store(mode, std::memory_order_relaxed);
}

void RtwhEngineProbeSetLodScale(float scale)
{
    if (!(scale >= 1.0f))
        scale = 0.0f;
    if (scale > 1000.0f)
        scale = 1000.0f;
    g_engine_lod_scale.store(scale, std::memory_order_relaxed);
}

void RtwhEngineProbeSetLodWatch(int enabled)
{
    g_watch_enable.store(enabled ? 1 : 0, std::memory_order_relaxed);
    if (enabled && !g_veh)
    {
        // First-chance VEH for our hardware watchpoint (EXCEPTION_SINGLE_STEP).
        g_veh = AddVectoredExceptionHandler(1, LodWatchVeh);
    }
}

void RtwhEngineProbeSetModelQualityFloor(int floor_value)
{
    if (floor_value < 0)
        floor_value = 0;
    if (floor_value > 3)
        floor_value = 3;
    g_model_quality_floor.store(floor_value, std::memory_order_relaxed);
}

void RtwhEngineProbeSetCfgSweepInt(int which, int value)
{
    if (which < 0 || which >= RTWH_CFG_INT_COUNT)
        return;
    const CfgIntDef& d = kCfgSweepIntDefs[which];
    if (value < 0)
    {
        g_cfg_sweep_int[which].store(0, std::memory_order_relaxed); // off
        return;
    }
    if (d.is_byte)
        value = value ? 1 : 0;
    else if (value > 31)
        value = 31;
    g_cfg_sweep_int[which].store(value + 1, std::memory_order_relaxed); // 0 = off
}

void RtwhEngineProbeSetCfgSweepFloat(int which, float value)
{
    if (which < 0 || which >= RTWH_CFG_FLOAT_COUNT)
        return;
    if (!(value > 0.0f))
        value = 0.0f;
    if (value > 1000.0f)
        value = 1000.0f;
    g_cfg_sweep_float[which].store(value, std::memory_order_relaxed);
}

void RtwhEngineProbeLogDraw(uint64_t vs, uint64_t ps, uint32_t idx, uint64_t vb_va, uint64_t ib_va)
{
    if (!g_probe_on.load(std::memory_order_relaxed) || !g_trace)
        return;
    CaptureDrawStack(ps, idx, vb_va, ib_va);
    // Correlate tiny proxy / detailed draws of the target LOD families with LOD events (~8 lines/sec).
    if (TargetDrawPsSlot(ps) < 0)
        return;
    uint64_t now = GetTickCount64();
    uint64_t last = g_last_draw_ms.load(std::memory_order_relaxed);
    if (last && now - last < 125)
        return;
    if (g_draw_logs.load(std::memory_order_relaxed) >= 800)
        return;
    if (!g_last_draw_ms.compare_exchange_strong(last, now))
        return;
    g_draw_logs.fetch_add(1, std::memory_order_relaxed);
    g_trace("probe: draw vs=%016llx ps=%016llx idx=%u vb=%llx ib=%llx", (unsigned long long)vs, (unsigned long long)ps,
            idx, (unsigned long long)vb_va, (unsigned long long)ib_va);
}
