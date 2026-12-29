// RTWH M2.7: CPU-side descriptor/constant-buffer bridge for LOD replay.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include "rtwh_lod_cb.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace rtwh {

struct DescCacheEnt
{
    uint32_t slot = 0;
    uint32_t count = 0;
};

struct LodCbGen {
    uint32_t index = 0;
    bool index_set = false;
    bool in_use = false;
    bool closed = false;
    bool pending_fence = false;
    UINT64 fence_value = 0;
    uint32_t desc_used = 0;
    uint32_t sampler_used = 0;
    uint32_t ring_used = 0;
    std::vector<void*> lists;
    std::unordered_map<uint64_t, std::vector<DescCacheEnt>> desc_cache;    // cbuffer/srv dedupe per generation
    std::unordered_map<uint64_t, std::vector<DescCacheEnt>> sampler_cache; // sampler dedupe per generation
};

namespace {

// NOTE: D3D12 limits a sampler descriptor heap to 2048 descriptors. 4 generations x 512 samplers = 2048.
// Sampler tables are deduplicated by content WITHIN each generation (frame): repeated proxy hits and
// several families sharing detailed snapshots reuse the same slots, while the per-generation budget
// resets on fence recycle so a long session can never permanently exhaust the pool (run 26 bug: a
// persistent sampler pool filled after ~5400 frames as refreshed snapshots produced new table bytes,
// after which every tree replay fell back sampler_table_copy).
constexpr uint32_t kGenCount = 4;
constexpr uint32_t kGenDescCap = 8192;         // CBV/SRV/UAV descriptors per generation (frame)
constexpr uint32_t kGenSamplerCap = 512;       // sampler descriptors per generation (frame)
constexpr uint32_t kGenRingCap = 128 * 1024;   // upload bytes per generation
constexpr uint32_t kOwnDescTotal = kGenCount * kGenDescCap;       // 32768 descriptors (1 MB)
constexpr uint32_t kOwnSamplerTotal = kGenCount * kGenSamplerCap; // 2048 samplers (D3D12 max)
constexpr uint32_t kRingTotal = kGenCount * kGenRingCap;          // 512 KiB upload ring

struct RawRes {
    ID3D12Resource* res = nullptr;
    uint64_t va = 0;
    uint64_t size = 0;
};

struct MappableRes {
    ID3D12Resource* res = nullptr;
    uint64_t va = 0;
    uint64_t size = 0;
    uint8_t* cpu = nullptr;
};

struct HeapRec {
    ID3D12DescriptorHeap* heap = nullptr;
    bool sampler = false;
    SIZE_T cpu_base = 0;
    uint64_t gpu_base = 0;
    uint32_t count = 0;
    uint32_t inc = 0;
};

struct RootSigTables {
    bool valid = false;
    std::vector<uint8_t> is_table;
    std::vector<uint8_t> vis;
    std::vector<uint32_t> sizes;
};

struct CbvRec {
    uint64_t va = 0;
    uint32_t size = 0;
};

std::recursive_mutex g_mu;
ID3D12Device* g_device = nullptr;
std::map<uint64_t, RawRes> g_by_va;
std::vector<MappableRes> g_mappable;
uint64_t g_mappable_total = 0;
std::vector<HeapRec> g_heaps;
std::unordered_map<ID3D12RootSignature*, RootSigTables> g_rs_tables;
std::unordered_map<SIZE_T, CbvRec> g_cbv; // CPU descriptor address -> CBV binding
uint32_t g_dev_cbv_inc = 0;
uint32_t g_dev_sampler_inc = 0;

bool g_own_ready = false;
ID3D12DescriptorHeap* g_own_heap = nullptr;
SIZE_T g_own_cpu = 0;
uint64_t g_own_gpu = 0;
uint32_t g_inc = 0;
ID3D12DescriptorHeap* g_own_sampler_heap = nullptr;
SIZE_T g_own_sampler_cpu = 0;
uint64_t g_own_sampler_gpu = 0;
uint32_t g_sampler_inc = 0;
ID3D12Resource* g_ring = nullptr;
uint8_t* g_ring_cpu = nullptr;
uint64_t g_ring_gpu = 0;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fence_signal = 0;

LodCbGen g_gens[kGenCount];
LodCbGen* g_current_gen = nullptr;

uint32_t DevCbvIncLocked()
{
    if (!g_dev_cbv_inc && g_device)
        g_dev_cbv_inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return g_dev_cbv_inc;
}

uint32_t DevSamplerIncLocked()
{
    if (!g_dev_sampler_inc && g_device)
        g_dev_sampler_inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    return g_dev_sampler_inc;
}

bool EnsureOwnResourcesLocked()
{
    if (g_own_ready)
        return true;
    if (!g_device)
        return false;
    g_dev_cbv_inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dev_sampler_inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if (g_dev_cbv_inc != 32 || g_dev_sampler_inc == 0)
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kOwnDescTotal;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    HRESULT hr = g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_own_heap));
    if (FAILED(hr) || !g_own_heap)
        return false;
    g_inc = g_dev_cbv_inc;
    g_own_cpu = g_own_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    g_own_gpu = g_own_heap->GetGPUDescriptorHandleForHeapStart().ptr;

    D3D12_DESCRIPTOR_HEAP_DESC sd = {};
    sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sd.NumDescriptors = kOwnSamplerTotal;
    sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_own_sampler_heap));
    if (FAILED(hr) || !g_own_sampler_heap)
    {
        g_own_heap->Release();
        g_own_heap = nullptr;
        return false;
    }
    g_sampler_inc = g_dev_sampler_inc;
    g_own_sampler_cpu = g_own_sampler_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    g_own_sampler_gpu = g_own_sampler_heap->GetGPUDescriptorHandleForHeapStart().ptr;

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = kRingTotal;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                           nullptr, IID_PPV_ARGS(&g_ring));
    if (FAILED(hr) || !g_ring)
    {
        g_own_sampler_heap->Release();
        g_own_sampler_heap = nullptr;
        g_own_heap->Release();
        g_own_heap = nullptr;
        return false;
    }
    D3D12_RANGE rr = {0, 0};
    void* p = nullptr;
    hr = g_ring->Map(0, &rr, &p);
    if (FAILED(hr) || !p)
    {
        g_ring->Release();
        g_ring = nullptr;
        g_own_sampler_heap->Release();
        g_own_sampler_heap = nullptr;
        g_own_heap->Release();
        g_own_heap = nullptr;
        return false;
    }
    g_ring_cpu = static_cast<uint8_t*>(p);
    g_ring_gpu = g_ring->GetGPUVirtualAddress();

    hr = g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    if (FAILED(hr) || !g_fence)
    {
        g_ring->Unmap(0, nullptr);
        g_ring_cpu = nullptr;
        g_ring->Release();
        g_ring = nullptr;
        g_own_sampler_heap->Release();
        g_own_sampler_heap = nullptr;
        g_own_heap->Release();
        g_own_heap = nullptr;
        return false;
    }
    g_own_ready = true;
    return true;
}

