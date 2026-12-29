// RTWH M1: D3D12 observation hook layer (no ReShade).
//
// Design:
//   - DXGI proxy wrappers lazily call RtwhHooksEnsureInitialized().
//   - MinHook hooks d3d12.dll!D3D12CreateDevice before the game can create its device.
//   - When the game's ID3D12Device is returned, temporary D3D12 objects are created
//     once to obtain the shared D3D12Core implementation addresses for a handful of
//     device/queue/command-list methods. Those implementations are inline-hooked.
//   - The hooks only observe and write a compact trace:
//       %LOCALAPPDATA%\RTWH\logs\m1_trace.log
//     They do not modify command streams, resources, or the game.
//
// This is an observation/profiling layer for M1 (pass detection + validation), plus an
// optional end-of-list command injection probe (RTWH_INJECT=1, default on; RTWH_INJECT=0
// disables it) that proves we can append our own commands to the game's command lists.
// RT passes come later.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include "MinHook.h"
#include "rtwh_d3d12_hooks.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Generated at build time from inject_probe_cs.hlsl (DXIL cs_6_6):
//   static const unsigned char kInjectProbeCs[];
//   static const size_t kInjectProbeCsSize;
#include "inject_probe_cs_blob.inl"
// Generated at build time from profiles/kgtl + tools/assets (derived knowledge tables):
#include "kgtl_knowledge.inl"
#include "rtwh_meshopt.h"
#include "rtwh_wmesh.h"
#include "rtwh_lod.h"
#include "rtwh_lod_cb.h"
#include "rtwh_engine.h"

namespace {

// ---------------------------------------------------------------------------
// Embedded KGTL knowledge lookups (roles, render-node types)
// ---------------------------------------------------------------------------

const char* KgGfxRoleName(uint64_t vs, uint64_t ps)
{
    for (const KgGfxPairRole& e : kKgGfxPairRoles)
    {
        if (e.vs == vs && e.ps == ps)
            return kKgRoleNames[e.role];
    }
    if (ps)
    {
        for (const KgHashRole& e : kKgGfxPsRoles)
            if (e.hash == ps)
                return kKgRoleNames[e.role];
        for (const KgHashRole& e : kKgPsRoles)
            if (e.hash == ps)
                return kKgRoleNames[e.role];
    }
    return nullptr;
}

const char* KgCsRoleName(uint64_t cs)
{
    for (const KgHashRole& e : kKgCsRoles)
        if (e.hash == cs)
            return kKgRoleNames[e.role];
    return nullptr;
}

const char* KgRenderNodeTypeName(uint32_t typeHash)
{
    for (const KgRenderNodeType& e : kKgRenderNodeTypes)
        if (e.hash == typeHash)
            return e.name;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Small trace logger
// ---------------------------------------------------------------------------

std::mutex g_log_mutex;
HANDLE g_log_file = INVALID_HANDLE_VALUE;
LARGE_INTEGER g_qpc_freq = {};
LARGE_INTEGER g_qpc_start = {};
std::once_flag g_qpc_once;

double ElapsedSeconds()
{
    std::call_once(g_qpc_once, [] {
        QueryPerformanceFrequency(&g_qpc_freq);
        QueryPerformanceCounter(&g_qpc_start);
    });
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    if (g_qpc_freq.QuadPart <= 0)
        return 0.0;
    return double(now.QuadPart - g_qpc_start.QuadPart) / double(g_qpc_freq.QuadPart);
}

bool EnsureTraceFile()
{
    if (g_log_file != INVALID_HANDLE_VALUE)
        return true;

    wchar_t base[MAX_PATH * 2] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, (DWORD)std::size(base)) == 0)
        return false;

    wchar_t dir[MAX_PATH * 2] = {};
    swprintf_s(dir, L"%s\\RTWH", base);
    CreateDirectoryW(dir, nullptr);

    wchar_t logDir[MAX_PATH * 2] = {};
    swprintf_s(logDir, L"%s\\logs", dir);
    CreateDirectoryW(logDir, nullptr);

    wchar_t path[MAX_PATH * 2] = {};
    swprintf_s(path, L"%s\\m1_trace.log", logDir);

    g_log_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return g_log_file != INVALID_HANDLE_VALUE;
}

void Trace(const char* fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (!EnsureTraceFile())
        return;

    char body[32768];
    va_list args;
    va_start(args, fmt);
    vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);

    char line[33024];
    int n = snprintf(line, sizeof(line), "[+%8.3fs] %s\r\n", ElapsedSeconds(), body);
    if (n <= 0)
        return;
    if (n > (int)sizeof(line))
        n = (int)sizeof(line);
    DWORD written = 0;
    WriteFile(g_log_file, line, (DWORD)n, &written, nullptr);
}

void AppendFormat(std::string& out, const char* fmt, ...)
{
    char buf[768];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    out += buf;
}

// ---------------------------------------------------------------------------
// Hook state
// ---------------------------------------------------------------------------