void EnsureGenIndexLocked()
{
    for (uint32_t i = 0; i < kGenCount; ++i)
    {
        if (!g_gens[i].index_set)
        {
            g_gens[i].index = i;
            g_gens[i].index_set = true;
        }
    }
}

void NoteCopyOneLocked(SIZE_T dst, SIZE_T src)
{
    auto it = g_cbv.find(src);
    if (it != g_cbv.end())
    {
        if (g_cbv.size() > (1u << 20))
            return;
        g_cbv[dst] = it->second;
    }
    else
    {
        auto dit = g_cbv.find(dst);
        if (dit != g_cbv.end())
            g_cbv.erase(dit);
    }
}

} // namespace

void LodCbInit(ID3D12Device* device)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    g_device = device;
    EnsureGenIndexLocked();
}

void LodCbTrackResource(ID3D12Resource* res)
{
    if (!res)
        return;
    D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return;
    uint64_t size = d.Width;
    if (size < 4096)
        return;
    uint64_t va = res->GetGPUVirtualAddress();
    if (!va)
        return;

    std::lock_guard<std::recursive_mutex> lock(g_mu);
    // Drop any stale entries overlapping the new allocation (VA reuse).
    for (auto it = g_by_va.lower_bound(va); it != g_by_va.end();)
    {
        if (it->first >= va + size)
            break;
        auto victim = it++;
        if (victim->second.va >= va && victim->second.va + victim->second.size > va)
            g_by_va.erase(victim);
    }
    if (g_by_va.size() < 262144)
        g_by_va[va] = RawRes{res, va, size};

    // NOTE: do NOT Map()/AddRef() large upload buffers here. Pinning every >=16 MB upload buffer that
    // the engine creates during loading kept up to ~1.5 GB of staging memory alive and starved the
    // game's own allocations at map load. Buffers are mapped lazily in LodCbReadVa only when a CBV
    // actually resolves into them (i.e. the constant-buffer arena), and at most a few are kept.
}