using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_CreateCommandQueue = HRESULT(WINAPI*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using PFN_CreateRootSignature = HRESULT(WINAPI*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using PFN_CreateConstantBufferView = void(WINAPI*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescriptorsSimple = void(WINAPI*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CopyDescriptors = void(WINAPI*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_D3D12CreateRootSignatureDeserializer = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
using PFN_CreateGraphicsPipelineState = HRESULT(WINAPI*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_CreateComputePipelineState = HRESULT(WINAPI*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_CreatePipelineState = HRESULT(WINAPI*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using PFN_ExecuteCommandLists = void(WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_Reset = HRESULT(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_DrawInstanced = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PFN_DrawIndexedInstanced = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PFN_Dispatch = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_ExecuteIndirect = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using PFN_SetPipelineState = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PFN_OMSetRenderTargets = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_ClearRenderTargetView = void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT, const D3D12_RECT*);
using PFN_ClearDepthStencilView = void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using PFN_SetComputeRootSignature = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PFN_SetGraphicsRootSignature = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PFN_Close = HRESULT(WINAPI*)(ID3D12GraphicsCommandList*);
using PFN_ClearState = void(WINAPI*)(ID3D12GraphicsCommandList*);
using PFN_CreateCommittedResource = HRESULT(WINAPI*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                    const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_CreatePlacedResource = HRESULT(WINAPI*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                                 D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_IASetVertexBuffers = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using PFN_IASetIndexBuffer = void(WINAPI*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
using PFN_CopyBufferRegion = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
using PFN_CopyResource = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
using PFN_SetDescriptorHeaps = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using PFN_SetGraphicsRootDescriptorTable = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using PFN_SetGraphicsRoot32BitConstant = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PFN_SetGraphicsRoot32BitConstants = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
using PFN_SetGraphicsRootConstantBufferView = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_SetGraphicsRootShaderResourceView = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_SetGraphicsRootUnorderedAccessView = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using PFN_IASetPrimitiveTopology = void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY);
using PFN_RSSetViewports = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using PFN_RSSetScissorRects = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);

PFN_D3D12CreateDevice g_origCreateDevice = nullptr;
PFN_CreateCommandQueue g_origCreateCommandQueue = nullptr;
PFN_CreateRootSignature g_origCreateRootSignature = nullptr;
PFN_CreateConstantBufferView g_origCreateConstantBufferView = nullptr;
PFN_CopyDescriptorsSimple g_origCopyDescriptorsSimple = nullptr;
PFN_CopyDescriptors g_origCopyDescriptors = nullptr;
PFN_CreateGraphicsPipelineState g_origCreateGraphicsPipelineState = nullptr;
PFN_CreateComputePipelineState g_origCreateComputePipelineState = nullptr;
PFN_CreatePipelineState g_origCreatePipelineState = nullptr;
PFN_ExecuteCommandLists g_origExecuteCommandLists = nullptr;
PFN_Reset g_origReset = nullptr;
PFN_DrawInstanced g_origDrawInstanced = nullptr;
PFN_DrawIndexedInstanced g_origDrawIndexedInstanced = nullptr;
PFN_Dispatch g_origDispatch = nullptr;
PFN_ExecuteIndirect g_origExecuteIndirect = nullptr;
PFN_SetPipelineState g_origSetPipelineState = nullptr;
PFN_OMSetRenderTargets g_origOMSetRenderTargets = nullptr;
PFN_ClearRenderTargetView g_origClearRenderTargetView = nullptr;
PFN_ClearDepthStencilView g_origClearDepthStencilView = nullptr;
PFN_SetComputeRootSignature g_origSetComputeRootSignature = nullptr;
PFN_SetGraphicsRootSignature g_origSetGraphicsRootSignature = nullptr;
PFN_Close g_origClose = nullptr;
PFN_ClearState g_origClearState = nullptr;
PFN_CreateCommittedResource g_origCreateCommittedResource = nullptr;
PFN_CreatePlacedResource g_origCreatePlacedResource = nullptr;
PFN_IASetVertexBuffers g_origIASetVertexBuffers = nullptr;
PFN_IASetIndexBuffer g_origIASetIndexBuffer = nullptr;
PFN_CopyBufferRegion g_origCopyBufferRegion = nullptr;
PFN_CopyResource g_origCopyResource = nullptr;
PFN_SetDescriptorHeaps g_origSetDescriptorHeaps = nullptr;
PFN_SetGraphicsRootDescriptorTable g_origSetGraphicsRootDescriptorTable = nullptr;
PFN_SetGraphicsRoot32BitConstant g_origSetGraphicsRoot32BitConstant = nullptr;
PFN_SetGraphicsRoot32BitConstants g_origSetGraphicsRoot32BitConstants = nullptr;
PFN_SetGraphicsRootConstantBufferView g_origSetGraphicsRootConstantBufferView = nullptr;
PFN_SetGraphicsRootShaderResourceView g_origSetGraphicsRootShaderResourceView = nullptr;
PFN_SetGraphicsRootUnorderedAccessView g_origSetGraphicsRootUnorderedAccessView = nullptr;
PFN_IASetPrimitiveTopology g_origIASetPrimitiveTopology = nullptr;
PFN_RSSetViewports g_origRSSetViewports = nullptr;
PFN_RSSetScissorRects g_origRSSetScissorRects = nullptr;

// M1.6 diagnostics + M2 wmesh capture toggles (config/env).
bool g_diag_enabled = false;
bool g_wmesh_enabled = false;
int g_lod_mode_value = 0; // M2.7: 0 off, 1 dry-run (learn/log), 2 active hold/replay
int g_lod_generic_value = 0; // M2.7: 1 = enable experimental generic family auto-discovery/replay (default off)
int g_lod_discover_value = 0; // M2.7: 1 = log swap events (lod: disc) for offline family identification
int g_lod_stacks_value = 0;   // M2.7: 1 = log unique engine return-address stacks of opaque draws (lod: stack)
int g_lod_matdisc_value = 0;  // M2.7: 1 = log proxy/detailed exit pairs matched by VS-CB world matrix (lod: matdisc)
int g_lod_place_value = 0;    // M2.7: 1 = log placement-group LOD downgrade transitions (lod: place)
int g_lod_auto_value = 0;     // M2.7: 1 = automatic placement-keyed family learning + hold/replay
int g_engine_probe_value = 0; // engine-hook probe (read-only) in rtwh_engine.cpp
int g_engine_lod_override_value = 0; // 0 read-only, 1..4 force CLevelOfDetailComponent LOD level (mode-1)
float g_engine_lod_scale_value = 0.0f; // >1: scale distance-LOD thresholds (500/1000/4500 game units)
int g_engine_lod_watch_value = 0; // 1 = hardware r/w watchpoint on LOD component +0x40 (find consumer)
int g_model_quality_floor_value = 3; // RTWH fix: floor CGameHardwareDependentGraphicsConfig.modelQualityID (+0x28) at load (0 = off)
// Config sweep overrides (run 46/47): -1 int / 0 float = leave field unchanged.
struct CfgSweepValues
{
    int preset_id = -1;              // +0x24 configPresetID
    int model_quality_id = -1;       // +0x28 modelQualityID
    int texture_filtering_id = -1;   // +0x2c textureFilteringID
    int shadow_quality_id = -1;      // +0x30 shadowQualityID
    int reflection_quality_id = -1;  // +0x34 reflectionQualityID
    int gi_id = -1;                  // +0x38 globalIlluminationID
    int cloud_quality_id = -1;       // +0x3c cloudQualityID
    int particle_visible_id = -1;    // +0x48 particleVisibleNumType
    int procedural_density_id = -1;  // +0x4c proceduralDensityID
    int enable_hdr = -1;             // +0x59 enableHDR
    int enable_dof = -1;             // +0x5c enableDOF
    int enable_motion_blur = -1;     // +0x5a enableMotionBlur
    int enable_ao = -1;              // +0x5b enableAmbientOcclusion
    float rlr_sample_scale = 0.0f;   // +0x68 RLRSampleScale
    float shadow_clip_scale = 0.0f;  // +0x6c shadowClipDistScale
    float field_clip_scale = 0.0f;   // +0x70 fieldObjectClipDistScale
    float field_lod_scale = 0.0f;    // +0x74 fieldObjectLODDistScale
};
CfgSweepValues g_cfg_sweep;
uint32_t g_wmesh_max_captures = 16;
uint32_t g_wmesh_max_vb_bytes = 4u << 20;
uint32_t g_wmesh_mirror_mb = 192;      // CPU mirror budget of engine upload copies (MiB, 0 disables)
bool g_wmesh_gpu_readback = false;     // experimental: records barriers/copies into engine command lists

// In-list injection probe resources (created once on first device).
ID3D12RootSignature* g_injectRootSig = nullptr;
ID3D12PipelineState* g_injectPso = nullptr;
ID3D12Resource* g_injectBuffer = nullptr;
ID3D12Resource* g_injectReadback = nullptr;
ID3D12Fence* g_injectFence = nullptr;
HANDLE g_injectEvent = nullptr;
std::mutex g_inject_mutex;
bool g_inject_ready = false;
bool g_inject_verify_pending = false;   // readback copy enqueued, waiting for a queue Signal
bool g_inject_verify_signaled = false;
bool g_inject_verify_done = false;
void* g_inject_pending_list = nullptr;  // command list carrying the appended probe
UINT64 g_inject_fence_value = 0;
constexpr uint32_t kInjectMarker = 0x52545748u; // "RTWH"
bool g_inject_enabled = false; // opt-in only (inject=1 / RTWH_INJECT=1)
bool g_inject_any_draw = false;      // RTWH_INJECT_ANY=1 (harness/test)
std::atomic<int64_t> g_inject_remaining = 0; // opt-in: set by inject_limit or default 3 when inject enabled

// M2.7 stack diagnostics: unique engine (main module) return-address stacks of opaque draws.
std::mutex g_stack_mu;
uint64_t g_stack_hashes[160] = {};
int g_stack_unique = 0;
uint64_t g_stack_sampled = 0;
constexpr uint64_t kStackSampleLimit = 60000;

void LodTraceStack(const rtwh::LodDrawInfo& li)
{
    if (!g_lod_stacks_value || g_stack_sampled >= kStackSampleLimit)
        return;
    g_stack_sampled++;
    void* frames[20] = {};
    USHORT n = RtlCaptureStackBackTrace(1, 20, frames, nullptr);
    HMODULE hm = GetModuleHandleW(nullptr);
    uint64_t base = reinterpret_cast<uint64_t>(hm);
    uint64_t rvas[12] = {};
    int rn = 0;
    // frames[0] = return address inside Hook_DrawIndexedInstanced; frames[1..] = engine callers.
    for (int i = 1; i < (int)n && rn < 12; ++i)
    {
        uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
        if (a >= base && a < base + 0x20000000ULL)
            rvas[rn++] = a - base;
    }
    if (rn == 0)
        return;
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < rn; ++i)
    {
        h ^= rvas[i];
        h *= 1099511628211ULL;
    }
    std::lock_guard<std::mutex> lk(g_stack_mu);
    for (int i = 0; i < g_stack_unique; ++i)
        if (g_stack_hashes[i] == h)
            return;
    if (g_stack_unique >= (int)(sizeof(g_stack_hashes) / sizeof(g_stack_hashes[0])))
        return;
    g_stack_hashes[g_stack_unique++] = h;
    char line[1024];
    int off = std::snprintf(line, sizeof(line), "lod: stack #%d draw=%016llx/%016llx idx=%u str=%u vb=%llx ib=%llx frames=[",
                            g_stack_unique, (unsigned long long)li.vs, (unsigned long long)li.ps, li.idx, li.stride,
                            (unsigned long long)li.vb_va, (unsigned long long)li.ib_va);
    for (int i = 0; i < rn && off < (int)sizeof(line) - 40; ++i)
        off += std::snprintf(line + off, sizeof(line) - off, "%s+0x%llx", i ? "," : "",
                             (unsigned long long)rvas[i]);
    std::snprintf(line + off, sizeof(line) - off, "]");
    Trace("%s", line);
}

std::atomic<bool> g_init_started = false;
std::atomic<bool> g_init_done = false;
std::atomic<bool> g_object_hooks_installed = false;
std::mutex g_init_mutex;
std::mutex g_object_init_mutex;

const char* MhStatusName(MH_STATUS s)
{
    switch (s)
    {
    case MH_OK: return "MH_OK";
    case MH_ERROR_ALREADY_INITIALIZED: return "MH_ERROR_ALREADY_INITIALIZED";
    case MH_ERROR_NOT_INITIALIZED: return "MH_ERROR_NOT_INITIALIZED";
    case MH_ERROR_ALREADY_CREATED: return "MH_ERROR_ALREADY_CREATED";
    case MH_ERROR_NOT_CREATED: return "MH_ERROR_NOT_CREATED";
    case MH_ERROR_ENABLED: return "MH_ERROR_ENABLED";
    case MH_ERROR_DISABLED: return "MH_ERROR_DISABLED";
    case MH_ERROR_NOT_EXECUTABLE: return "MH_ERROR_NOT_EXECUTABLE";
    case MH_ERROR_UNSUPPORTED_FUNCTION: return "MH_ERROR_UNSUPPORTED_FUNCTION";
    case MH_ERROR_MEMORY_ALLOC: return "MH_ERROR_MEMORY_ALLOC";
    case MH_ERROR_MEMORY_PROTECT: return "MH_ERROR_MEMORY_PROTECT";
    case MH_ERROR_MODULE_NOT_FOUND: return "MH_ERROR_MODULE_NOT_FOUND";
    case MH_ERROR_FUNCTION_NOT_FOUND: return "MH_ERROR_FUNCTION_NOT_FOUND";
    default: return "MH_ERROR_OTHER";
    }
}

bool InstallOne(void* target, void* detour, void** original, const char* name)
{
    if (!target)
    {
        Trace("install %s: FAILED (null target)", name);
        return false;
    }
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s != MH_OK)
    {
        Trace("install %s: CreateHook FAILED %s (%d) target=%p", name, MhStatusName(s), (int)s, target);
        return false;
    }
    s = MH_EnableHook(target);
    if (s != MH_OK)
    {
        Trace("install %s: EnableHook FAILED %s (%d) target=%p", name, MhStatusName(s), (int)s, target);
        return false;
    }
    Trace("install %s: OK target=%p", name, target);
    return true;
}

// ---------------------------------------------------------------------------
// PSO / command-list observation state
// ---------------------------------------------------------------------------

enum class PsoKind : uint8_t { Unknown = 0, Graphics = 1, Compute = 2, Stream = 3 };

struct PsoInfo
{
    PsoKind kind = PsoKind::Unknown;
    uint64_t vs_hash = 0, ps_hash = 0, cs_hash = 0, ds_hash = 0, hs_hash = 0, gs_hash = 0;
    uint32_t vs_len = 0, ps_len = 0, cs_len = 0;
    uint64_t stream_hash = 0;
    uint32_t stream_size = 0;
    // Input layout position element (for wmesh geometry analysis).
    uint32_t pos_offset = 0;
    uint32_t pos_format = 0;
    uint8_t has_pos = 0;
    uint8_t input_slots_mask = 0xFF; // input-layout VB stream bits (0xFF = unknown/non-classic PSO)
    uint8_t stage_mask = 0xFF;       // 1=VS,2=HS,4=DS,8=GS,16=PS (0xFF = unknown)
};

struct PsoUse
{
    uint64_t draws = 0;
    uint64_t dispatches = 0;
    uint64_t indirects = 0;
    uint64_t primitives = 0; // draws: instance * (index/3 or vertex); indirects: max command count
};

struct CmdState
{
    static constexpr UINT kMaxTrackedVb = 8;
    void* current_pso = nullptr;
    void* compute_root_sig = nullptr;
    void* graphics_root_sig = nullptr;
    uint32_t rtv_count = 0;
    bool has_dsv = false;
    uint64_t clears = 0;
    bool inject_seen = false;
    uint64_t inject_trigger_vs = 0;
    uint64_t inject_trigger_ps = 0;
    D3D12_VERTEX_BUFFER_VIEW vb_views[kMaxTrackedVb] = {};
    D3D12_INDEX_BUFFER_VIEW ib_view = {};
    bool has_ib = false;
    rtwh::LodState lod; // M2.7 full graphics state tracked for LOD hold/replay
    std::unordered_map<void*, PsoUse> uses;
};

// ---------------------------------------------------------------------------
// M1.6 diagnostics: per-frame draw-stream signatures (LOD swap / blink hunting)
// ---------------------------------------------------------------------------

struct DiagKey
{
    // Identity of a geometry signature. Instance count is deliberately NOT part of the key:
    // instanced batches (foliage/water) change instanceCount every frame as instances are culled;
    // treating that as exit+enter would flood the log with noise.
    uint64_t vs = 0, ps = 0, ib_va = 0, vb_va = 0;
    uint32_t idx_count = 0, idx_format = 0, vb_stride = 0, start_index = 0;
    int32_t base_vertex = 0;
    bool operator==(const DiagKey& o) const
    {
        return vs == o.vs && ps == o.ps && ib_va == o.ib_va && vb_va == o.vb_va &&
               idx_count == o.idx_count && idx_format == o.idx_format && vb_stride == o.vb_stride &&
               start_index == o.start_index && base_vertex == o.base_vertex;
    }
};

struct DiagKeyHash
{
    size_t operator()(const DiagKey& k) const
    {
        uint64_t h = k.vs * 0x9E3779B97F4A7C15ULL;
        auto mix = [&h](uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2); };
        mix(k.ps); mix(k.ib_va); mix(k.vb_va);
        mix((uint64_t(k.idx_count) << 32) | k.idx_format);
        mix((uint64_t(uint32_t(k.base_vertex)) << 32) | k.vb_stride);
        mix(k.start_index);
        return size_t(h ^ (h >> 32));
    }
};

struct DiagSlot
{
    uint32_t count = 0;
    uint32_t inst = 0;
    uint32_t s_inst = 0;
};

extern std::atomic<bool> g_triggered; // defined below

bool g_diag_test_mode = false; // harness/test: flush one diag frame per ExecuteCommandLists, accept unknown roles
bool g_wmesh_accept_any = false; // harness/test: capture draws even without a known role
// Frame delimiter PSO: half_gbuffer_occlusion_prep (fullscreen prep, exactly 1 draw per frame in live runs 6/7/8).
uint64_t g_diag_delim_vs = 0x935187b4e52e7c88ULL;
uint64_t g_diag_delim_ps = 0xc2e9f2d77eb0b4e2ULL;
uint32_t g_diag_max_frames = 1800;
uint32_t g_diag_max_events = 32;      // geometry category cap per frame (presence changes first)
uint32_t g_diag_shadow_events = 8;    // shadow category cap per frame
uint32_t g_diag_water_events = 4;     // water category cap per frame (after VB ping-pong suppression)

std::mutex g_diag_mutex;
std::unordered_map<DiagKey, DiagSlot, DiagKeyHash> g_diag_cur, g_diag_prev;
uint64_t g_diag_frame = 0;
uint64_t g_diag_frame_draws = 0;
uint64_t g_diag_total_draws = 0;
uint32_t g_diag_frames_logged = 0;
bool g_diag_have_prev = false;
bool g_diag_delim_seen = false;
bool g_diag_limit_logged = false;
bool g_diag_delim_logged = false;

// Post/2D passes are noise for LOD/cull diagnostics; keep scene geometry + lighting passes.
bool DiagRoleWanted(const char* role)
{
    if (!role)
        return false;
    if (std::strcmp(role, "-") == 0)
        return g_diag_test_mode;
    static const char* const kSkip[] = {
        "bloom", "post_lit_composite", "post_r32f", "post_scene_color",
        "fullscreen_b8_depth_unknown", "volfog_scene_composite", "volumetric_fog_composite",
    };
    for (const char* s : kSkip)
    {
        if (std::strcmp(role, s) == 0)
            return false;
    }
    return true;
}

bool DiagRoleIsShadow(const char* role)
{
    return role && std::strstr(role, "shadow") != nullptr;
}

bool DiagRoleIsWater(const char* role)
{
    return role && std::strcmp(role, "water_gbuffer") == 0;
}

void DiagRecord(const DiagKey& k, uint32_t inst_count, uint32_t start_instance)
{
    if (!g_diag_enabled || !g_triggered.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    DiagSlot& s = g_diag_cur[k];
    s.count += 1;
    s.inst = inst_count;
    s.s_inst = start_instance;
    g_diag_frame_draws += 1;
    g_diag_total_draws += 1;
}

void DiagFlushFrame()
{
    if (!g_diag_enabled)
        return;
    struct Ev { DiagKey k; const char* role; uint32_t prev; uint32_t now; uint32_t inst; uint32_t s_inst; };
    std::vector<Ev> geom, shadow, water;
    uint64_t draws = 0, frame = 0;
    size_t distinct = 0;
    const bool trig = g_triggered.load(std::memory_order_acquire);
    bool log_now = false;
    uint32_t logged_count = 0;
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        if (!g_diag_have_prev && g_diag_cur.empty())
            return;
        g_diag_frame++;
        frame = g_diag_frame;
        draws = g_diag_frame_draws;
        distinct = g_diag_cur.size();
        log_now = trig && g_diag_frames_logged < g_diag_max_frames;
        if (log_now)
        {
            auto push_ev = [&](const DiagKey& k, const char* role, uint32_t p, uint32_t n, uint32_t inst, uint32_t s_inst) {
                if (!DiagRoleWanted(role))
                    return;
                Ev e{k, role, p, n, inst, s_inst};
                if (DiagRoleIsWater(role))
                    water.push_back(e);
                else if (DiagRoleIsShadow(role))
                    shadow.push_back(e);
                else
                    geom.push_back(e);
            };
            for (const auto& kv : g_diag_cur)
            {
                auto it = g_diag_prev.find(kv.first);
                uint32_t p = (it == g_diag_prev.end()) ? 0 : it->second.count;
                if (p != kv.second.count)
                {
                    const char* role = KgGfxRoleName(kv.first.vs, kv.first.ps);
                    if (!role && g_diag_test_mode)
                        role = "-";
                    push_ev(kv.first, role, p, kv.second.count, kv.second.inst, kv.second.s_inst);
                }
            }
            for (const auto& kv : g_diag_prev)
            {
                if (g_diag_cur.find(kv.first) == g_diag_cur.end())
                {
                    const char* role = KgGfxRoleName(kv.first.vs, kv.first.ps);
                    if (!role && g_diag_test_mode)
                        role = "-";
                    push_ev(kv.first, role, kv.second.count, 0, kv.second.inst, kv.second.s_inst);
                }
            }
        }
        g_diag_prev.swap(g_diag_cur);
        g_diag_cur.clear();
        g_diag_frame_draws = 0;
        g_diag_have_prev = true;
        if (log_now)
            logged_count = ++g_diag_frames_logged;
    }
    if (!trig)
        return;
    if (!log_now)
    {
        bool need_log = false;
        {
            std::lock_guard<std::mutex> lock(g_diag_mutex);
            if (!g_diag_limit_logged && g_diag_frames_logged >= g_diag_max_frames)
            {
                g_diag_limit_logged = true;
                need_log = true;
            }
        }
        if (need_log)
            Trace("diag: frame budget exhausted frames=%u diag_max_frames=%u (further frames skipped)",
                  g_diag_frames_logged, g_diag_max_frames);
        return;
    }
    if (!g_diag_delim_seen && !g_diag_test_mode)
    {
        bool need_warn = false;
        uint64_t total = 0;
        {
            std::lock_guard<std::mutex> lock(g_diag_mutex);
            total = g_diag_total_draws;
            if (!g_diag_delim_logged && total > 20000)
            {
                g_diag_delim_logged = true;
                need_warn = true;
            }
        }
        if (need_warn)
            Trace("diag: warning no frame-delimiter PSO seen after %llu draws; diag frames=%u",
                  (unsigned long long)total, logged_count);
    }

    // Same-frame VB/IB ring-buffer rotation: the same draw signature except the VB VA (or IB VA) swaps
    // to the other ring slot/buffer in the same frame (water simulation double-buffering, the opaque
    // dynamic-VB ring e2df64d5/ec32a43a, shadow VB rings). Suppress these exit<->enter swap pairs.
    auto suppress_rotation = [](std::vector<Ev>& evs) {
        if (evs.empty())
            return;
        std::vector<char> drop(evs.size(), 0);
        for (size_t i = 0; i < evs.size(); ++i)
        {
            if (drop[i] || evs[i].prev == 0 || evs[i].now != 0)
                continue;
            for (size_t j = 0; j < evs.size(); ++j)
            {
                if (i == j || drop[j] || evs[j].now == 0 || evs[j].prev != 0)
                    continue;
                const DiagKey& a = evs[i].k;
                const DiagKey& b = evs[j].k;
                if (a.vs == b.vs && a.ps == b.ps && a.idx_count == b.idx_count && a.idx_format == b.idx_format &&
                    a.vb_stride == b.vb_stride && a.base_vertex == b.base_vertex && a.start_index == b.start_index &&
                    ((a.ib_va == b.ib_va && a.vb_va != b.vb_va) || (a.vb_va == b.vb_va && a.ib_va != b.ib_va)))
                {
                    drop[i] = 1;
                    drop[j] = 1;
                    break;
                }
            }
        }
        std::vector<Ev> kept;
        kept.reserve(evs.size());
        for (size_t i = 0; i < evs.size(); ++i)
            if (!drop[i])
                kept.push_back(evs[i]);
        evs.swap(kept);
    };
    suppress_rotation(geom);
    suppress_rotation(shadow);
    suppress_rotation(water);

    auto abs_delta = [](const Ev& e) { return e.now > e.prev ? e.now - e.prev : e.prev - e.now; };
    auto is_presence = [](const Ev& e) { return e.prev == 0 || e.now == 0; };
    // Geometry category: presence changes (enter/exit, e.g. a single object vanishing) are listed first,
    // then count changes by magnitude. Shadow/water categories sort by magnitude.
    std::sort(geom.begin(), geom.end(), [&](const Ev& a, const Ev& b) {
        bool pa = is_presence(a), pb = is_presence(b);
        if (pa != pb)
            return pa;
        uint32_t da = abs_delta(a), db = abs_delta(b);
        if (da != db)
            return da > db;
        return a.now > b.now;
    });
    std::sort(shadow.begin(), shadow.end(), [&](const Ev& a, const Ev& b) {
        uint32_t da = abs_delta(a), db = abs_delta(b);
        if (da != db)
            return da > db;
        return a.now > b.now;
    });
    std::sort(water.begin(), water.end(), [&](const Ev& a, const Ev& b) {
        uint32_t da = abs_delta(a), db = abs_delta(b);
        if (da != db)
            return da > db;
        return a.now > b.now;
    });
    const size_t cap_g = g_diag_max_events ? g_diag_max_events : 32;
    const size_t cap_s = g_diag_shadow_events;
    const size_t cap_w = g_diag_water_events;
    size_t sg = geom.size() < cap_g ? geom.size() : cap_g;
    size_t ss = shadow.size() < cap_s ? shadow.size() : cap_s;
    size_t sw = water.size() < cap_w ? water.size() : cap_w;
    size_t total_ev = geom.size() + shadow.size() + water.size();
    size_t shown = sg + ss + sw;
    Trace("diag frame=%llu draws=%llu distinct=%zu events=%zu shown=%zu geom=%zu/%zu shadow=%zu/%zu water=%zu/%zu",
          (unsigned long long)frame, (unsigned long long)draws, distinct, total_ev, shown,
          sg, geom.size(), ss, shadow.size(), sw, water.size());
    auto emit = [&](const Ev& e) {
        const char* op = e.prev == 0 ? "enter" : (e.now == 0 ? "exit" : "change");
        Trace("diag ev f=%llu op=%s role=%s vs=%016llx ps=%016llx ib=%llx vb=%llx idx=%u fmt=%u stride=%u base=%d start=%u inst=%u sInst=%u prev=%u now=%u",
              (unsigned long long)frame, op, e.role ? e.role : "-",
              (unsigned long long)e.k.vs, (unsigned long long)e.k.ps,
              (unsigned long long)e.k.ib_va, (unsigned long long)e.k.vb_va,
              e.k.idx_count, e.k.idx_format, e.k.vb_stride, e.k.base_vertex,
              e.k.start_index, e.inst, e.s_inst, e.prev, e.now);
    };
    for (size_t i = 0; i < sg; ++i)
        emit(geom[i]);
    for (size_t i = 0; i < ss; ++i)
        emit(shadow[i]);
    for (size_t i = 0; i < sw; ++i)
        emit(water[i]);
}

std::mutex g_state_mutex;
std::unordered_map<void*, PsoInfo> g_psos;
std::unordered_map<void*, CmdState> g_lists;
std::atomic<uint64_t> g_exec_counter = 0;
std::atomic<int64_t> g_exec_logs_remaining = 0; // opt-in via exec_log_limit

// Scene-gameplay logging trigger. Menus/loading can generate a very large
// number of small rendered submissions; we keep a small pre-roll in memory and
// only start writing the trace once a known scene shader (or a heavy command
// list) is executed. Set RTWH_TRACE_TRIGGER=0 to log from process start.
bool g_trigger_enabled = true;
std::atomic<bool> g_triggered = false;
std::deque<std::string> g_exec_preroll;
constexpr size_t kExecPrerollMax = 512;

constexpr uint64_t kSceneTriggerVsHashes[] = {
    0x18d9c2473f8e8273ULL, // GBuffer VS {de4b493a}
    0x6e77527a5090af61ULL, // GBuffer VS {da54d571}
    0x1d172b1a746d7703ULL, // GBuffer VS {ccda026f}
    0x9a7114f84f793546ULL, // GBuffer VS {772d35ad}
};
constexpr uint64_t kSceneTriggerPsHashes[] = {
    0xc0581eaf4f2ca1b0ULL, // clustered lighting PS {31aa1742}
    0xa78acf1100de5580ULL, // clustered lighting PS {94711101}
    0xf0dc21a63db92e1eULL, // live-run lighting candidate (len 42616)
};
constexpr size_t kHeavyListUseTrigger = 24;
size_t g_heavy_list_use_trigger = kHeavyListUseTrigger; // env override RTWH_TRACE_HEAVY_USES
// When non-empty (config `trace_trigger_only=<hashes>` or env RTWH_TRACE_TRIGGER_ONLY),
// only a PSO use whose VS/PS/DS/HS/GS/CS hash is in this list triggers the trace. The
// generic scene triggers and the heavy-list trigger are ignored in that mode.
std::vector<uint64_t> g_trigger_only_hashes;
constexpr unsigned kMaxPsoUsesLogged = 256; // run-7 heavy lists reached 241 distinct PSO uses

uint64_t Fnv1a64(const void* data, size_t len)
{
    if (!data || len == 0)
        return 0;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL; // offset basis (FNV-1a 64)
    for (size_t i = 0; i < len; ++i)
    {
        h ^= uint64_t(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

// ---------------------------------------------------------------------------
// Optional diagnostic shader dump (D3DDisassemble -> %LOCALAPPDATA%\RTWH\shaders)
// Used to identify live-only shader variants (e.g. lighting candidates).
// Disable with RTWH_DUMP_SHADERS=0.
// ---------------------------------------------------------------------------

using PFN_D3DDisassemble = HRESULT(WINAPI*)(const void*, SIZE_T, UINT, LPCSTR, ID3DBlob**, ID3DBlob**);

std::once_flag g_disasm_once;
PFN_D3DDisassemble g_d3ddisassemble = nullptr;
std::mutex g_dump_mutex;
std::unordered_set<uint64_t> g_dumped_shaders;
bool g_dump_shaders = false; // opt-in via dump_shaders=1 / RTWH_DUMP_SHADERS=1
constexpr size_t kMaxShaderDumps = 1500;

void MaybeDumpShader(uint64_t hash, const void* data, size_t len, const char* stage)
{
    if (!g_dump_shaders || hash == 0 || !data || len == 0)
        return;
    {
        std::lock_guard<std::mutex> lock(g_dump_mutex);
        if (g_dumped_shaders.count(hash))
            return;
        if (g_dumped_shaders.size() >= kMaxShaderDumps)
            return;
        g_dumped_shaders.insert(hash);
    }

    std::call_once(g_disasm_once, [] {
        HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
        if (comp)
            g_d3ddisassemble = reinterpret_cast<PFN_D3DDisassemble>(GetProcAddress(comp, "D3DDisassemble"));
    });
    if (!g_d3ddisassemble)
        return;

    ID3DBlob* text = nullptr;
    HRESULT hr = g_d3ddisassemble(data, len, 0, nullptr, &text, nullptr);
    if (FAILED(hr) || !text)
        return;

    wchar_t base[MAX_PATH * 2] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, (DWORD)std::size(base)) == 0)
    {
        text->Release();
        return;
    }
    wchar_t dir[MAX_PATH * 2] = {};
    swprintf_s(dir, L"%s\\RTWH\\shaders", base);
    CreateDirectoryW(dir, nullptr);
    wchar_t path[MAX_PATH * 2 + 64] = {};
    swprintf_s(path, L"%s\\%016llx_%hs.txt", dir, (unsigned long long)hash, stage);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(f, text->GetBufferPointer(), (DWORD)text->GetBufferSize(), &written, nullptr);
        CloseHandle(f);
    }
    text->Release();
}

PsoInfo MakeGraphicsPsoInfo(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d)
{
    PsoInfo info;
    info.kind = PsoKind::Graphics;
    if (!d)
        return info;
    info.vs_hash = Fnv1a64(d->VS.pShaderBytecode, d->VS.BytecodeLength);
    info.vs_len = static_cast<uint32_t>(d->VS.BytecodeLength);
    info.ps_hash = Fnv1a64(d->PS.pShaderBytecode, d->PS.BytecodeLength);
    info.ps_len = static_cast<uint32_t>(d->PS.BytecodeLength);
    info.ds_hash = Fnv1a64(d->DS.pShaderBytecode, d->DS.BytecodeLength);
    info.hs_hash = Fnv1a64(d->HS.pShaderBytecode, d->HS.BytecodeLength);
    info.gs_hash = Fnv1a64(d->GS.pShaderBytecode, d->GS.BytecodeLength);
    uint8_t slotmask = 0;
    if (d->InputLayout.pInputElementDescs && d->InputLayout.NumElements > 0)
    {
        for (UINT i = 0; i < d->InputLayout.NumElements; ++i)
        {
            const D3D12_INPUT_ELEMENT_DESC& e = d->InputLayout.pInputElementDescs[i];
            if (e.InputSlot < 8)
                slotmask |= static_cast<uint8_t>(1u << e.InputSlot);
            if (e.SemanticName && e.SemanticIndex == 0 && _stricmp(e.SemanticName, "POSITION") == 0)
            {
                info.pos_offset = e.AlignedByteOffset;
                info.pos_format = static_cast<uint32_t>(e.Format);
                info.has_pos = (e.AlignedByteOffset != D3D12_APPEND_ALIGNED_ELEMENT) ? 1 : 0;
            }
        }
    }
    info.input_slots_mask = slotmask;
    uint8_t smask = 0;
    if (info.vs_len)
        smask |= 1;
    if (info.hs_hash)
        smask |= 2;
    if (info.ds_hash)
        smask |= 4;
    if (info.gs_hash)
        smask |= 8;
    if (info.ps_len)
        smask |= 16;
    info.stage_mask = smask;
    return info;
}

PsoInfo MakeComputePsoInfo(const D3D12_COMPUTE_PIPELINE_STATE_DESC* d)
{
    PsoInfo info;
    info.kind = PsoKind::Compute;
    if (!d)
        return info;
    info.cs_hash = Fnv1a64(d->CS.pShaderBytecode, d->CS.BytecodeLength);
    info.cs_len = static_cast<uint32_t>(d->CS.BytecodeLength);
    return info;
}

void StorePso(void* pso, const PsoInfo& info)
{
    if (!pso)
        return;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_psos[pso] = info;
}

void TracePso(void* pso, const PsoInfo& info, const char* how)
{
    switch (info.kind)
    {
    case PsoKind::Graphics:
    {
        const char* role = KgGfxRoleName(info.vs_hash, info.ps_hash);
        if (role)
            Trace("pso ptr=%p how=%s kind=gfx vs=%016llx len=%u ps=%016llx len=%u ds=%016llx hs=%016llx gs=%016llx role=%s",
                  pso, how, (unsigned long long)info.vs_hash, info.vs_len,
                  (unsigned long long)info.ps_hash, info.ps_len,
                  (unsigned long long)info.ds_hash, (unsigned long long)info.hs_hash, (unsigned long long)info.gs_hash, role);
        else
            Trace("pso ptr=%p how=%s kind=gfx vs=%016llx len=%u ps=%016llx len=%u ds=%016llx hs=%016llx gs=%016llx",
                  pso, how, (unsigned long long)info.vs_hash, info.vs_len,
                  (unsigned long long)info.ps_hash, info.ps_len,
                  (unsigned long long)info.ds_hash, (unsigned long long)info.hs_hash, (unsigned long long)info.gs_hash);
        break;
    }
    case PsoKind::Compute:
    {
        const char* role = KgCsRoleName(info.cs_hash);
        if (role)
            Trace("pso ptr=%p how=%s kind=cs cs=%016llx len=%u role=%s", pso, how,
                  (unsigned long long)info.cs_hash, info.cs_len, role);
        else
            Trace("pso ptr=%p how=%s kind=cs cs=%016llx len=%u", pso, how,
                  (unsigned long long)info.cs_hash, info.cs_len);
        break;
    }
    case PsoKind::Stream:
        Trace("pso ptr=%p how=%s kind=stream stream_hash=%016llx size=%u",
              pso, how, (unsigned long long)info.stream_hash, info.stream_size);
        break;
    default:
        Trace("pso ptr=%p how=%s kind=unknown", pso, how);
        break;
    }
}

CmdState& StateForLocked(void* list)
{
    return g_lists[list];
}

void RecordDrawUse(void* list, uint64_t primitives)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(list);
    if (!s.current_pso)
        return;
    PsoUse& u = s.uses[s.current_pso];
    u.draws += 1;
    u.primitives += primitives;
}

void RecordDispatchUse(void* list)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(list);
    if (!s.current_pso)
        return;
    s.uses[s.current_pso].dispatches += 1;
}

void RecordIndirectUse(void* list, uint64_t maxCommands)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(list);
    if (!s.current_pso)
        return;
    PsoUse& u = s.uses[s.current_pso];
    u.indirects += 1;
    u.primitives += maxCommands;
}

// ---------------------------------------------------------------------------
// In-list injection probe
// ---------------------------------------------------------------------------

bool CreateInjectionResources(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(g_inject_mutex);
    if (g_inject_ready)
        return true;
    if (!g_inject_enabled || !device)
        return false;

    D3D12_ROOT_PARAMETER param = {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.Descriptor.ShaderRegister = 0;
    param.Descriptor.RegisterSpace = 0;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 1;
    rsDesc.pParameters = &param;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* sig = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr) || !sig)
    {
        Trace("inject: D3D12SerializeRootSignature failed hr=0x%08X", (unsigned)hr);
        if (sig) sig->Release();
        if (err) err->Release();
        return false;
    }
    hr = device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_injectRootSig));
    sig->Release();
    if (err) err->Release();
    if (FAILED(hr) || !g_injectRootSig)
    {
        Trace("inject: CreateRootSignature failed hr=0x%08X", (unsigned)hr);
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc = {};
    csDesc.pRootSignature = g_injectRootSig;
    csDesc.CS.pShaderBytecode = kInjectProbeCs;
    csDesc.CS.BytecodeLength = kInjectProbeCsSize;
    hr = device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&g_injectPso));
    if (FAILED(hr) || !g_injectPso)
    {
        Trace("inject: CreateComputePipelineState failed hr=0x%08X", (unsigned)hr);
        return false;
    }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 64;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_injectBuffer));
    if (FAILED(hr) || !g_injectBuffer)
    {
        Trace("inject: CreateCommittedResource(UAV) failed hr=0x%08X", (unsigned)hr);
        return false;
    }

    D3D12_HEAP_PROPERTIES rhp = {};
    rhp.Type = D3D12_HEAP_TYPE_READBACK;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = device->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rd,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_injectReadback));
    if (FAILED(hr) || !g_injectReadback)
    {
        Trace("inject: CreateCommittedResource(readback) failed hr=0x%08X", (unsigned)hr);
        return false;
    }
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_injectFence));
    if (FAILED(hr) || !g_injectFence)
    {
        Trace("inject: CreateFence failed hr=0x%08X", (unsigned)hr);
        return false;
    }
    g_injectEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    g_inject_ready = true;
    Trace("inject: resources ready cs_blob=%zu bytes root=%p pso=%p buffer=%p remaining=%lld any=%d",
          kInjectProbeCsSize, g_injectRootSig, g_injectPso, g_injectBuffer,
          (long long)g_inject_remaining.load(), g_inject_any_draw ? 1 : 0);
    return true;
}