bool LodCbFindBuffer(uint64_t va, ID3D12Resource** outRes, uint64_t* outSizeFromVa)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    auto it = g_by_va.upper_bound(va);
    if (it == g_by_va.begin())
        return false;
    --it;
    const RawRes& r = it->second;
    if (va >= r.va && va < r.va + r.size)
    {
        if (outRes)
        {
            // AddRef while holding the registry lock so a concurrent engine thread cannot release the
            // resource between lookup and the caller's pin (run 31 crash: PinGeometry read a zeroed
            // vtable on a resource freed in that window during heavy proactive snapshotting). Also
            // reject obviously dead/released entries whose vtable pointer was cleared.
            void* vtbl = *reinterpret_cast<void* const*>(r.res);
            if (!vtbl)
                return false;
            r.res->AddRef();
            *outRes = r.res;
        }
        if (outSizeFromVa)
            *outSizeFromVa = r.va + r.size - va;
        return true;
    }
    return false;
}

void LodCbTrackRootSignature(ID3D12RootSignature* rs, UINT numParams, const D3D12_ROOT_PARAMETER* params)
{
    if (!rs)
        return;
    RootSigTables t;
    t.valid = true;
    t.is_table.assign(numParams, 0);
    t.vis.assign(numParams, 0);
    t.sizes.assign(numParams, 0);
    for (UINT i = 0; i < numParams; ++i)
    {
        if (!params)
            continue;
        t.vis[i] = static_cast<uint8_t>(params[i].ShaderVisibility);
        if (params[i].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            continue;
        t.is_table[i] = 1;
        const D3D12_ROOT_DESCRIPTOR_TABLE& dt = params[i].DescriptorTable;
        uint64_t total = 0;
        bool bad = (dt.NumDescriptorRanges == 0 || dt.pDescriptorRanges == nullptr);
        for (UINT r = 0; !bad && r < dt.NumDescriptorRanges; ++r)
        {
            UINT n = dt.pDescriptorRanges[r].NumDescriptors;
            if (n == UINT_MAX)
            {
                bad = true;
                break;
            }
            total += n;
            if (total > 4096)
                bad = true;
        }
        t.sizes[i] = bad ? 0 : static_cast<uint32_t>(total);
    }
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (g_rs_tables.size() < 4096 || g_rs_tables.count(rs))
        g_rs_tables[rs] = std::move(t);
}

bool LodCbRootTableInfo(ID3D12RootSignature* rs, UINT rootParam, bool* isTable, uint32_t* tableSize)
{
    if (isTable)
        *isTable = false;
    if (tableSize)
        *tableSize = 0;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    auto it = g_rs_tables.find(rs);
    if (it == g_rs_tables.end() || !it->second.valid)
        return false;
    if (rootParam >= it->second.is_table.size())
        return false;
    if (isTable)
        *isTable = it->second.is_table[rootParam] != 0;
    if (tableSize)
        *tableSize = it->second.sizes[rootParam];
    return true;
}

bool LodCbRootFirstTableForVisibility(ID3D12RootSignature* rs, uint32_t visibility, uint32_t* outArg, uint32_t* outCount)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    auto it = g_rs_tables.find(rs);
    if (it == g_rs_tables.end() || !it->second.valid)
        return false;
    const RootSigTables& t = it->second;
    for (UINT i = 0; i < t.is_table.size(); ++i)
    {
        if (t.is_table[i] && i < t.vis.size() && t.vis[i] == visibility && i < t.sizes.size() && t.sizes[i] > 0)
        {
            if (outArg)
                *outArg = i;
            if (outCount)
                *outCount = t.sizes[i];
            return true;
        }
    }
    return false;
}