// Called from the draw hooks while the engine records: only marks the command list as a
// candidate. The actual probe dispatch is appended in Hook_Close, after all engine draws
// are recorded, so no root arguments or PSO bindings the engine still needs are touched.
void MaybeInjectProbe(ID3D12GraphicsCommandList* cmd, void* listKey)
{
    (void)cmd;
    if (!g_inject_ready || !g_inject_enabled || !g_origSetPipelineState || !g_origDispatch)
        return;
    if (g_inject_remaining.load(std::memory_order_relaxed) <= 0)
        return;

    void* currentPso = nullptr;
    PsoInfo info = {};
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_lists.find(listKey);
        if (it == g_lists.end())
            return;
        if (it->second.inject_seen)
            return;
        currentPso = it->second.current_pso;
        if (!currentPso)
            return;
        auto pit = g_psos.find(currentPso);
        if (pit != g_psos.end())
            info = pit->second;
    }
    if (info.kind != PsoKind::Graphics)
        return;

    // Default trigger: first fullscreen draw of the half-res GBuffer/occlusion prep pass
    // (VS f8624fbf + PS 802507d7), which runs once per frame after the scene/GBuffer work.
    bool target = g_inject_any_draw ||
                  (info.vs_hash == 0x935187b4e52e7c88ULL && info.ps_hash == 0xc2e9f2d77eb0b4e2ULL);
    if (!target)
        return;

    std::lock_guard<std::mutex> lock(g_state_mutex);
    auto it = g_lists.find(listKey);
    if (it == g_lists.end() || it->second.inject_seen)
        return;
    it->second.inject_seen = true;
    it->second.inject_trigger_vs = info.vs_hash;
    it->second.inject_trigger_ps = info.ps_hash;
}

// Runs inside Hook_Close before the original Close: unbind render targets, append the
// probe compute dispatch at the tail of the list, then let the engine close it. No state
// has to be restored because Close ends recording; Reset recreates list state for reuse.
void MaybeInjectProbeAtClose(ID3D12GraphicsCommandList* cmd)
{
    if (!g_inject_ready || !g_inject_enabled || !g_origClose || !g_origOMSetRenderTargets ||
        !g_origSetPipelineState || !g_origDispatch)
        return;
    if (g_inject_remaining.load(std::memory_order_relaxed) <= 0)
        return;

    void* listKey = static_cast<void*>(cmd);
    bool armed = false;
    bool lastPsoIsCompute = false;
    uint64_t trigVs = 0;
    uint64_t trigPs = 0;
    size_t uses = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        auto it = g_lists.find(listKey);
        if (it != g_lists.end() && it->second.inject_seen)
        {
            armed = true;
            trigVs = it->second.inject_trigger_vs;
            trigPs = it->second.inject_trigger_ps;
            uses = it->second.uses.size();
            if (it->second.current_pso)
            {
                auto pit = g_psos.find(it->second.current_pso);
                lastPsoIsCompute = pit != g_psos.end() && pit->second.kind == PsoKind::Compute;
            }
        }
    }
    if (!armed)
        return;

    int64_t before = g_inject_remaining.fetch_sub(1, std::memory_order_acq_rel);
    if (before <= 0)
        return;
    int64_t left = before - 1;
    {
        std::lock_guard<std::mutex> lock(g_inject_mutex);
        g_inject_pending_list = listKey;
    }

    // Switching from a graphics PSO to a compute PSO requires no bound RTV/DSV. If the list
    // already ends with a compute PSO, its render targets are expected to be unbound already,
    // and OMSetRenderTargets is not allowed while a compute PSO is active.
    if (!lastPsoIsCompute)
        g_origOMSetRenderTargets(cmd, 0, nullptr, FALSE, nullptr);
    g_origSetPipelineState(cmd, g_injectPso);
    cmd->SetComputeRootSignature(g_injectRootSig);
    cmd->SetComputeRootUnorderedAccessView(0, g_injectBuffer->GetGPUVirtualAddress());
    g_origDispatch(cmd, 1, 1, 1);

    // Queue a GPU->readback copy so the marker can be verified after execution.
    {
        std::lock_guard<std::mutex> lock(g_inject_mutex);
        D3D12_RESOURCE_BARRIER uavBar = {};
        uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBar.UAV.pResource = g_injectBuffer;
        cmd->ResourceBarrier(1, &uavBar);
        D3D12_RESOURCE_BARRIER bar = {};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Transition.pResource = g_injectBuffer;
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1, &bar);
        cmd->CopyBufferRegion(g_injectReadback, 0, g_injectBuffer, 0, 8);
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cmd->ResourceBarrier(1, &bar);
        g_inject_verify_pending = true;
        g_inject_verify_signaled = false;
        g_inject_verify_done = false;
    }

    Trace("inject: probe CS appended at Close list=%p trigger_vs=%016llx trigger_ps=%016llx list_pso_uses=%zu last_pso_compute=%d budget_left=%lld",
          listKey, (unsigned long long)trigVs, (unsigned long long)trigPs, uses,
          lastPsoIsCompute ? 1 : 0, (long long)left);
}

// Called after ExecuteCommandLists succeeds: signal a fence for any pending probe readback and
// poll non-blockingly on later submits until the marker is observed. The fence is signalled on
// the queue call that actually submits the injected list; earlier submits of other lists (the
// engine records several frames ahead) must not trigger a premature readback.
void PollInjectionVerify(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists)
{
    if (!g_inject_ready || g_inject_verify_done)
        return;
    bool verified = false;
    bool signalNow = false;
    UINT64 value = 0;
    {
        std::lock_guard<std::mutex> lock(g_inject_mutex);
        if (!g_inject_verify_pending || g_inject_verify_done || !g_inject_pending_list)
            return;
        if (!g_inject_verify_signaled)
        {
            bool submitsPending = false;
            for (UINT i = 0; i < numLists; ++i)
            {
                if (static_cast<void*>(lists[i]) == g_inject_pending_list)
                {
                    submitsPending = true;
                    break;
                }
            }
            if (!submitsPending)
                return;
            g_inject_fence_value += 1;
            value = g_inject_fence_value;
            g_inject_verify_signaled = true;
            signalNow = true;
        }
        else
        {
            value = g_inject_fence_value;
        }
    }
    if (signalNow)
    {
        HRESULT shr = queue->Signal(g_injectFence, value);
        if (FAILED(shr))
        {
            Trace("inject: queue Signal failed hr=0x%08X", (unsigned)shr);
            return;
        }
        // Give the tiny probe list a short chance to finish right away; if the GPU is
        // busy, later ExecuteCommandLists calls poll GetCompletedValue instead.
        if (g_injectEvent)
        {
            g_injectFence->SetEventOnCompletion(value, g_injectEvent);
            WaitForSingleObject(g_injectEvent, 200);
        }
    }
    if (g_injectFence->GetCompletedValue() < value)
        return;

    std::lock_guard<std::mutex> lock(g_inject_mutex);
    if (g_inject_verify_done)
        return;
    uint32_t marker = 0;
    D3D12_RANGE readRange = {0, sizeof(marker)};
    void* p = nullptr;
    if (SUCCEEDED(g_injectReadback->Map(0, &readRange, &p)) && p)
    {
        std::memcpy(&marker, p, sizeof(marker));
        D3D12_RANGE written = {0, 0};
        g_injectReadback->Unmap(0, &written);
    }
    verified = (marker == kInjectMarker);
    g_inject_verify_done = true;
    g_inject_verify_pending = false;
    g_inject_pending_list = nullptr;
    Trace("inject: GPU readback marker=0x%08X verified=%s fence=%llu",
          marker, verified ? "true" : "false", (unsigned long long)value);
}