bool LodCbRootParamVisibility(ID3D12RootSignature* rs, UINT rootParam, uint8_t* outVis)
{
    if (outVis)
        *outVis = 0;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    auto it = g_rs_tables.find(rs);
    if (it == g_rs_tables.end() || !it->second.valid || rootParam >= it->second.vis.size())
        return false;
    if (outVis)
        *outVis = it->second.vis[rootParam];
    return true;
}

void LodCbNoteHeaps(UINT count, ID3D12DescriptorHeap* const* heaps)
{
    if (!count || !heaps)
        return;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!g_device)
        return;
    for (UINT i = 0; i < count && i < 4; ++i)
    {
        ID3D12DescriptorHeap* h = heaps[i];
        if (!h)
            continue;
        bool known = false;
        for (const HeapRec& r : g_heaps)
        {
            if (r.heap == h)
            {
                known = true;
                break;
            }
        }
        if (known || g_heaps.size() >= 64)
            continue;
        D3D12_DESCRIPTOR_HEAP_DESC hd = h->GetDesc();
        if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0)
            continue;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = h->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = h->GetGPUDescriptorHandleForHeapStart();
        HeapRec r;
        r.heap = h;
        r.sampler = (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        r.cpu_base = cpu.ptr;
        r.gpu_base = gpu.ptr;
        r.count = hd.NumDescriptors;
        r.inc = g_device->GetDescriptorHandleIncrementSize(hd.Type);
        if (r.count == 0 || r.inc == 0 || r.gpu_base == 0 || r.cpu_base == 0)
            continue;
        g_heaps.push_back(r);
    }
}

bool LodCbIsSamplerHeap(ID3D12DescriptorHeap* heap)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const HeapRec& r : g_heaps)
        if (r.heap == heap)
            return r.sampler;
    return false;
}

bool LodCbClassifyHandle(uint64_t handle, bool* isSampler, uint32_t* availCount)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const HeapRec& r : g_heaps)
    {
        uint64_t end = r.gpu_base + uint64_t(r.count) * r.inc;
        if (handle >= r.gpu_base && handle < end)
        {
            if (isSampler)
                *isSampler = r.sampler;
            if (availCount)
                *availCount = static_cast<uint32_t>((end - handle) / r.inc);
            return true;
        }
    }
    return false;
}

bool LodCbReadCbv(uint64_t handle, uint64_t* outVa, uint32_t* outSizeField, uint8_t outDesc32[32])
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const HeapRec& r : g_heaps)
    {
        if (r.sampler)
            continue;
        uint64_t end = r.gpu_base + uint64_t(r.count) * r.inc;
        if (handle < r.gpu_base || handle >= end)
            continue;
        uint64_t off = handle - r.gpu_base;
        if (off % r.inc != 0)
            return false;
        uint32_t idx = static_cast<uint32_t>(off / r.inc);
        const uint8_t* desc = reinterpret_cast<const uint8_t*>(r.cpu_base + SIZE_T(idx) * r.inc);
        if (r.inc < 32)
            return false;
        if (outDesc32)
            std::memcpy(outDesc32, desc, 32);
        uint64_t va = 0;
        uint32_t sz = 0;
        std::memcpy(&va, desc, 8);
        std::memcpy(&sz, desc + 8, 4);
        if (outVa)
            *outVa = va;
        if (outSizeField)
            *outSizeField = sz;
        return true;
    }
    return false;
}

void LodCbNoteCbv(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc)
{
    if (!dest.ptr)
        return;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!desc || !desc->BufferLocation || !desc->SizeInBytes)
    {
        g_cbv.erase(dest.ptr);
        return;
    }
    if (g_cbv.size() > (1u << 20))
        g_cbv.clear();
    g_cbv[dest.ptr] = CbvRec{desc->BufferLocation, desc->SizeInBytes};
}

void LodCbNoteCopyDescriptorsSimple(UINT num, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                    D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || num == 0 || num > 8192)
        return;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    uint32_t inc = DevCbvIncLocked();
    if (!inc)
        return;
    for (UINT i = 0; i < num; ++i)
        NoteCopyOneLocked(dst.ptr + SIZE_T(i) * inc, src.ptr + SIZE_T(i) * inc);
}