// ---------------------------------------------------------------------------
// Method hooks
// ---------------------------------------------------------------------------

HRESULT WINAPI Hook_CreateCommandQueue(ID3D12Device* This, const D3D12_COMMAND_QUEUE_DESC* pDesc, REFIID riid, void** ppCommandQueue)
{
    HRESULT hr = g_origCreateCommandQueue(This, pDesc, riid, ppCommandQueue);
    if (SUCCEEDED(hr) && pDesc)
        Trace("queue created ptr=%p type=%d priority=%d", ppCommandQueue ? *ppCommandQueue : nullptr, (int)pDesc->Type, pDesc->Priority);
    return hr;
}

HRESULT WINAPI Hook_CreateRootSignature(ID3D12Device* This, UINT nodeMask, const void* pBlobWithRootSignature,
                                        SIZE_T blobLengthInBytes, REFIID riid, void** ppvRootSignature)
{
    HRESULT hr = g_origCreateRootSignature(This, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);
    if (SUCCEEDED(hr) && ppvRootSignature && *ppvRootSignature && pBlobWithRootSignature && blobLengthInBytes)
    {
        static PFN_D3D12CreateRootSignatureDeserializer fnDeser = nullptr;
        static bool tried = false;
        if (!tried)
        {
            tried = true;
            HMODULE m = GetModuleHandleW(L"d3d12.dll");
            if (m)
                fnDeser = reinterpret_cast<PFN_D3D12CreateRootSignatureDeserializer>(
                    reinterpret_cast<void*>(GetProcAddress(m, "D3D12CreateRootSignatureDeserializer")));
        }
        static std::atomic<int> s_rs_ok{0};
        static std::atomic<int> s_rs_fail{0};
        if (fnDeser)
        {
            ID3D12RootSignatureDeserializer* deser = nullptr;
            if (SUCCEEDED(fnDeser(pBlobWithRootSignature, blobLengthInBytes, IID_PPV_ARGS(&deser))) && deser)
            {
                const D3D12_ROOT_SIGNATURE_DESC* d = deser->GetRootSignatureDesc();
                if (d)
                {
                    rtwh::LodCbTrackRootSignature(static_cast<ID3D12RootSignature*>(*ppvRootSignature),
                                                  d->NumParameters, d->pParameters);
                    if (s_rs_ok.fetch_add(1) < 3)
                        Trace("rootsig: tracked rs=%p params=%u", *ppvRootSignature, d->NumParameters);
                }
                else if (s_rs_fail.fetch_add(1) < 3)
                {
                    Trace("rootsig: deserializer returned null desc rs=%p", *ppvRootSignature);
                }
                deser->Release();
            }
            else if (s_rs_fail.fetch_add(1) < 3)
            {
                Trace("rootsig: D3D12CreateRootSignatureDeserializer failed len=%zu", blobLengthInBytes);
            }
        }
        else if (s_rs_fail.fetch_add(1) < 3)
        {
            Trace("rootsig: D3D12CreateRootSignatureDeserializer unavailable");
        }
    }
    return hr;
}

void WINAPI Hook_CreateConstantBufferView(ID3D12Device* This, const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc,
                                          D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    g_origCreateConstantBufferView(This, pDesc, DestDescriptor);
    if (g_lod_mode_value != 0)
        rtwh::LodCbNoteCbv(DestDescriptor, pDesc);
}

void WINAPI Hook_CopyDescriptorsSimple(ID3D12Device* This, UINT NumDescriptors, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
                                       D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart, D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType)
{
    g_origCopyDescriptorsSimple(This, NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType);
    if (g_lod_mode_value != 0)
        rtwh::LodCbNoteCopyDescriptorsSimple(NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType);
}

void WINAPI Hook_CopyDescriptors(ID3D12Device* This, UINT NumDestDescriptorRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
                                 const UINT* pDestDescriptorRangeSizes, UINT NumSrcDescriptorRanges,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts, const UINT* pSrcDescriptorRangeSizes,
                                 D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType)
{
    g_origCopyDescriptors(This, NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes, NumSrcDescriptorRanges,
                          pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, DescriptorHeapsType);
    if (g_lod_mode_value != 0)
        rtwh::LodCbNoteCopyDescriptors(NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes,
                                       NumSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes,
                                       DescriptorHeapsType);
}

HRESULT WINAPI Hook_CreateGraphicsPipelineState(ID3D12Device* This, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState)
{
    PsoInfo info = MakeGraphicsPsoInfo(pDesc);
    HRESULT hr = g_origCreateGraphicsPipelineState(This, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && ppPipelineState && *ppPipelineState)
    {
        void* pso = *ppPipelineState;
        StorePso(pso, info);
        if (pDesc)
        {
            MaybeDumpShader(info.vs_hash, pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength, "vs");
            MaybeDumpShader(info.ps_hash, pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength, "ps");
            MaybeDumpShader(info.ds_hash, pDesc->DS.pShaderBytecode, pDesc->DS.BytecodeLength, "ds");
            MaybeDumpShader(info.hs_hash, pDesc->HS.pShaderBytecode, pDesc->HS.BytecodeLength, "hs");
            MaybeDumpShader(info.gs_hash, pDesc->GS.pShaderBytecode, pDesc->GS.BytecodeLength, "gs");
        }
        TracePso(pso, info, "CreateGraphicsPipelineState");
    }
    return hr;
}

HRESULT WINAPI Hook_CreateComputePipelineState(ID3D12Device* This, const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState)
{
    PsoInfo info = MakeComputePsoInfo(pDesc);
    HRESULT hr = g_origCreateComputePipelineState(This, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && ppPipelineState && *ppPipelineState)
    {
        void* pso = *ppPipelineState;
        StorePso(pso, info);
        if (pDesc)
            MaybeDumpShader(info.cs_hash, pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength, "cs");
        TracePso(pso, info, "CreateComputePipelineState");
    }
    return hr;
}

HRESULT WINAPI Hook_CreatePipelineState(ID3D12Device2* This, const D3D12_PIPELINE_STATE_STREAM_DESC* pDesc, REFIID riid, void** ppPipelineState)
{
    PsoInfo info;
    info.kind = PsoKind::Stream;
    if (pDesc)
    {
        info.stream_size = static_cast<uint32_t>(pDesc->SizeInBytes);
        info.stream_hash = Fnv1a64(pDesc->pPipelineStateSubobjectStream, pDesc->SizeInBytes);
    }
    HRESULT hr = g_origCreatePipelineState(This, pDesc, riid, ppPipelineState);
    if (SUCCEEDED(hr) && ppPipelineState && *ppPipelineState)
    {
        void* pso = *ppPipelineState;
        StorePso(pso, info);
        TracePso(pso, info, "CreatePipelineState");
    }
    return hr;
}

HRESULT WINAPI Hook_CreateCommittedResource(ID3D12Device* This, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                            D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                            D3D12_RESOURCE_STATES InitialResourceState, const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                            REFIID riidResource, void** ppvResource)
{
    HRESULT hr = g_origCreateCommittedResource(This, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
                                               pOptimizedClearValue, riidResource, ppvResource);
    if (SUCCEEDED(hr) && ppvResource && *ppvResource && pDesc)
    {
        D3D12_HEAP_TYPE ht = pHeapProperties ? pHeapProperties->Type : D3D12_HEAP_TYPE_DEFAULT;
        rtwh::Wmesh().OnResource(*ppvResource, pDesc, ht);
        if (g_lod_mode_value != 0)
            rtwh::LodCbTrackResource(static_cast<ID3D12Resource*>(*ppvResource));
    }
    return hr;
}

HRESULT WINAPI Hook_CreatePlacedResource(ID3D12Device* This, ID3D12Heap* pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC* pDesc,
                                         D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                         REFIID riid, void** ppvResource)
{
    HRESULT hr = g_origCreatePlacedResource(This, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    if (SUCCEEDED(hr) && ppvResource && *ppvResource && pDesc)
    {
        rtwh::Wmesh().OnResource(*ppvResource, pDesc, D3D12_HEAP_TYPE_DEFAULT);
        if (g_lod_mode_value != 0)
            rtwh::LodCbTrackResource(static_cast<ID3D12Resource*>(*ppvResource));
    }
    return hr;
}

bool IsSceneTriggerVs(uint64_t h)
{
    for (uint64_t t : kSceneTriggerVsHashes)
        if (h == t)
            return true;
    return false;
}

bool IsSceneTriggerPs(uint64_t h)
{
    for (uint64_t t : kSceneTriggerPsHashes)
        if (h == t)
            return true;
    return false;
}

bool IsTriggerOnlyHash(uint64_t h)
{
    for (uint64_t t : g_trigger_only_hashes)
        if (h == t)
            return true;
    return false;
}

void EmitExecLine(std::string line, bool trigger, uint64_t trigVs, uint64_t trigPs, size_t heavyUses)
{
    if (g_trigger_enabled && !g_triggered.load(std::memory_order_acquire))
    {
        if (!trigger)
        {
            std::lock_guard<std::mutex> lock(g_log_mutex);
            g_exec_preroll.push_back(std::move(line));
            if (g_exec_preroll.size() > kExecPrerollMax)
                g_exec_preroll.pop_front();
            return;
        }

        std::vector<std::string> preroll;
        bool won = false;
        {
            std::lock_guard<std::mutex> lock(g_log_mutex);
            won = !g_triggered.exchange(true, std::memory_order_acq_rel);
            if (won)
            {
                preroll.assign(g_exec_preroll.begin(), g_exec_preroll.end());
                g_exec_preroll.clear();
            }
        }
        if (won)
        {
            Trace("exec trigger: scene pass detected (vs=%016llx ps=%016llx heavy_uses=%zu) preroll=%zu",
                  (unsigned long long)trigVs, (unsigned long long)trigPs, heavyUses, preroll.size());
            for (const auto& p : preroll)
                Trace("%s", p.c_str());
            Trace("exec live-log-start");
        }
    }

    if (g_exec_logs_remaining.load(std::memory_order_relaxed) <= 0)
        return;
    int64_t remaining = g_exec_logs_remaining.fetch_sub(1, std::memory_order_relaxed);
    if (remaining <= 0)
        return;
    if (remaining == 1)
        line += " (exec trace limit reached)";
    Trace("%s", line.c_str());
}

void LogExecutedLists(void* queue, UINT numLists, ID3D12CommandList* const* lists)
{
    if (g_exec_logs_remaining.load(std::memory_order_relaxed) <= 0)
        return;

    uint64_t execIndex = ++g_exec_counter;

    std::string line;
    AppendFormat(line, "exec#%llu q=%p lists=%u", (unsigned long long)execIndex, queue, numLists);

    bool relevant = false;
    bool trigger = false;
    uint64_t trigVs = 0;
    uint64_t trigPs = 0;
    size_t heavyUses = 0;

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        for (UINT i = 0; i < numLists; ++i)
        {
            void* list = static_cast<void*>(lists[i]);
            auto it = g_lists.find(list);
            if (it == g_lists.end())
            {
                AppendFormat(line, " | list[%u]=%p untracked", i, list);
                continue;
            }
            const CmdState& s = it->second;
            if (!s.uses.empty() || s.clears > 0)
                relevant = true;

            const bool triggerOnly = !g_trigger_only_hashes.empty();
            if (!triggerOnly && s.uses.size() >= g_heavy_list_use_trigger)
            {
                trigger = true;
                heavyUses = s.uses.size();
            }
            for (const auto& kv : s.uses)
            {
                auto pit = g_psos.find(kv.first);
                if (pit == g_psos.end())
                    continue;
                const PsoInfo& pi = pit->second;
                if (triggerOnly)
                {
                    if (pi.kind == PsoKind::Graphics)
                    {
                        if (IsTriggerOnlyHash(pi.vs_hash) || IsTriggerOnlyHash(pi.ps_hash) ||
                            IsTriggerOnlyHash(pi.ds_hash) || IsTriggerOnlyHash(pi.hs_hash) ||
                            IsTriggerOnlyHash(pi.gs_hash))
                        {
                            trigger = true;
                            trigVs = pi.vs_hash;
                            trigPs = pi.ps_hash;
                        }
                    }
                    else if (pi.kind == PsoKind::Compute && IsTriggerOnlyHash(pi.cs_hash))
                    {
                        trigger = true;
                    }
                    continue;
                }
                if (pi.kind != PsoKind::Graphics)
                    continue;
                if (IsSceneTriggerVs(pi.vs_hash))
                {
                    trigger = true;
                    trigVs = pi.vs_hash;
                    trigPs = pi.ps_hash;
                }
                if (IsSceneTriggerPs(pi.ps_hash))
                {
                    trigger = true;
                    trigVs = pi.vs_hash;
                    trigPs = pi.ps_hash;
                }
            }

            AppendFormat(line, " | list[%u]=%p rtv=%u dsv=%d clears=%llu pso_uses=%zu",
                         i, list, s.rtv_count, s.has_dsv ? 1 : 0, (unsigned long long)s.clears, s.uses.size());
            // Keep lines bounded: up to 32 distinct PSOs per list in the summary.
            unsigned emitted = 0;
            for (const auto& kv : s.uses)
            {
                if (emitted >= kMaxPsoUsesLogged)
                {
                    AppendFormat(line, " ...+%zu", s.uses.size() - emitted);
                    break;
                }
                const PsoUse& u = kv.second;
                auto pit = g_psos.find(kv.first);
                if (pit == g_psos.end())
                {
                    AppendFormat(line, " [%p d=%llu x=%llu ind=%llu]", kv.first,
                                 (unsigned long long)u.draws, (unsigned long long)u.dispatches, (unsigned long long)u.indirects);
                }
                else
                {
                    const PsoInfo& pi = pit->second;
                    if (pi.kind == PsoKind::Graphics)
                    {
                        const char* role = KgGfxRoleName(pi.vs_hash, pi.ps_hash);
                        if (role)
                            AppendFormat(line, " [gfx vs=%016llx ps=%016llx role=%s d=%llu x=%llu ind=%llu prim=%llu]",
                                         (unsigned long long)pi.vs_hash, (unsigned long long)pi.ps_hash, role,
                                         (unsigned long long)u.draws, (unsigned long long)u.dispatches,
                                         (unsigned long long)u.indirects, (unsigned long long)u.primitives);
                        else
                            AppendFormat(line, " [gfx vs=%016llx ps=%016llx d=%llu x=%llu ind=%llu prim=%llu]",
                                         (unsigned long long)pi.vs_hash, (unsigned long long)pi.ps_hash,
                                         (unsigned long long)u.draws, (unsigned long long)u.dispatches,
                                         (unsigned long long)u.indirects, (unsigned long long)u.primitives);
                    }
                    else if (pi.kind == PsoKind::Compute)
                    {
                        const char* role = KgCsRoleName(pi.cs_hash);
                        if (role)
                            AppendFormat(line, " [cs cs=%016llx role=%s d=%llu x=%llu ind=%llu prim=%llu]",
                                         (unsigned long long)pi.cs_hash, role, (unsigned long long)u.draws,
                                         (unsigned long long)u.dispatches, (unsigned long long)u.indirects,
                                         (unsigned long long)u.primitives);
                        else
                            AppendFormat(line, " [cs cs=%016llx d=%llu x=%llu ind=%llu prim=%llu]",
                                         (unsigned long long)pi.cs_hash, (unsigned long long)u.draws,
                                         (unsigned long long)u.dispatches, (unsigned long long)u.indirects,
                                         (unsigned long long)u.primitives);
                    }
                    else if (pi.kind == PsoKind::Stream)
                        AppendFormat(line, " [stream %016llx d=%llu x=%llu ind=%llu]",
                                     (unsigned long long)pi.stream_hash, (unsigned long long)u.draws,
                                     (unsigned long long)u.dispatches, (unsigned long long)u.indirects);
                    else
                        AppendFormat(line, " [unknown %p d=%llu x=%llu ind=%llu]", kv.first,
                                     (unsigned long long)u.draws, (unsigned long long)u.dispatches, (unsigned long long)u.indirects);
                }
                ++emitted;
            }
        }
    }

    // Only rendered/cleared command lists are candidates. Copy-only / barrier-only
    // lists do not consume the log budget or pre-roll.
    if (!relevant)
        return;

    EmitExecLine(std::move(line), trigger, trigVs, trigPs, heavyUses);
}

void WINAPI Hook_ExecuteCommandLists(ID3D12CommandQueue* This, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists)
{
    LogExecutedLists(This, NumCommandLists, ppCommandLists);
    g_origExecuteCommandLists(This, NumCommandLists, ppCommandLists);
    PollInjectionVerify(This, NumCommandLists, ppCommandLists);
    if (g_lod_mode_value != 0)
        rtwh::LodCbOnQueueExecute(This, NumCommandLists, ppCommandLists);
    if (g_diag_enabled && g_diag_test_mode)
        DiagFlushFrame();
    if (g_wmesh_enabled)
    {
        std::vector<std::string> logs;
        rtwh::Wmesh().AfterExecuteCommandLists(This, NumCommandLists, ppCommandLists, &logs);
        for (const std::string& l : logs)
            Trace("%s", l.c_str());
    }
}

static rtwh::LodRootArg* LodArgSlot(CmdState& s, UINT idx)
{
    if (idx >= rtwh::kLodMaxRootArgs)
        return nullptr;
    if (s.lod.args.size() <= idx)
        s.lod.args.resize(idx + 1);
    return &s.lod.args[idx];
}

HRESULT WINAPI Hook_Reset(ID3D12GraphicsCommandList* This, ID3D12PipelineState* pInitialState)
{
    HRESULT hr = g_origReset(This, pInitialState);
    if (SUCCEEDED(hr))
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        CmdState s;
        s.current_pso = pInitialState;
        s.lod.pso = pInitialState;
        g_lists[static_cast<void*>(This)] = std::move(s);
    }
    return hr;
}