void LodCbNoteCopyDescriptors(UINT numDstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts, const UINT* dstSizes,
                              UINT numSrcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts, const UINT* srcSizes,
                              D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !numDstRanges || !numSrcRanges || !dstStarts || !srcStarts)
        return;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    uint32_t inc = DevCbvIncLocked();
    if (!inc)
        return;
    std::vector<SIZE_T> dstAddrs, srcAddrs;
    for (UINT r = 0; r < numDstRanges && dstAddrs.size() < 8192; ++r)
    {
        UINT n = dstSizes ? dstSizes[r] : 1;
        if (n > 8192)
            break;
        for (UINT i = 0; i < n && dstAddrs.size() < 8192; ++i)
            dstAddrs.push_back(dstStarts[r].ptr + SIZE_T(i) * inc);
    }
    for (UINT r = 0; r < numSrcRanges && srcAddrs.size() < 8192; ++r)
    {
        UINT n = srcSizes ? srcSizes[r] : 1;
        if (n > 8192)
            break;
        for (UINT i = 0; i < n && srcAddrs.size() < 8192; ++i)
            srcAddrs.push_back(srcStarts[r].ptr + SIZE_T(i) * inc);
    }
    size_t n = dstAddrs.size() < srcAddrs.size() ? dstAddrs.size() : srcAddrs.size();
    for (size_t i = 0; i < n; ++i)
        NoteCopyOneLocked(dstAddrs[i], srcAddrs[i]);
}

bool LodCbResolveCbv(uint64_t handle, uint64_t* outVa, uint32_t* outSize)
{
    if (outVa)
        *outVa = 0;
    if (outSize)
        *outSize = 0;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const HeapRec& r : g_heaps)
    {
        if (r.sampler)
            continue;
        uint64_t end = r.gpu_base + uint64_t(r.count) * r.inc;
        if (handle < r.gpu_base || handle >= end)
            continue;
        uint64_t off = handle - r.gpu_base;
        if (off % r.inc != 0)
            return false;
        SIZE_T cpu_addr = r.cpu_base + SIZE_T(off);
        auto it = g_cbv.find(cpu_addr);
        if (it == g_cbv.end())
            return false;
        if (outVa)
            *outVa = it->second.va;
        if (outSize)
            *outSize = it->second.size;
        return true;
    }
    return false;
}

bool LodCbReadTableRaw(uint64_t handle, uint32_t count, uint8_t* out, bool* outIsSampler, uint32_t* outInc)
{
    if (!count || !out || count > 256)
        return false;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const HeapRec& r : g_heaps)
    {
        uint64_t end = r.gpu_base + uint64_t(r.count) * r.inc;
        if (handle < r.gpu_base || handle >= end)
            continue;
        uint64_t off = handle - r.gpu_base;
        if (off % r.inc != 0)
            return false;
        uint32_t idx = static_cast<uint32_t>(off / r.inc);
        if (idx + count > r.count)
            return false;
        if (r.inc > 64)
            return false;
        std::memcpy(out, reinterpret_cast<const void*>(r.cpu_base + SIZE_T(idx) * r.inc), SIZE_T(count) * r.inc);
        if (outIsSampler)
            *outIsSampler = r.sampler;
        if (outInc)
            *outInc = r.inc;
        return true;
    }
    return false;
}

bool LodCbReadVa(uint64_t va, uint8_t* out, uint32_t len)
{
    if (!va || !out || !len)
        return false;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    for (const MappableRes& r : g_mappable)
    {
        if (va >= r.va && va + len <= r.va + r.size && r.cpu)
        {
            std::memcpy(out, r.cpu + (va - r.va), len);
            return true;
        }
    }
    // Lazy map: find the tracked buffer that contains this VA and try to Map() it once.
    auto it = g_by_va.upper_bound(va);
    if (it == g_by_va.begin())
        return false;
    --it;
    const RawRes& raw = it->second;
    if (raw.va > va || va + len > raw.va + raw.size || !raw.res)
        return false;
    for (const MappableRes& m : g_mappable)
        if (m.va == raw.va)
            return false; // already tried/failed
    void* p = nullptr;
    D3D12_RANGE rr = {0, 0};
    if (FAILED(raw.res->Map(0, &rr, &p)) || !p)
        return false;
    // Keep only a few CB arenas pinned (they are the only buffers ever read through this path).
    while (!g_mappable.empty() && (g_mappable.size() >= 8 || g_mappable_total + raw.size > (768ull << 20)))
    {
        g_mappable_total -= g_mappable.front().size;
        g_mappable.front().res->Release();
        g_mappable.erase(g_mappable.begin());
    }
    raw.res->AddRef();
    g_mappable.push_back(MappableRes{raw.res, raw.va, raw.size, static_cast<uint8_t*>(p)});
    g_mappable_total += raw.size;
    std::memcpy(out, static_cast<uint8_t*>(p) + (va - raw.va), len);
    return true;
}