void WINAPI Hook_ClearState(ID3D12GraphicsCommandList* This)
{
    g_origClearState(This);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    auto it = g_lists.find(static_cast<void*>(This));
    if (it != g_lists.end())
    {
        CmdState& s = it->second;
        s.current_pso = nullptr;
        s.graphics_root_sig = nullptr;
        s.compute_root_sig = nullptr;
        s.rtv_count = 0;
        s.has_dsv = false;
        rtwh::LodState fresh;
        fresh.heap_count = s.lod.heap_count;
        fresh.heap_overflow = s.lod.heap_overflow;
        for (UINT i = 0; i < s.lod.heap_count && i < rtwh::kLodMaxHeaps; ++i)
            fresh.heaps[i] = s.lod.heaps[i];
        s.lod = fresh;
        for (UINT i = 0; i < CmdState::kMaxTrackedVb; ++i)
            s.vb_views[i] = {};
        s.ib_view = {};
        s.has_ib = false;
    }
}

void WINAPI Hook_SetPipelineState(ID3D12GraphicsCommandList* This, ID3D12PipelineState* pPipelineState)
{
    g_origSetPipelineState(This, pPipelineState);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    s.current_pso = pPipelineState;
    s.lod.pso = pPipelineState;
}

void WINAPI Hook_SetComputeRootSignature(ID3D12GraphicsCommandList* This, ID3D12RootSignature* pRootSignature)
{
    g_origSetComputeRootSignature(This, pRootSignature);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    StateForLocked(static_cast<void*>(This)).compute_root_sig = pRootSignature;
}

void WINAPI Hook_SetGraphicsRootSignature(ID3D12GraphicsCommandList* This, ID3D12RootSignature* pRootSignature)
{
    g_origSetGraphicsRootSignature(This, pRootSignature);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    s.graphics_root_sig = pRootSignature;
    s.lod.root_sig = pRootSignature;
    s.lod.args.clear();
}

void WINAPI Hook_SetDescriptorHeaps(ID3D12GraphicsCommandList* This, UINT NumDescriptorHeaps, ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    g_origSetDescriptorHeaps(This, NumDescriptorHeaps, ppDescriptorHeaps);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    if (NumDescriptorHeaps > rtwh::kLodMaxHeaps || (NumDescriptorHeaps > 0 && !ppDescriptorHeaps))
    {
        s.lod.heap_count = 0;
        s.lod.heap_overflow = true;
    }
    else
    {
        s.lod.heap_overflow = false;
        s.lod.heap_count = NumDescriptorHeaps;
        for (UINT i = 0; i < NumDescriptorHeaps; ++i)
            s.lod.heaps[i] = ppDescriptorHeaps[i];
    }
    if (ppDescriptorHeaps && NumDescriptorHeaps > 0)
        rtwh::LodCbNoteHeaps(NumDescriptorHeaps, ppDescriptorHeaps);
}

void WINAPI Hook_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    g_origSetGraphicsRootDescriptorTable(This, RootParameterIndex, BaseDescriptor);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    rtwh::LodRootArg* a = LodArgSlot(s, RootParameterIndex);
    if (!a)
        return;
    *a = rtwh::LodRootArg();
    a->kind = 1;
    a->ptr = BaseDescriptor.ptr;
}

void WINAPI Hook_SetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, UINT Value, UINT DestOffsetIn32BitValues)
{
    g_origSetGraphicsRoot32BitConstant(This, RootParameterIndex, Value, DestOffsetIn32BitValues);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    rtwh::LodRootArg* a = LodArgSlot(s, RootParameterIndex);
    if (!a)
        return;
    if (a->kind != 5)
    {
        *a = rtwh::LodRootArg();
        a->kind = 5;
    }
    if (DestOffsetIn32BitValues < rtwh::kLodMaxRootConsts)
        a->c[DestOffsetIn32BitValues] = Value;
    else
        a->overflow = 1;
    if (DestOffsetIn32BitValues + 1 > a->num)
        a->num = DestOffsetIn32BitValues + 1;
}

void WINAPI Hook_SetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, UINT Num32BitValuesToSet, const void* pSrcData, UINT DestOffsetIn32BitValues)
{
    g_origSetGraphicsRoot32BitConstants(This, RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    rtwh::LodRootArg* a = LodArgSlot(s, RootParameterIndex);
    if (!a)
        return;
    if (a->kind != 5)
    {
        *a = rtwh::LodRootArg();
        a->kind = 5;
    }
    if (!pSrcData)
        return;
    if (DestOffsetIn32BitValues >= rtwh::kLodMaxRootConsts ||
        DestOffsetIn32BitValues + Num32BitValuesToSet > rtwh::kLodMaxRootConsts)
        a->overflow = 1;
    const uint32_t* src = static_cast<const uint32_t*>(pSrcData);
    for (UINT i = 0; i < Num32BitValuesToSet; ++i)
    {
        if (DestOffsetIn32BitValues + i < rtwh::kLodMaxRootConsts)
            a->c[DestOffsetIn32BitValues + i] = src[i];
    }
    if (DestOffsetIn32BitValues + Num32BitValuesToSet > a->num)
        a->num = DestOffsetIn32BitValues + Num32BitValuesToSet;
}

void WINAPI Hook_SetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    g_origSetGraphicsRootConstantBufferView(This, RootParameterIndex, BufferLocation);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    rtwh::LodRootArg* a = LodArgSlot(StateForLocked(static_cast<void*>(This)), RootParameterIndex);
    if (!a)
        return;
    *a = rtwh::LodRootArg();
    a->kind = 2;
    a->ptr = BufferLocation;
}

void WINAPI Hook_SetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    g_origSetGraphicsRootShaderResourceView(This, RootParameterIndex, BufferLocation);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    rtwh::LodRootArg* a = LodArgSlot(StateForLocked(static_cast<void*>(This)), RootParameterIndex);
    if (!a)
        return;
    *a = rtwh::LodRootArg();
    a->kind = 3;
    a->ptr = BufferLocation;
}

void WINAPI Hook_SetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList* This, UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    g_origSetGraphicsRootUnorderedAccessView(This, RootParameterIndex, BufferLocation);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    rtwh::LodRootArg* a = LodArgSlot(StateForLocked(static_cast<void*>(This)), RootParameterIndex);
    if (!a)
        return;
    *a = rtwh::LodRootArg();
    a->kind = 4;
    a->ptr = BufferLocation;
}

void WINAPI Hook_IASetPrimitiveTopology(ID3D12GraphicsCommandList* This, D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology)
{
    g_origIASetPrimitiveTopology(This, PrimitiveTopology);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    s.lod.topology = static_cast<uint32_t>(PrimitiveTopology);
    s.lod.topology_bound = true;
}

void WINAPI Hook_RSSetViewports(ID3D12GraphicsCommandList* This, UINT NumViewports, const D3D12_VIEWPORT* pViewports)
{
    g_origRSSetViewports(This, NumViewports, pViewports);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    if (NumViewports > rtwh::kLodMaxViewports || (NumViewports > 0 && !pViewports))
    {
        s.lod.viewport_count = NumViewports;
        return;
    }
    s.lod.viewport_count = NumViewports;
    for (UINT i = 0; i < NumViewports; ++i)
        s.lod.viewports[i] = pViewports[i];
}

void WINAPI Hook_RSSetScissorRects(ID3D12GraphicsCommandList* This, UINT NumRects, const D3D12_RECT* pRects)
{
    g_origRSSetScissorRects(This, NumRects, pRects);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    if (NumRects > rtwh::kLodMaxScissors || (NumRects > 0 && !pRects))
    {
        s.lod.scissor_count = NumRects;
        return;
    }
    s.lod.scissor_count = NumRects;
    for (UINT i = 0; i < NumRects; ++i)
        s.lod.scissors[i] = pRects[i];
}

HRESULT WINAPI Hook_Close(ID3D12GraphicsCommandList* This)
{
    MaybeInjectProbeAtClose(This);
    HRESULT hr = g_origClose(This);
    if (FAILED(hr))
        Trace("inject: Close list=%p hr=0x%08X", static_cast<void*>(This), (unsigned)hr);
    return hr;
}

void WINAPI Hook_DrawInstanced(ID3D12GraphicsCommandList* This, UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation)
{
    const bool lodActive = (g_lod_mode_value != 0);
    if (g_diag_enabled || lodActive)
    {
        // The half_gbuffer_occlusion_prep delimiter PSO is a fullscreen SV_VertexID draw
        // (no vertex buffer), so frame-boundary detection must also run on non-indexed draws.
        PsoInfo info;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto lit = g_lists.find(static_cast<void*>(This));
            if (lit != g_lists.end() && lit->second.current_pso)
            {
                auto pit = g_psos.find(lit->second.current_pso);
                if (pit != g_psos.end())
                {
                    info = pit->second;
                    have = true;
                }
            }
        }
        if (have && info.kind == PsoKind::Graphics &&
            info.vs_hash == g_diag_delim_vs && info.ps_hash == g_diag_delim_ps)
        {
            if (g_diag_enabled)
            {
                g_diag_delim_seen = true;
                DiagFlushFrame();
            }
            if (lodActive)
            {
                std::vector<std::string> logs;
                rtwh::Lod().OnFrameBoundary(&logs);
                for (const std::string& l : logs)
                    Trace("%s", l.c_str());
            }
        }
    }
    g_origDrawInstanced(This, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    RecordDrawUse(static_cast<void*>(This), uint64_t(VertexCountPerInstance) * uint64_t(InstanceCount));
    MaybeInjectProbe(This, static_cast<void*>(This));
}

void WINAPI Hook_IASetVertexBuffers(ID3D12GraphicsCommandList* This, UINT StartSlot, UINT NumViews, const D3D12_VERTEX_BUFFER_VIEW* pViews)
{
    g_origIASetVertexBuffers(This, StartSlot, NumViews, pViews);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    for (UINT i = 0; i < NumViews && StartSlot + i < CmdState::kMaxTrackedVb; ++i)
    {
        s.vb_views[StartSlot + i] = pViews ? pViews[i] : D3D12_VERTEX_BUFFER_VIEW{};
        if (g_wmesh_enabled && pViews && pViews[i].BufferLocation)
            rtwh::Wmesh().NoteGeometryView(pViews[i].BufferLocation);
    }
    if (StartSlot >= rtwh::kLodMaxVb)
    {
        if (NumViews > 0)
            s.lod.vb_overflow = true;
    }
    else
    {
        for (UINT i = 0; i < NumViews; ++i)
        {
            UINT slot = StartSlot + i;
            if (slot >= rtwh::kLodMaxVb)
            {
                s.lod.vb_overflow = true;
                continue;
            }
            const D3D12_VERTEX_BUFFER_VIEW v = pViews ? pViews[i] : D3D12_VERTEX_BUFFER_VIEW{};
            s.lod.vb[slot] = v;
            if (v.BufferLocation && v.SizeInBytes && v.StrideInBytes)
                s.lod.vb_bound_mask |= static_cast<uint8_t>(1u << slot);
            else
                s.lod.vb_bound_mask &= static_cast<uint8_t>(~(1u << slot));
        }
    }
}

void WINAPI Hook_IASetIndexBuffer(ID3D12GraphicsCommandList* This, const D3D12_INDEX_BUFFER_VIEW* pView)
{
    g_origIASetIndexBuffer(This, pView);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    if (pView && pView->BufferLocation && pView->SizeInBytes)
    {
        s.ib_view = *pView;
        s.has_ib = true;
        s.lod.ib = *pView;
        s.lod.ib_bound = true;
        if (g_wmesh_enabled)
            rtwh::Wmesh().NoteGeometryView(pView->BufferLocation);
    }
    else
    {
        s.has_ib = false;
        s.ib_view = {};
        s.lod.ib = {};
        s.lod.ib_bound = false;
    }
}

// Read-only CPU mirror of engine buffer uploads (no GPU commands, no state changes).
void WINAPI Hook_CopyBufferRegion(ID3D12GraphicsCommandList* This, ID3D12Resource* pDstBuffer, UINT64 DstOffset,
                                  ID3D12Resource* pSrcBuffer, UINT64 SrcOffset, UINT64 NumBytes)
{
    g_origCopyBufferRegion(This, pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
    if (g_wmesh_enabled)
        rtwh::Wmesh().OnBufferCopy(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
}

void WINAPI Hook_CopyResource(ID3D12GraphicsCommandList* This, ID3D12Resource* pDstResource, ID3D12Resource* pSrcResource)
{
    g_origCopyResource(This, pDstResource, pSrcResource);
    if (g_wmesh_enabled)
        rtwh::Wmesh().OnBufferCopyResource(pDstResource, pSrcResource);
}

static uint64_t WmeshGeometryKey(const D3D12_VERTEX_BUFFER_VIEW& vb, const D3D12_INDEX_BUFFER_VIEW& ib,
                                 UINT indexCount, INT baseVertex, UINT startIndex)
{
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint64_t v) {
        for (int i = 0; i < 8; ++i)
        {
            h ^= (v >> (i * 8)) & 0xFF;
            h *= 1099511628211ULL;
        }
    };
    mix(vb.BufferLocation);
    mix(vb.SizeInBytes);
    mix(vb.StrideInBytes);
    mix(ib.BufferLocation);
    mix(ib.SizeInBytes);
    mix(uint64_t(ib.Format));
    mix(uint64_t(indexCount));
    mix(uint64_t(uint32_t(baseVertex)));
    mix(uint64_t(startIndex));
    return h;
}

void WINAPI Hook_DrawIndexedInstanced(ID3D12GraphicsCommandList* This, UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation)
{
    const bool lodActive = (g_lod_mode_value != 0);
    const bool engineProbe = (g_engine_probe_value != 0);
    bool suppressDraw = false;
    if (g_diag_enabled || g_wmesh_enabled || lodActive || engineProbe)
    {
        PsoInfo info;
        bool havePso = false;
        D3D12_VERTEX_BUFFER_VIEW vb0 = {};
        D3D12_INDEX_BUFFER_VIEW ib = {};
        bool hasVb = false, hasIb = false;
        rtwh::LodState lodState;
        bool haveLodState = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            auto lit = g_lists.find(static_cast<void*>(This));
            if (lit != g_lists.end())
            {
                const CmdState& s = lit->second;
                if (s.current_pso)
                {
                    auto pit = g_psos.find(s.current_pso);
                    if (pit != g_psos.end())
                    {
                        info = pit->second;
                        havePso = true;
                    }
                }
                vb0 = s.vb_views[0];
                hasVb = (vb0.BufferLocation != 0 && vb0.StrideInBytes != 0 && vb0.SizeInBytes != 0);
                ib = s.ib_view;
                hasIb = s.has_ib && ib.BufferLocation != 0 && ib.SizeInBytes != 0;
                if (lodActive && g_triggered.load(std::memory_order_acquire))
                {
                    lodState = s.lod;
                    haveLodState = true;
                }
            }
        }
        if (havePso && info.kind == PsoKind::Graphics)
        {
            // half_gbuffer_occlusion_prep executes exactly once per frame (also handled in Hook_DrawInstanced,
            // since its VS is a fullscreen SV_VertexID shader with no vertex buffer).
            const bool isFrameDelim = (info.vs_hash == g_diag_delim_vs && info.ps_hash == g_diag_delim_ps);
            if (g_diag_enabled && isFrameDelim)
            {
                g_diag_delim_seen = true;
                DiagFlushFrame();
            }
            const char* role = KgGfxRoleName(info.vs_hash, info.ps_hash);
            if (engineProbe && hasVb && hasIb)
                RtwhEngineProbeLogDraw(info.vs_hash, info.ps_hash, IndexCountPerInstance, vb0.BufferLocation, ib.BufferLocation);
            if (g_diag_enabled && hasVb && hasIb)
            {
                DiagKey k;
                k.vs = info.vs_hash;
                k.ps = info.ps_hash;
                k.ib_va = ib.BufferLocation;
                k.vb_va = vb0.BufferLocation;
                k.idx_count = IndexCountPerInstance;
                k.idx_format = uint32_t(ib.Format);
                k.vb_stride = vb0.StrideInBytes;
                k.base_vertex = BaseVertexLocation;
                k.start_index = StartIndexLocation;
                DiagRecord(k, InstanceCount, StartInstanceLocation);
            }
            const char* wrole = role ? role : (g_wmesh_accept_any ? "test_any" : nullptr);
            if (g_wmesh_enabled && g_triggered.load(std::memory_order_acquire) && hasVb && hasIb && info.has_pos &&
                wrole && rtwh::WmeshRoleSelected(wrole))
            {
                uint64_t gkey = WmeshGeometryKey(vb0, ib, IndexCountPerInstance, BaseVertexLocation, StartIndexLocation);
                std::vector<std::string> logs;
                rtwh::Wmesh().OnDrawIndexed(This, gkey, info.vs_hash, info.ps_hash, wrole, &vb0, hasVb, &ib, hasIb,
                                            IndexCountPerInstance, BaseVertexLocation, StartIndexLocation, InstanceCount,
                                            StartInstanceLocation, info.pos_offset, info.pos_format, &logs);
                for (const std::string& l : logs)
                    Trace("%s", l.c_str());
            }
            if (lodActive && haveLodState && role && std::strcmp(role, "opaque_gbuffer_mrt") == 0 && hasVb && hasIb)
            {
                rtwh::LodDrawInfo li;
                li.vs = info.vs_hash;
                li.ps = info.ps_hash;
                li.idx = IndexCountPerInstance;
                li.idx_fmt = uint32_t(ib.Format);
                li.stride = vb0.StrideInBytes;
                li.start_index = StartIndexLocation;
                li.inst = InstanceCount;
                li.start_instance = StartInstanceLocation;
                li.base_vertex = BaseVertexLocation;
                li.vb_va = vb0.BufferLocation;
                li.ib_va = ib.BufferLocation;
                li.has_vb = true;
                li.has_ib = true;
                li.is_opaque = true;
                li.vb_used_mask = info.input_slots_mask;
                li.stage_mask = info.stage_mask;
                if (g_lod_stacks_value)
                    LodTraceStack(li);
                std::vector<std::string> logs;
                rtwh::Lod().OnDrawIndexed(This, li, lodState, &suppressDraw, &logs);
                for (const std::string& l : logs)
                    Trace("%s", l.c_str());
            }
        }
    }
    if (suppressDraw)
        return;
    g_origDrawIndexedInstanced(This, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    RecordDrawUse(static_cast<void*>(This), uint64_t(IndexCountPerInstance / 3u) * uint64_t(InstanceCount));
    MaybeInjectProbe(This, static_cast<void*>(This));
}

void WINAPI Hook_Dispatch(ID3D12GraphicsCommandList* This, UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
    g_origDispatch(This, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    RecordDispatchUse(static_cast<void*>(This));
}

void WINAPI Hook_ExecuteIndirect(ID3D12GraphicsCommandList* This, ID3D12CommandSignature* pCommandSignature, UINT MaxCommandCount, ID3D12Resource* pArgumentBuffer, UINT64 ArgumentBufferOffset, ID3D12Resource* pCountBuffer, UINT64 CountBufferOffset)
{
    g_origExecuteIndirect(This, pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset, pCountBuffer, CountBufferOffset);
    RecordIndirectUse(static_cast<void*>(This), MaxCommandCount);
}

void WINAPI Hook_OMSetRenderTargets(ID3D12GraphicsCommandList* This, UINT NumRenderTargetDescriptors, const D3D12_CPU_DESCRIPTOR_HANDLE* pRenderTargetDescriptors, BOOL RTsSingleHandleToDescriptorRange, const D3D12_CPU_DESCRIPTOR_HANDLE* pDepthStencilDescriptor)
{
    g_origOMSetRenderTargets(This, NumRenderTargetDescriptors, pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    CmdState& s = StateForLocked(static_cast<void*>(This));
    s.rtv_count = NumRenderTargetDescriptors;
    s.has_dsv = (pDepthStencilDescriptor != nullptr);
}

void WINAPI Hook_ClearRenderTargetView(ID3D12GraphicsCommandList* This, D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView, const FLOAT ColorRGBA[4], UINT NumRects, const D3D12_RECT* pRects)
{
    g_origClearRenderTargetView(This, RenderTargetView, ColorRGBA, NumRects, pRects);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    StateForLocked(static_cast<void*>(This)).clears += 1;
}

void WINAPI Hook_ClearDepthStencilView(ID3D12GraphicsCommandList* This, D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView, D3D12_CLEAR_FLAGS ClearFlags, FLOAT Depth, UINT8 Stencil, UINT NumRects, const D3D12_RECT* pRects)
{
    g_origClearDepthStencilView(This, DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    StateForLocked(static_cast<void*>(This)).clears += 1;
}

// ---------------------------------------------------------------------------
// Device-created hook and vtable target discovery
// ---------------------------------------------------------------------------

bool InstallObjectHooks(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(g_object_init_mutex);
    if (g_object_hooks_installed.load())
        return true;

    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Device2* device2 = nullptr;

    D3D12_COMMAND_QUEUE_DESC qdesc = {};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT hrQ = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue));
    HRESULT hrA = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    HRESULT hrL = FAILED(hrA) ? E_FAIL : device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));
    if (SUCCEEDED(hrL) && list)
        list->Close();
    HRESULT hrD2 = device->QueryInterface(IID_PPV_ARGS(&device2));

    Trace("object hook target discovery: queue=0x%08X alloc=0x%08X list=0x%08X device2=0x%08X",
          (unsigned)hrQ, (unsigned)hrA, (unsigned)hrL, (unsigned)hrD2);

    // Vtable indices verified against Windows SDK 10.0.28000 d3d12.h.
    // ID3D12Device: 8 CreateCommandQueue, 10 CreateGraphicsPipelineState, 11 CreateComputePipelineState.
    // ID3D12Device2: 50 CreatePipelineState.
    // ID3D12CommandQueue: 10 ExecuteCommandLists.
    // ID3D12GraphicsCommandList: 10 Reset, 12 DrawInstanced, 13 DrawIndexedInstanced,
    // 14 Dispatch, 25 SetPipelineState, 46 OMSetRenderTargets, 47 ClearDepthStencilView,
    // 48 ClearRenderTargetView, 59 ExecuteIndirect.
    void* fnCreateQueue = nullptr;
    void* fnCreateRootSig = nullptr;
    void* fnCreateCbv = nullptr;
    void* fnCopyDescSimple = nullptr;
    void* fnCopyDesc = nullptr;
    void* fnCreateGfx = nullptr;
    void* fnCreateCs = nullptr;
    void* fnCreatePipeline = nullptr;
    void* fnExecuteLists = nullptr;
    void* fnClose = nullptr;
    void* fnReset = nullptr;
    void* fnDraw = nullptr;
    void* fnDrawIndexed = nullptr;
    void* fnDispatch = nullptr;
    void* fnSetPso = nullptr;
    void* fnOMSetRts = nullptr;
    void* fnClearDsv = nullptr;
    void* fnClearRtv = nullptr;
    void* fnExecuteIndirect = nullptr;
    void* fnSetComputeRootSig = nullptr;
    void* fnSetGraphicsRootSig = nullptr;
    void* fnCreateCommitted = nullptr;
    void* fnCreatePlaced = nullptr;
    void* fnIASetIndex = nullptr;
    void* fnIASetVertex = nullptr;
    void* fnCopyBufferRegion = nullptr;
    void* fnCopyResource = nullptr;
    void* fnClearState = nullptr;
    void* fnIASetTopology = nullptr;
    void* fnRSSetViewports = nullptr;
    void* fnRSSetScissor = nullptr;
    void* fnSetDescriptorHeaps = nullptr;
    void* fnSetGfxRootTable = nullptr;
    void* fnSetGfxRoot32 = nullptr;
    void* fnSetGfxRoot32s = nullptr;
    void* fnSetGfxRootCbv = nullptr;
    void* fnSetGfxRootSrv = nullptr;
    void* fnSetGfxRootUav = nullptr;

    if (device)
    {
        void** v = *reinterpret_cast<void***>(device);
        fnCreateQueue = v[8];
        fnCreateRootSig = v[16];
        fnCreateCbv = v[17];
        fnCopyDesc = v[23];
        fnCopyDescSimple = v[24];
        fnCreateGfx = v[10];
        fnCreateCs = v[11];
        // MSVC interface layout (#if _MSC_VER avoids the out-pointer overloads):
        // 7 = GetNodeCount, 8 = CreateCommandQueue, 27 = CreateCommittedResource,
        // 28 = CreateHeap, 29 = CreatePlacedResource, 36 = CreateFence.
        fnCreateCommitted = v[27];
        fnCreatePlaced = v[29];
    }
    if (device2)
    {
        void** v = *reinterpret_cast<void***>(device2);
        fnCreatePipeline = v[50];
    }
    if (SUCCEEDED(hrQ) && queue)
    {
        void** v = *reinterpret_cast<void***>(queue);
        fnExecuteLists = v[10];
    }
    if (SUCCEEDED(hrL) && list)
    {
        void** v = *reinterpret_cast<void***>(list);
        fnClose = v[9];
        fnReset = v[10];
        fnDraw = v[12];
        fnDrawIndexed = v[13];
        fnDispatch = v[14];
        fnSetPso = v[25];
        fnOMSetRts = v[46];
        fnClearDsv = v[47];
        fnClearRtv = v[48];
        fnExecuteIndirect = v[59];
        fnSetComputeRootSig = v[29];
        fnSetGraphicsRootSig = v[30];
        fnIASetIndex = v[43];
        fnIASetVertex = v[44];
        // MSVC layout: own indices CopyBufferRegion=6, CopyResource=8 + base 9 => 15, 17.
        fnCopyBufferRegion = v[15];
        fnCopyResource = v[17];
        fnClearState = v[11];
        fnIASetTopology = v[20];
        fnRSSetViewports = v[21];
        fnRSSetScissor = v[22];
        fnSetDescriptorHeaps = v[28];
        fnSetGfxRootTable = v[32];
        fnSetGfxRoot32 = v[34];
        fnSetGfxRoot32s = v[36];
        fnSetGfxRootCbv = v[38];
        fnSetGfxRootSrv = v[40];
        fnSetGfxRootUav = v[42];
    }

    if (list) list->Release();
    if (alloc) alloc->Release();
    if (queue) queue->Release();
    if (device2) device2->Release();

    bool all = true;
    all &= InstallOne(fnCreateQueue, reinterpret_cast<void*>(&Hook_CreateCommandQueue), reinterpret_cast<void**>(&g_origCreateCommandQueue), "ID3D12Device::CreateCommandQueue");
    all &= InstallOne(fnCreateRootSig, reinterpret_cast<void*>(&Hook_CreateRootSignature), reinterpret_cast<void**>(&g_origCreateRootSignature), "ID3D12Device::CreateRootSignature");
    all &= InstallOne(fnCreateCbv, reinterpret_cast<void*>(&Hook_CreateConstantBufferView), reinterpret_cast<void**>(&g_origCreateConstantBufferView), "ID3D12Device::CreateConstantBufferView");
    all &= InstallOne(fnCopyDesc, reinterpret_cast<void*>(&Hook_CopyDescriptors), reinterpret_cast<void**>(&g_origCopyDescriptors), "ID3D12Device::CopyDescriptors");
    all &= InstallOne(fnCopyDescSimple, reinterpret_cast<void*>(&Hook_CopyDescriptorsSimple), reinterpret_cast<void**>(&g_origCopyDescriptorsSimple), "ID3D12Device::CopyDescriptorsSimple");
    all &= InstallOne(fnCreateGfx, reinterpret_cast<void*>(&Hook_CreateGraphicsPipelineState), reinterpret_cast<void**>(&g_origCreateGraphicsPipelineState), "ID3D12Device::CreateGraphicsPipelineState");
    all &= InstallOne(fnCreateCs, reinterpret_cast<void*>(&Hook_CreateComputePipelineState), reinterpret_cast<void**>(&g_origCreateComputePipelineState), "ID3D12Device::CreateComputePipelineState");
    if (fnCreatePipeline)
        all &= InstallOne(fnCreatePipeline, reinterpret_cast<void*>(&Hook_CreatePipelineState), reinterpret_cast<void**>(&g_origCreatePipelineState), "ID3D12Device2::CreatePipelineState");
    all &= InstallOne(fnExecuteLists, reinterpret_cast<void*>(&Hook_ExecuteCommandLists), reinterpret_cast<void**>(&g_origExecuteCommandLists), "ID3D12CommandQueue::ExecuteCommandLists");
    all &= InstallOne(fnClose, reinterpret_cast<void*>(&Hook_Close), reinterpret_cast<void**>(&g_origClose), "ID3D12GraphicsCommandList::Close");
    all &= InstallOne(fnReset, reinterpret_cast<void*>(&Hook_Reset), reinterpret_cast<void**>(&g_origReset), "ID3D12GraphicsCommandList::Reset");
    all &= InstallOne(fnDraw, reinterpret_cast<void*>(&Hook_DrawInstanced), reinterpret_cast<void**>(&g_origDrawInstanced), "ID3D12GraphicsCommandList::DrawInstanced");
    all &= InstallOne(fnDrawIndexed, reinterpret_cast<void*>(&Hook_DrawIndexedInstanced), reinterpret_cast<void**>(&g_origDrawIndexedInstanced), "ID3D12GraphicsCommandList::DrawIndexedInstanced");
    all &= InstallOne(fnDispatch, reinterpret_cast<void*>(&Hook_Dispatch), reinterpret_cast<void**>(&g_origDispatch), "ID3D12GraphicsCommandList::Dispatch");
    all &= InstallOne(fnSetPso, reinterpret_cast<void*>(&Hook_SetPipelineState), reinterpret_cast<void**>(&g_origSetPipelineState), "ID3D12GraphicsCommandList::SetPipelineState");
    all &= InstallOne(fnOMSetRts, reinterpret_cast<void*>(&Hook_OMSetRenderTargets), reinterpret_cast<void**>(&g_origOMSetRenderTargets), "ID3D12GraphicsCommandList::OMSetRenderTargets");
    all &= InstallOne(fnClearDsv, reinterpret_cast<void*>(&Hook_ClearDepthStencilView), reinterpret_cast<void**>(&g_origClearDepthStencilView), "ID3D12GraphicsCommandList::ClearDepthStencilView");
    all &= InstallOne(fnClearRtv, reinterpret_cast<void*>(&Hook_ClearRenderTargetView), reinterpret_cast<void**>(&g_origClearRenderTargetView), "ID3D12GraphicsCommandList::ClearRenderTargetView");
    all &= InstallOne(fnExecuteIndirect, reinterpret_cast<void*>(&Hook_ExecuteIndirect), reinterpret_cast<void**>(&g_origExecuteIndirect), "ID3D12GraphicsCommandList::ExecuteIndirect");
    all &= InstallOne(fnSetComputeRootSig, reinterpret_cast<void*>(&Hook_SetComputeRootSignature), reinterpret_cast<void**>(&g_origSetComputeRootSignature), "ID3D12GraphicsCommandList::SetComputeRootSignature");
    all &= InstallOne(fnSetGraphicsRootSig, reinterpret_cast<void*>(&Hook_SetGraphicsRootSignature), reinterpret_cast<void**>(&g_origSetGraphicsRootSignature), "ID3D12GraphicsCommandList::SetGraphicsRootSignature");
    all &= InstallOne(fnCreateCommitted, reinterpret_cast<void*>(&Hook_CreateCommittedResource), reinterpret_cast<void**>(&g_origCreateCommittedResource), "ID3D12Device::CreateCommittedResource");
    all &= InstallOne(fnCreatePlaced, reinterpret_cast<void*>(&Hook_CreatePlacedResource), reinterpret_cast<void**>(&g_origCreatePlacedResource), "ID3D12Device::CreatePlacedResource");
    all &= InstallOne(fnIASetIndex, reinterpret_cast<void*>(&Hook_IASetIndexBuffer), reinterpret_cast<void**>(&g_origIASetIndexBuffer), "ID3D12GraphicsCommandList::IASetIndexBuffer");
    all &= InstallOne(fnIASetVertex, reinterpret_cast<void*>(&Hook_IASetVertexBuffers), reinterpret_cast<void**>(&g_origIASetVertexBuffers), "ID3D12GraphicsCommandList::IASetVertexBuffers");
    all &= InstallOne(fnCopyBufferRegion, reinterpret_cast<void*>(&Hook_CopyBufferRegion), reinterpret_cast<void**>(&g_origCopyBufferRegion), "ID3D12GraphicsCommandList::CopyBufferRegion");
    all &= InstallOne(fnCopyResource, reinterpret_cast<void*>(&Hook_CopyResource), reinterpret_cast<void**>(&g_origCopyResource), "ID3D12GraphicsCommandList::CopyResource");
    all &= InstallOne(fnClearState, reinterpret_cast<void*>(&Hook_ClearState), reinterpret_cast<void**>(&g_origClearState), "ID3D12GraphicsCommandList::ClearState");
    all &= InstallOne(fnIASetTopology, reinterpret_cast<void*>(&Hook_IASetPrimitiveTopology), reinterpret_cast<void**>(&g_origIASetPrimitiveTopology), "ID3D12GraphicsCommandList::IASetPrimitiveTopology");
    all &= InstallOne(fnRSSetViewports, reinterpret_cast<void*>(&Hook_RSSetViewports), reinterpret_cast<void**>(&g_origRSSetViewports), "ID3D12GraphicsCommandList::RSSetViewports");
    all &= InstallOne(fnRSSetScissor, reinterpret_cast<void*>(&Hook_RSSetScissorRects), reinterpret_cast<void**>(&g_origRSSetScissorRects), "ID3D12GraphicsCommandList::RSSetScissorRects");
    all &= InstallOne(fnSetDescriptorHeaps, reinterpret_cast<void*>(&Hook_SetDescriptorHeaps), reinterpret_cast<void**>(&g_origSetDescriptorHeaps), "ID3D12GraphicsCommandList::SetDescriptorHeaps");
    all &= InstallOne(fnSetGfxRootTable, reinterpret_cast<void*>(&Hook_SetGraphicsRootDescriptorTable), reinterpret_cast<void**>(&g_origSetGraphicsRootDescriptorTable), "ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable");
    all &= InstallOne(fnSetGfxRoot32, reinterpret_cast<void*>(&Hook_SetGraphicsRoot32BitConstant), reinterpret_cast<void**>(&g_origSetGraphicsRoot32BitConstant), "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant");
    all &= InstallOne(fnSetGfxRoot32s, reinterpret_cast<void*>(&Hook_SetGraphicsRoot32BitConstants), reinterpret_cast<void**>(&g_origSetGraphicsRoot32BitConstants), "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants");
    all &= InstallOne(fnSetGfxRootCbv, reinterpret_cast<void*>(&Hook_SetGraphicsRootConstantBufferView), reinterpret_cast<void**>(&g_origSetGraphicsRootConstantBufferView), "ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView");
    all &= InstallOne(fnSetGfxRootSrv, reinterpret_cast<void*>(&Hook_SetGraphicsRootShaderResourceView), reinterpret_cast<void**>(&g_origSetGraphicsRootShaderResourceView), "ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView");
    all &= InstallOne(fnSetGfxRootUav, reinterpret_cast<void*>(&Hook_SetGraphicsRootUnorderedAccessView), reinterpret_cast<void**>(&g_origSetGraphicsRootUnorderedAccessView), "ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView");

    g_object_hooks_installed.store(all);
    Trace("object hooks installed=%s", all ? "true" : "false (some hooks failed)");
    if (device)
    {
        rtwh::Wmesh().Init(device);
        rtwh::Wmesh().Configure(g_wmesh_enabled, g_wmesh_max_captures, g_wmesh_max_vb_bytes, g_wmesh_mirror_mb, g_wmesh_gpu_readback);
        Trace("wmesh: init enabled=%d max_captures=%u max_vb_bytes=%u mirror_mb=%u gpu_readback=%d diag_enabled=%d",
              g_wmesh_enabled ? 1 : 0, g_wmesh_max_captures, g_wmesh_max_vb_bytes, g_wmesh_mirror_mb,
              g_wmesh_gpu_readback ? 1 : 0, g_diag_enabled ? 1 : 0);

        // M2.7 LOD hold/replay: replay API uses the raw trampolines of the command-list hooks.
        rtwh::LodCbInit(device);
        rtwh::LodReplayApi lodApi;
        lodApi.SetPipelineState = g_origSetPipelineState;
        lodApi.SetGraphicsRootSignature = g_origSetGraphicsRootSignature;
        lodApi.SetGraphicsRootDescriptorTable = g_origSetGraphicsRootDescriptorTable;
        lodApi.SetGraphicsRoot32BitConstant = g_origSetGraphicsRoot32BitConstant;
        lodApi.SetGraphicsRoot32BitConstants = g_origSetGraphicsRoot32BitConstants;
        lodApi.SetGraphicsRootConstantBufferView = g_origSetGraphicsRootConstantBufferView;
        lodApi.SetGraphicsRootShaderResourceView = g_origSetGraphicsRootShaderResourceView;
        lodApi.SetGraphicsRootUnorderedAccessView = g_origSetGraphicsRootUnorderedAccessView;
        lodApi.IASetVertexBuffers = g_origIASetVertexBuffers;
        lodApi.IASetIndexBuffer = g_origIASetIndexBuffer;
        lodApi.IASetPrimitiveTopology = g_origIASetPrimitiveTopology;
        lodApi.RSSetViewports = g_origRSSetViewports;
        lodApi.RSSetScissorRects = g_origRSSetScissorRects;
        lodApi.SetDescriptorHeaps = g_origSetDescriptorHeaps;
        lodApi.DrawIndexedInstanced = g_origDrawIndexedInstanced;
        rtwh::Lod().Configure(static_cast<rtwh::LodMode>(g_lod_mode_value), &lodApi);
        rtwh::Lod().ConfigureOptions(g_lod_generic_value != 0, g_lod_discover_value != 0, g_lod_matdisc_value != 0,
                                     g_lod_place_value != 0, g_lod_auto_value != 0);
        Trace("lod: init mode=%d generic=%d discover=%d rebind_api_hooks_all=%d heap_hooks=%d",
              g_lod_mode_value, g_lod_generic_value, g_lod_discover_value, all ? 1 : 0, all ? 1 : 0);

        CreateInjectionResources(device);
    }
    return all;
}