bool LodCbOwnHeapReady()
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    return g_own_ready;
}

ID3D12DescriptorHeap* LodCbOwnHeap()
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    return g_own_heap;
}

ID3D12DescriptorHeap* LodCbOwnSamplerHeap()
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    return g_own_sampler_heap;
}

LodCbGen* LodCbAcquireGen(ID3D12GraphicsCommandList* cmd)
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!EnsureOwnResourcesLocked())
        return nullptr;
    auto touch = [cmd](LodCbGen* g) {
        if (g && cmd)
        {
            void* l = static_cast<void*>(cmd);
            if (std::find(g->lists.begin(), g->lists.end(), l) == g->lists.end())
                g->lists.push_back(l);
        }
    };
    if (g_current_gen && !g_current_gen->closed)
    {
        touch(g_current_gen);
        return g_current_gen;
    }
    UINT64 completed = g_fence ? g_fence->GetCompletedValue() : 0;
    for (uint32_t i = 0; i < kGenCount; ++i)
    {
        LodCbGen& g = g_gens[i];
        if (g.in_use && g.closed && g.fence_value != 0 && completed >= g.fence_value)
            g.in_use = false;
        if (!g.in_use)
        {
            g.in_use = true;
            g.closed = false;
            g.pending_fence = false;
            g.fence_value = 0;
            g.desc_used = 0;
            g.sampler_used = 0;
            g.ring_used = 0;
            g.lists.clear();
            g.desc_cache.clear();
            g.sampler_cache.clear();
            touch(&g);
            g_current_gen = &g;
            return &g;
        }
    }
    return nullptr;
}

void LodCbEndFrame()
{
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (g_current_gen)
    {
        g_current_gen->closed = true;
        g_current_gen = nullptr;
    }
}

void LodCbOnQueueExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    if (!queue || !count || !lists)
        return;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!g_own_ready || !g_fence)
        return;
    bool matched = false;
    for (LodCbGen& g : g_gens)
    {
        g.pending_fence = false;
        if (!g.in_use || g.fence_value != 0 || g.lists.empty())
            continue;
        size_t before = g.lists.size();
        for (UINT i = 0; i < count; ++i)
        {
            void* l = const_cast<void*>(static_cast<const void*>(lists[i]));
            auto it = std::find(g.lists.begin(), g.lists.end(), l);
            if (it != g.lists.end())
                g.lists.erase(it);
        }
        if (g.lists.size() != before)
        {
            g.pending_fence = true;
            matched = true;
        }
    }
    if (!matched)
        return;
    g_fence_signal += 1;
    HRESULT hr = queue->Signal(g_fence, g_fence_signal);
    if (FAILED(hr))
    {
        for (LodCbGen& g : g_gens)
            g.pending_fence = false;
        return;
    }
    for (LodCbGen& g : g_gens)
    {
        if (g.pending_fence && g.lists.empty())
            g.fence_value = g_fence_signal;
        g.pending_fence = false;
    }
}

static uint64_t TableHash(const uint8_t* bytes, uint32_t byteLen, uint32_t count)
{
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i)
        {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    };
    mix(bytes, byteLen);
    mix(&count, sizeof(count));
    return h;
}

bool LodCbGenCopyTable(LodCbGen* gen, bool sampler, const uint8_t* bytes, uint32_t count,
                       D3D12_GPU_DESCRIPTOR_HANDLE* outHandle, bool cacheable)
{
    if (!gen || !bytes || !count)
        return false;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!g_own_ready)
        return false;
    if (sampler)
    {
        // Per-generation sampler slice, deduplicated by content within the generation.
        const uint32_t inc = g_sampler_inc;
        const uint32_t byteLen = count * inc;
        const uint64_t h = TableHash(bytes, byteLen, count);
        auto& vec = gen->sampler_cache[h];
        for (const DescCacheEnt& e : vec)
        {
            if (e.count == count &&
                std::memcmp(reinterpret_cast<const void*>(g_own_sampler_cpu + SIZE_T(e.slot) * inc), bytes, byteLen) == 0)
            {
                if (outHandle)
                    outHandle->ptr = g_own_sampler_gpu + uint64_t(e.slot) * inc;
                return true;
            }
        }
        if (gen->sampler_used + count > kGenSamplerCap)
            return false;
        const uint32_t slot = gen->index * kGenSamplerCap + gen->sampler_used;
        std::memcpy(reinterpret_cast<void*>(g_own_sampler_cpu + SIZE_T(slot) * inc), bytes, byteLen);
        gen->sampler_used += count;
        vec.push_back({slot, count});
        if (outHandle)
            outHandle->ptr = g_own_sampler_gpu + uint64_t(slot) * inc;
        return true;
    }
    const uint32_t inc = g_inc;
    const uint32_t byteLen = count * inc;
    if (cacheable)
    {
        const uint64_t h = TableHash(bytes, byteLen, count);
        auto& vec = gen->desc_cache[h];
        for (const DescCacheEnt& e : vec)
        {
            if (e.count == count &&
                std::memcmp(reinterpret_cast<const void*>(g_own_cpu + SIZE_T(e.slot) * inc), bytes, byteLen) == 0)
            {
                if (outHandle)
                    outHandle->ptr = g_own_gpu + uint64_t(e.slot) * inc;
                return true;
            }
        }
        if (gen->desc_used + count > kGenDescCap)
            return false;
        const uint32_t slot = gen->index * kGenDescCap + gen->desc_used;
        std::memcpy(reinterpret_cast<void*>(g_own_cpu + SIZE_T(slot) * inc), bytes, byteLen);
        gen->desc_used += count;
        vec.push_back({slot, count});
        if (outHandle)
            outHandle->ptr = g_own_gpu + uint64_t(slot) * inc;
        return true;
    }
    if (gen->desc_used + count > kGenDescCap)
        return false;
    const uint32_t slot = gen->index * kGenDescCap + gen->desc_used;
    std::memcpy(reinterpret_cast<void*>(g_own_cpu + SIZE_T(slot) * inc), bytes, byteLen);
    if (outHandle)
        outHandle->ptr = g_own_gpu + uint64_t(slot) * inc;
    gen->desc_used += count;
    return true;
}

bool LodCbGenPatchCbSlot(LodCbGen* gen, D3D12_GPU_DESCRIPTOR_HANDLE tableHandle, const uint8_t* data, uint32_t dataLen,
                         uint32_t byteWidth)
{
    if (!gen || !data || !tableHandle.ptr || (byteWidth != 256 && byteWidth != 512) || dataLen > byteWidth)
        return false;
    std::lock_guard<std::recursive_mutex> lock(g_mu);
    if (!g_own_ready)
        return false;
    if (tableHandle.ptr < g_own_gpu || tableHandle.ptr >= g_own_gpu + uint64_t(kOwnDescTotal) * g_inc)
        return false;
    uint64_t off = tableHandle.ptr - g_own_gpu;
    if (off % g_inc != 0)
        return false;
    if (gen->ring_used + byteWidth > kGenRingCap)
        return false;
    uint64_t ring_off = uint64_t(gen->index) * kGenRingCap + gen->ring_used;
    uint8_t* p = g_ring_cpu + ring_off;
    std::memset(p, 0, byteWidth);
    std::memcpy(p, data, dataLen);
    D3D12_CONSTANT_BUFFER_VIEW_DESC d = {};
    d.BufferLocation = g_ring_gpu + ring_off;
    d.SizeInBytes = byteWidth;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = {g_own_cpu + SIZE_T(off)};
    g_device->CreateConstantBufferView(&d, cpu);
    gen->ring_used += byteWidth;
    return true;
}

} // namespace rtwh