void OnDeviceCreated(IUnknown* unknownDevice)
{
    if (!unknownDevice)
        return;
    ID3D12Device* device = nullptr;
    HRESULT hr = unknownDevice->QueryInterface(IID_PPV_ARGS(&device));
    if (FAILED(hr) || !device)
    {
        Trace("device created but QueryInterface(ID3D12Device) failed hr=0x%08X", (unsigned)hr);
        return;
    }
    Trace("device created ptr=%p", device);
    if (!g_object_hooks_installed.load())
        InstallObjectHooks(device);
    device->Release();
}

HRESULT WINAPI Hook_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void** ppDevice)
{
    Trace("D3D12CreateDevice called adapter=%p minFL=0x%x", pAdapter, (unsigned)MinimumFeatureLevel);
    HRESULT hr = g_origCreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice);
    Trace("D3D12CreateDevice returned hr=0x%08X device=%p", (unsigned)hr, (ppDevice ? *ppDevice : nullptr));
    if (SUCCEEDED(hr) && ppDevice && *ppDevice)
        OnDeviceCreated(static_cast<IUnknown*>(*ppDevice));
    return hr;
}

// Config lookup order (key=value, # or ; comments):
//   1. %RTWH_CONFIG% (explicit full path, if set)
//   2. <this module folder>\rtwh.ini  (next to the proxy dxgi.dll or RTWH.asi)
//   3. <WILD HEARTS.exe folder>\rtwh.ini  (covers ASI/plugin mode in OptiScaler\plugins)
//   4. %LOCALAPPDATA%\RTWH\rtwh.ini  (per-user fallback)
// Env vars are read afterwards and override matching config keys.
void ReadConfigFile()
{
    wchar_t path[MAX_PATH * 2] = {};
    bool found = false;

    // 1) explicit override path
    wchar_t envPath[MAX_PATH * 2] = {};
    if (GetEnvironmentVariableW(L"RTWH_CONFIG", envPath, (DWORD)std::size(envPath)) > 0 && envPath[0])
    {
        if (GetFileAttributesW(envPath) != INVALID_FILE_ATTRIBUTES)
        {
            wcscpy_s(path, envPath);
            found = true;
        }
    }

    // 2) game folder (directory containing this dxgi.dll)
    if (!found)
    {
        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&ReadConfigFile), &self))
        {
            wchar_t modPath[MAX_PATH * 2] = {};
            if (GetModuleFileNameW(self, modPath, (DWORD)std::size(modPath)) > 0)
            {
                wchar_t* slash = wcsrchr(modPath, L'\\');
                if (slash)
                {
                    slash[1] = 0;
                    swprintf_s(path, L"%srtwh.ini", modPath);
                    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
                        found = true;
                }
            }
        }
    }

    // 3) WILD HEARTS.exe folder (optiscaler plugin / ASI mode: module lives in OptiScaler\plugins)
    if (!found)
    {
        wchar_t exePath[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(nullptr, exePath, (DWORD)std::size(exePath)) > 0)
        {
            wchar_t* slash = wcsrchr(exePath, L'\\');
            if (slash)
            {
                slash[1] = 0;
                swprintf_s(path, L"%srtwh.ini", exePath);
                if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
                    found = true;
            }
        }
    }

    // 4) per-user fallback
    if (!found)
    {
        wchar_t base[MAX_PATH * 2] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, (DWORD)std::size(base)) > 0)
        {
            swprintf_s(path, L"%s\\RTWH\\rtwh.ini", base);
            if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
                found = true;
        }
    }

    if (!found)
    {
        Trace("config: rtwh.ini not found (game folder, %%LOCALAPPDATA%%\\RTWH) - using defaults");
        return;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"r") != 0 || !f)
        return;

    char line[4096];
    while (fgets(line, sizeof(line), f))
    {
        char* p = line;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || *p == 0)
            continue;
        char* eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = 0;
        char* key = p;
        char* val = eq + 1;
        // trim key end and value start
        char* ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t' || ke[-1] == '\r' || ke[-1] == '\n'))
            *--ke = 0;
        while (*val == ' ' || *val == '\t')
            ++val;
        char* ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r' || ve[-1] == '\n'))
            *--ve = 0;
        if (!*key)
            continue;

        if (_stricmp(key, "trace_trigger_only") == 0)
        {
            g_trigger_only_hashes.clear();
            char* tok = val;
            while (*tok)
            {
                char* end = tok;
                while (*end && *end != ',' && *end != ';' && *end != ' ' && *end != '\t')
                    ++end;
                char saved = *end;
                *end = 0;
                if (*tok)
                {
                    uint64_t h = _strtoui64(tok, nullptr, 16);
                    if (h)
                        g_trigger_only_hashes.push_back(h);
                }
                *end = saved;
                if (!saved)
                    break;
                tok = end + 1;
            }
        }
        else if (_stricmp(key, "trace_trigger") == 0)
        {
            if (val[0] == '0')
            {
                g_trigger_enabled = false;
                g_triggered.store(true, std::memory_order_release);
            }
        }
        else if (_stricmp(key, "trace_heavy_uses") == 0)
        {
            int v = atoi(val);
            if (v > 0)
                g_heavy_list_use_trigger = (size_t)v;
        }
        else if (_stricmp(key, "exec_log_limit") == 0)
        {
            long long v = _atoi64(val);
            if (v >= 0)
                g_exec_logs_remaining.store(v);
        }
        else if (_stricmp(key, "dump_shaders") == 0)
        {
            g_dump_shaders = (val[0] != '0');
        }
        else if (_stricmp(key, "inject") == 0)
        {
            g_inject_enabled = (val[0] != '0');
            if (g_inject_enabled && g_inject_remaining.load() == 0)
                g_inject_remaining.store(3);
        }
        else if (_stricmp(key, "inject_limit") == 0)
        {
            long long v = _atoi64(val);
            if (v >= 0)
                g_inject_remaining.store(v);
        }
        else if (_stricmp(key, "diag") == 0)
        {
            g_diag_enabled = (val[0] != '0');
        }
        else if (_stricmp(key, "diag_test") == 0)
        {
            g_diag_test_mode = (val[0] != '0');
        }
        else if (_stricmp(key, "diag_max_frames") == 0)
        {
            int v = atoi(val);
            if (v > 0)
                g_diag_max_frames = (uint32_t)v;
        }
        else if (_stricmp(key, "diag_max_events") == 0)
        {
            int v = atoi(val);
            if (v > 0)
                g_diag_max_events = (uint32_t)v;
        }
        else if (_stricmp(key, "diag_shadow_events") == 0)
        {
            int v = atoi(val);
            if (v >= 0)
                g_diag_shadow_events = (uint32_t)v;
        }
        else if (_stricmp(key, "diag_water_events") == 0)
        {
            int v = atoi(val);
            if (v >= 0)
                g_diag_water_events = (uint32_t)v;
        }
        else if (_stricmp(key, "diag_delim_vs") == 0)
        {
            unsigned long long v = _strtoui64(val, nullptr, 16);
            if (v)
                g_diag_delim_vs = (uint64_t)v;
        }
        else if (_stricmp(key, "diag_delim_ps") == 0)
        {
            unsigned long long v = _strtoui64(val, nullptr, 16);
            if (v)
                g_diag_delim_ps = (uint64_t)v;
        }
        else if (_stricmp(key, "lod_mode") == 0)
        {
            int v = atoi(val);
            if (v < 0)
                v = 0;
            if (v > 2)
                v = 2;
            g_lod_mode_value = v;
        }
        else if (_stricmp(key, "lod_generic") == 0)
        {
            g_lod_generic_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "lod_discover") == 0)
        {
            g_lod_discover_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "lod_stacks") == 0)
        {
            g_lod_stacks_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "lod_matdisc") == 0)
        {
            g_lod_matdisc_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "lod_place") == 0)
        {
            g_lod_place_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "lod_auto") == 0)
        {
            g_lod_auto_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "engine_probe") == 0)
        {
            g_engine_probe_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "engine_lod_override") == 0)
        {
            int v = atoi(val);
            if (v < 0)
                v = 0;
            if (v > 4)
                v = 4;
            g_engine_lod_override_value = v;
        }
        else if (_stricmp(key, "engine_lod_scale") == 0)
        {
            float v = (float)atof(val);
            if (!(v >= 1.0f))
                v = 0.0f;
            if (v > 1000.0f)
                v = 1000.0f;
            g_engine_lod_scale_value = v;
        }
        else if (_stricmp(key, "engine_lod_watch") == 0)
        {
            g_engine_lod_watch_value = (atoi(val) != 0) ? 1 : 0;
        }
        else if (_stricmp(key, "model_quality_floor") == 0)
        {
            int v = atoi(val);
            if (v < 0)
                v = 0;
            if (v > 3)
                v = 3;
            g_model_quality_floor_value = v;
        }
        // ---- config sweep overrides (developer diagnostics; default off) ----
        else if (_stricmp(key, "cfg_preset_id") == 0)
            g_cfg_sweep.preset_id = atoi(val);
        else if (_stricmp(key, "cfg_model_quality_id") == 0)
            g_cfg_sweep.model_quality_id = atoi(val);
        else if (_stricmp(key, "cfg_texture_filtering_id") == 0)
            g_cfg_sweep.texture_filtering_id = atoi(val);
        else if (_stricmp(key, "cfg_shadow_quality_id") == 0)
            g_cfg_sweep.shadow_quality_id = atoi(val);
        else if (_stricmp(key, "cfg_reflection_quality_id") == 0)
            g_cfg_sweep.reflection_quality_id = atoi(val);
        else if (_stricmp(key, "cfg_gi_id") == 0)
            g_cfg_sweep.gi_id = atoi(val);
        else if (_stricmp(key, "cfg_cloud_quality_id") == 0)
            g_cfg_sweep.cloud_quality_id = atoi(val);
        else if (_stricmp(key, "cfg_particle_visible_id") == 0)
            g_cfg_sweep.particle_visible_id = atoi(val);
        else if (_stricmp(key, "cfg_procedural_density_id") == 0)
            g_cfg_sweep.procedural_density_id = atoi(val);
        else if (_stricmp(key, "cfg_enable_hdr") == 0)
            g_cfg_sweep.enable_hdr = atoi(val);
        else if (_stricmp(key, "cfg_enable_dof") == 0)
            g_cfg_sweep.enable_dof = atoi(val);
        else if (_stricmp(key, "cfg_enable_motion_blur") == 0)
            g_cfg_sweep.enable_motion_blur = atoi(val);
        else if (_stricmp(key, "cfg_enable_ao") == 0)
            g_cfg_sweep.enable_ao = atoi(val);
        else if (_stricmp(key, "cfg_rlr_sample_scale") == 0)
            g_cfg_sweep.rlr_sample_scale = (float)atof(val);
        else if (_stricmp(key, "cfg_shadow_clip_scale") == 0)
            g_cfg_sweep.shadow_clip_scale = (float)atof(val);
        else if (_stricmp(key, "cfg_field_clip_scale") == 0)
            g_cfg_sweep.field_clip_scale = (float)atof(val);
        else if (_stricmp(key, "cfg_field_lod_scale") == 0)
            g_cfg_sweep.field_lod_scale = (float)atof(val);
        else if (_stricmp(key, "wmesh") == 0)
        {
            g_wmesh_enabled = (val[0] != '0');
        }
        else if (_stricmp(key, "wmesh_any") == 0)
        {
            g_wmesh_accept_any = (val[0] != '0');
        }
        else if (_stricmp(key, "wmesh_max") == 0)
        {
            int v = atoi(val);
            if (v > 0)
                g_wmesh_max_captures = (uint32_t)v;
        }
        else if (_stricmp(key, "wmesh_max_vb") == 0)
        {
            int v = atoi(val);
            if (v > 4096)
                g_wmesh_max_vb_bytes = (uint32_t)v;
        }
        else if (_stricmp(key, "wmesh_mirror_mb") == 0)
        {
            int v = atoi(val);
            if (v >= 0)
                g_wmesh_mirror_mb = (uint32_t)v;
        }
        else if (_stricmp(key, "wmesh_gpu") == 0)
        {
            g_wmesh_gpu_readback = (val[0] != '0');
        }
    }
    fclose(f);
    Trace("config: %ls trace_trigger_only=%zu heavy=%zu exec_limit=%lld inject=%d inject_limit=%lld dump=%d diag=%d diag_max_frames=%u diag_max_events=%u diag_shadow_events=%u diag_water_events=%u diag_test=%d wmesh=%d wmesh_max=%u wmesh_max_vb=%u wmesh_mirror_mb=%u wmesh_gpu=%d lod_mode=%d lod_generic=%d lod_discover=%d lod_stacks=%d lod_matdisc=%d lod_place=%d lod_auto=%d engine_probe=%d engine_lod_override=%d engine_lod_scale=%.2f engine_lod_watch=%d model_quality_floor=%d cfg_preset=%d cfg_model=%d cfg_texfilter=%d cfg_shadow=%d cfg_refl=%d cfg_gi=%d cfg_cloud=%d cfg_particles=%d cfg_density=%d cfg_hdr=%d cfg_dof=%d cfg_mblur=%d cfg_ao=%d cfg_rlr=%.2f cfg_shadowclip=%.2f cfg_fieldclip=%.2f cfg_fieldlod=%.2f",
          path, g_trigger_only_hashes.size(), g_heavy_list_use_trigger,
          (long long)g_exec_logs_remaining.load(), g_inject_enabled ? 1 : 0,
          (long long)g_inject_remaining.load(), g_dump_shaders ? 1 : 0,
          g_diag_enabled ? 1 : 0, g_diag_max_frames, g_diag_max_events,
          g_diag_shadow_events, g_diag_water_events, g_diag_test_mode ? 1 : 0,
          g_wmesh_enabled ? 1 : 0, g_wmesh_max_captures, g_wmesh_max_vb_bytes,
          g_wmesh_mirror_mb, g_wmesh_gpu_readback ? 1 : 0, g_lod_mode_value,
          g_lod_generic_value, g_lod_discover_value, g_lod_stacks_value, g_lod_matdisc_value, g_lod_place_value,
          g_lod_auto_value, g_engine_probe_value, g_engine_lod_override_value, g_engine_lod_scale_value,
          g_engine_lod_watch_value, g_model_quality_floor_value,
          g_cfg_sweep.preset_id, g_cfg_sweep.model_quality_id, g_cfg_sweep.texture_filtering_id,
          g_cfg_sweep.shadow_quality_id, g_cfg_sweep.reflection_quality_id, g_cfg_sweep.gi_id,
          g_cfg_sweep.cloud_quality_id, g_cfg_sweep.particle_visible_id, g_cfg_sweep.procedural_density_id,
          g_cfg_sweep.enable_hdr, g_cfg_sweep.enable_dof, g_cfg_sweep.enable_motion_blur, g_cfg_sweep.enable_ao,
          g_cfg_sweep.rlr_sample_scale, g_cfg_sweep.shadow_clip_scale, g_cfg_sweep.field_clip_scale,
          g_cfg_sweep.field_lod_scale);
}

void ReadExecLogLimit()
{
    wchar_t buf[64] = {};
    DWORD n = GetEnvironmentVariableW(L"RTWH_EXEC_LOG_LIMIT", buf, (DWORD)std::size(buf));
    if (n > 0 && n < std::size(buf))
    {
        int v = _wtoi(buf);
        if (v >= 0)
            g_exec_logs_remaining.store(v);
    }

    wchar_t trig[16] = {};
    DWORD tn = GetEnvironmentVariableW(L"RTWH_TRACE_TRIGGER", trig, (DWORD)std::size(trig));
    if (tn > 0 && trig[0] == L'0')
    {
        g_trigger_enabled = false;
        g_triggered.store(true, std::memory_order_release);
    }

    wchar_t heavy[32] = {};
    DWORD hn = GetEnvironmentVariableW(L"RTWH_TRACE_HEAVY_USES", heavy, (DWORD)std::size(heavy));
    if (hn > 0 && hn < std::size(heavy))
    {
        int v = _wtoi(heavy);
        if (v > 0)
            g_heavy_list_use_trigger = (size_t)v;
    }

    wchar_t only[4096] = {};
    DWORD on = GetEnvironmentVariableW(L"RTWH_TRACE_TRIGGER_ONLY", only, (DWORD)std::size(only));
    if (on > 0 && on < std::size(only))
    {
        g_trigger_only_hashes.clear();
        wchar_t* tok = only;
        while (*tok)
        {
            wchar_t* end = tok;
            while (*end && *end != L',' && *end != L';' && *end != L' ' && *end != L'\t')
                ++end;
            wchar_t saved = *end;
            *end = 0;
            if (*tok)
            {
                unsigned long long h = _wcstoui64(tok, nullptr, 16);
                if (h)
                    g_trigger_only_hashes.push_back((uint64_t)h);
            }
            *end = saved;
            if (!saved)
                break;
            tok = end + 1;
        }
    }

    wchar_t dump[16] = {};
    DWORD dn = GetEnvironmentVariableW(L"RTWH_DUMP_SHADERS", dump, (DWORD)std::size(dump));
    if (dn > 0 && dump[0] == L'0')
        g_dump_shaders = false;

    wchar_t inj[16] = {};
    DWORD in = GetEnvironmentVariableW(L"RTWH_INJECT", inj, (DWORD)std::size(inj));
    if (in > 0 && inj[0] == L'0')
        g_inject_enabled = false;
    else if (in > 0 && inj[0] == L'1')
    {
        g_inject_enabled = true;
        if (g_inject_remaining.load() == 0)
            g_inject_remaining.store(3);
    }

    wchar_t any[16] = {};
    DWORD an = GetEnvironmentVariableW(L"RTWH_INJECT_ANY", any, (DWORD)std::size(any));
    if (an > 0 && any[0] == L'1')
        g_inject_any_draw = true;

    wchar_t lim[32] = {};
    DWORD ln = GetEnvironmentVariableW(L"RTWH_INJECT_LIMIT", lim, (DWORD)std::size(lim));
    if (ln > 0 && ln < std::size(lim))
    {
        int v = _wtoi(lim);
        if (v >= 0)
            g_inject_remaining.store(v);
    }

    wchar_t diag[16] = {};
    DWORD dg = GetEnvironmentVariableW(L"RTWH_DIAG", diag, (DWORD)std::size(diag));
    if (dg > 0)
        g_diag_enabled = (diag[0] != L'0');

    wchar_t diagt[16] = {};
    DWORD dgt = GetEnvironmentVariableW(L"RTWH_DIAG_TEST", diagt, (DWORD)std::size(diagt));
    if (dgt > 0)
        g_diag_test_mode = (diagt[0] != L'0');

    wchar_t diagf[32] = {};
    DWORD diagfn = GetEnvironmentVariableW(L"RTWH_DIAG_MAX_FRAMES", diagf, (DWORD)std::size(diagf));
    if (diagfn > 0)
    {
        int v = _wtoi(diagf);
        if (v > 0)
            g_diag_max_frames = (uint32_t)v;
    }

    wchar_t diage[32] = {};
    DWORD diagen = GetEnvironmentVariableW(L"RTWH_DIAG_MAX_EVENTS", diage, (DWORD)std::size(diage));
    if (diagen > 0)
    {
        int v = _wtoi(diage);
        if (v > 0)
            g_diag_max_events = (uint32_t)v;
    }

    wchar_t diagvs[32] = {};
    DWORD diadvn = GetEnvironmentVariableW(L"RTWH_DIAG_DELIM_VS", diagvs, (DWORD)std::size(diagvs));
    if (diadvn > 0 && diagvs[0])
    {
        unsigned long long v = _wcstoui64(diagvs, nullptr, 16);
        if (v)
            g_diag_delim_vs = (uint64_t)v;
    }

    wchar_t diagps[32] = {};
    DWORD diadpn = GetEnvironmentVariableW(L"RTWH_DIAG_DELIM_PS", diagps, (DWORD)std::size(diagps));
    if (diadpn > 0 && diagps[0])
    {
        unsigned long long v = _wcstoui64(diagps, nullptr, 16);
        if (v)
            g_diag_delim_ps = (uint64_t)v;
    }

    wchar_t wm[16] = {};
    DWORD wmn = GetEnvironmentVariableW(L"RTWH_WMESH", wm, (DWORD)std::size(wm));
    if (wmn > 0)
        g_wmesh_enabled = (wm[0] != L'0');

    wchar_t wma[16] = {};
    DWORD wman = GetEnvironmentVariableW(L"RTWH_WMESH_ANY", wma, (DWORD)std::size(wma));
    if (wman > 0)
        g_wmesh_accept_any = (wma[0] != L'0');

    wchar_t wmm[32] = {};
    DWORD wmmn = GetEnvironmentVariableW(L"RTWH_WMESH_MAX", wmm, (DWORD)std::size(wmm));
    if (wmmn > 0)
    {
        int v = _wtoi(wmm);
        if (v > 0)
            g_wmesh_max_captures = (uint32_t)v;
    }

    wchar_t wmb[32] = {};
    DWORD wmbn = GetEnvironmentVariableW(L"RTWH_WMESH_MAX_VB", wmb, (DWORD)std::size(wmb));
    if (wmbn > 0)
    {
        int v = _wtoi(wmb);
        if (v > 4096)
            g_wmesh_max_vb_bytes = (uint32_t)v;
    }

    wchar_t wmmb[32] = {};
    DWORD wmmbn = GetEnvironmentVariableW(L"RTWH_WMESH_MIRROR_MB", wmmb, (DWORD)std::size(wmmb));
    if (wmmbn > 0)
    {
        int v = _wtoi(wmmb);
        if (v >= 0)
            g_wmesh_mirror_mb = (uint32_t)v;
    }

    wchar_t wmg[16] = {};
    DWORD wmgn = GetEnvironmentVariableW(L"RTWH_WMESH_GPU", wmg, (DWORD)std::size(wmg));
    if (wmgn > 0)
        g_wmesh_gpu_readback = (wmg[0] != L'0');

    wchar_t ldm[16] = {};
    DWORD ldn = GetEnvironmentVariableW(L"RTWH_LOD_MODE", ldm, (DWORD)std::size(ldm));
    if (ldn > 0 && ldm[0])
    {
        int v = _wtoi(ldm);
        if (v < 0)
            v = 0;
        if (v > 2)
            v = 2;
        g_lod_mode_value = v;
    }

    wchar_t ldg[16] = {};
    DWORD ldgn = GetEnvironmentVariableW(L"RTWH_LOD_GENERIC", ldg, (DWORD)std::size(ldg));
    if (ldgn > 0 && ldg[0])
        g_lod_generic_value = (_wtoi(ldg) != 0) ? 1 : 0;
    wchar_t ldd[16] = {};
    DWORD lddn = GetEnvironmentVariableW(L"RTWH_LOD_DISCOVER", ldd, (DWORD)std::size(ldd));
    if (lddn > 0 && ldd[0])
        g_lod_discover_value = (_wtoi(ldd) != 0) ? 1 : 0;
    wchar_t lds[16] = {};
    DWORD ldsn = GetEnvironmentVariableW(L"RTWH_LOD_STACKS", lds, (DWORD)std::size(lds));
    if (ldsn > 0 && lds[0])
        g_lod_stacks_value = (_wtoi(lds) != 0) ? 1 : 0;
    wchar_t ldm2[16] = {};
    DWORD ldm2n = GetEnvironmentVariableW(L"RTWH_LOD_MATDISC", ldm2, (DWORD)std::size(ldm2));
    if (ldm2n > 0 && ldm2[0])
        g_lod_matdisc_value = (_wtoi(ldm2) != 0) ? 1 : 0;
    wchar_t ldp[16] = {};
    DWORD ldpn = GetEnvironmentVariableW(L"RTWH_LOD_PLACE", ldp, (DWORD)std::size(ldp));
    if (ldpn > 0 && ldp[0])
        g_lod_place_value = (_wtoi(ldp) != 0) ? 1 : 0;
    wchar_t lda[16] = {};
    DWORD ldan = GetEnvironmentVariableW(L"RTWH_LOD_AUTO", lda, (DWORD)std::size(lda));
    if (ldan > 0 && lda[0])
        g_lod_auto_value = (_wtoi(lda) != 0) ? 1 : 0;
    wchar_t epv[16] = {};
    DWORD epvn = GetEnvironmentVariableW(L"RTWH_ENGINE_PROBE", epv, (DWORD)std::size(epv));
    if (epvn > 0 && epv[0])
        g_engine_probe_value = (_wtoi(epv) != 0) ? 1 : 0;
    wchar_t elo[16] = {};
    DWORD elon = GetEnvironmentVariableW(L"RTWH_ENGINE_LOD_OVERRIDE", elo, (DWORD)std::size(elo));
    if (elon > 0 && elo[0])
    {
        int v = _wtoi(elo);
        if (v < 0)
            v = 0;
        if (v > 4)
            v = 4;
        g_engine_lod_override_value = v;
    }
    wchar_t els[32] = {};
    DWORD elsn = GetEnvironmentVariableW(L"RTWH_ENGINE_LOD_SCALE", els, (DWORD)std::size(els));
    if (elsn > 0 && els[0])
    {
        float v = (float)_wtof(els);
        if (!(v >= 1.0f))
            v = 0.0f;
        if (v > 1000.0f)
            v = 1000.0f;
        g_engine_lod_scale_value = v;
    }
    wchar_t elw[16] = {};
    DWORD elwn = GetEnvironmentVariableW(L"RTWH_ENGINE_LOD_WATCH", elw, (DWORD)std::size(elw));
    if (elwn > 0 && elw[0])
        g_engine_lod_watch_value = (_wtoi(elw) != 0) ? 1 : 0;
    wchar_t mqf[16] = {};
    DWORD mqfn = GetEnvironmentVariableW(L"RTWH_MODEL_QUALITY_FLOOR", mqf, (DWORD)std::size(mqf));
    if (mqfn > 0 && mqf[0])
    {
        int v = _wtoi(mqf);
        if (v < 0)
            v = 0;
        if (v > 3)
            v = 3;
        g_model_quality_floor_value = v;
    }
}

// Release/minimal mode: no D3D12 observer hooks at all unless a diagnostic feature explicitly asks for them.
// This keeps RTWH to just the in-engine gfx_cfg hook (no DXGI/D3D12 hook stacking with OptiScaler/ReShade).
bool NeedD3D12ObserverHooks()
{
    if (g_engine_probe_value || g_engine_lod_override_value || g_engine_lod_scale_value > 0.0f || g_engine_lod_watch_value)
        return true;
    if (g_diag_enabled || g_diag_test_mode || g_wmesh_enabled || g_wmesh_accept_any || g_wmesh_gpu_readback)
        return true;
    if (g_lod_mode_value != 0 || g_lod_generic_value || g_lod_discover_value || g_lod_stacks_value || g_lod_matdisc_value ||
        g_lod_place_value || g_lod_auto_value)
        return true;
    if (g_inject_enabled || g_dump_shaders)
        return true;
    if (g_exec_logs_remaining.load(std::memory_order_relaxed) > 0 || !g_trigger_only_hashes.empty() || !g_trigger_enabled)
        return true;
    return false;
}

} // namespace

void RtwhHooksEnsureInitialized()
{
    if (g_init_done.load(std::memory_order_acquire))
        return;
    if (g_init_started.exchange(true, std::memory_order_acq_rel))
    {
        // Another thread is initializing; wait until it completes.
        while (!g_init_done.load(std::memory_order_acquire))
            Sleep(1);
        return;
    }

    std::lock_guard<std::mutex> lock(g_init_mutex);

    wchar_t disableBuf[16] = {};
    if (GetEnvironmentVariableW(L"RTWH_DISABLE_HOOKS", disableBuf, (DWORD)std::size(disableBuf)) > 0 &&
        disableBuf[0] == L'1')
    {
        Trace("hooks disabled by RTWH_DISABLE_HOOKS=1");
        g_init_done.store(true, std::memory_order_release);
        return;
    }

    ReadConfigFile();
    ReadExecLogLimit();
    Trace("==== RTWH M1 D3D12 observer init pid=%lu trigger_only=%zu ====", GetCurrentProcessId(), g_trigger_only_hashes.size());
    {
        rtwh::MeshoptSelfTestResult mr = rtwh::MeshoptSelfTest();
        Trace("meshopt: v%d selftest ok=%d meshlets=%zu triangles=%zu radius=%.3f simplified_indices=%zu",
              mr.version, mr.ok ? 1 : 0, mr.meshlets, mr.triangles, mr.bound_radius, mr.simplified_indices);
        Trace("kgtl knowledge: roles=%zu gfx_pairs=%zu gfx_ps_fallback=%zu live_ps=%zu live_cs=%zu render_node_types=%zu texstage=%zu gbuffer_channels=%zu",
              std::size(kKgRoleNames), std::size(kKgGfxPairRoles), std::size(kKgGfxPsRoles), std::size(kKgPsRoles),
              std::size(kKgCsRoles), std::size(kKgRenderNodeTypes), std::size(kKgTexStageMeanings),
              std::size(kKgGbufferChannels));
    }

    MH_STATUS s = MH_Initialize();
    Trace("MH_Initialize -> %s (%d)", MhStatusName(s), (int)s);
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
    {
        g_init_done.store(true, std::memory_order_release);
        return;
    }
    RtwhEngineProbeSetModelQualityFloor(g_model_quality_floor_value);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_PRESET, g_cfg_sweep.preset_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_MODEL_QUALITY, g_cfg_sweep.model_quality_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_TEXTURE_FILTERING, g_cfg_sweep.texture_filtering_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_SHADOW_QUALITY, g_cfg_sweep.shadow_quality_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_REFLECTION_QUALITY, g_cfg_sweep.reflection_quality_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_GI, g_cfg_sweep.gi_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_CLOUD_QUALITY, g_cfg_sweep.cloud_quality_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_PARTICLES, g_cfg_sweep.particle_visible_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_PROCEDURAL_DENSITY, g_cfg_sweep.procedural_density_id);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_HDR, g_cfg_sweep.enable_hdr);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_DOF, g_cfg_sweep.enable_dof);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_MOTION_BLUR, g_cfg_sweep.enable_motion_blur);
    RtwhEngineProbeSetCfgSweepInt(RTWH_CFG_INT_AO, g_cfg_sweep.enable_ao);
    RtwhEngineProbeSetCfgSweepFloat(RTWH_CFG_FLOAT_RLR_SAMPLE, g_cfg_sweep.rlr_sample_scale);
    RtwhEngineProbeSetCfgSweepFloat(RTWH_CFG_FLOAT_SHADOW_CLIP, g_cfg_sweep.shadow_clip_scale);
    RtwhEngineProbeSetCfgSweepFloat(RTWH_CFG_FLOAT_FIELD_CLIP, g_cfg_sweep.field_clip_scale);
    RtwhEngineProbeSetCfgSweepFloat(RTWH_CFG_FLOAT_FIELD_LOD, g_cfg_sweep.field_lod_scale);
    RtwhEngineProbeInit(Trace, g_engine_probe_value);
    RtwhEngineProbeSetLodOverride(g_engine_lod_override_value);
    RtwhEngineProbeSetLodScale(g_engine_lod_scale_value);
    RtwhEngineProbeSetLodWatch(g_engine_lod_watch_value);

    if (!NeedD3D12ObserverHooks())
    {
        Trace("rtwh: minimal mode: DXGI forward + engine config hook only (no D3D12 hooks)");
        g_init_done.store(true, std::memory_order_release);
        return;
    }
    Trace("rtwh: observer mode: diagnostics enabled -> installing D3D12 hooks");

    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, (UINT)std::size(sysDir));
    wchar_t d3d12Path[MAX_PATH + 32] = {};
    swprintf_s(d3d12Path, L"%s\\d3d12.dll", sysDir);
    HMODULE d3d12 = LoadLibraryW(d3d12Path);
    if (!d3d12)
    {
        Trace("failed to load %ls err=%lu", d3d12Path, GetLastError());
        g_init_done.store(true, std::memory_order_release);
        return;
    }

    FARPROC createDevice = GetProcAddress(d3d12, "D3D12CreateDevice");
    Trace("d3d12=%ls D3D12CreateDevice=%p", d3d12Path, reinterpret_cast<void*>(createDevice));
    if (createDevice)
    {
        void* orig = nullptr;
        if (InstallOne(reinterpret_cast<void*>(createDevice), reinterpret_cast<void*>(&Hook_D3D12CreateDevice), &orig, "d3d12!D3D12CreateDevice"))
            g_origCreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(orig);
    }

    g_init_done.store(true, std::memory_order_release);
}
