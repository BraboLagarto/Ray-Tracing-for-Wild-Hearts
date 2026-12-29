// RTWH M2: wmesh geometry capture + meshoptimizer analysis.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#include "rtwh_wmesh.h"
#include "meshoptimizer.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rtwh {

namespace {

uint64_t Fnv1a64(const void* data, size_t len)
{
    if (!data || len == 0)
        return 0;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

const char* PosFormatName(uint32_t fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G32B32_FLOAT: return "R32G32B32_FLOAT";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    default: return "?";
    }
}

bool DecodePosition(const uint8_t* vertex, uint32_t stride, uint32_t offset, uint32_t format, float out[3])
{
    (void)stride;
    const uint8_t* p = vertex + offset;
    switch (format)
    {
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        std::memcpy(out, p, 12);
        return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    {
        uint16_t h[4];
        std::memcpy(h, p, 8);
        for (int i = 0; i < 3; ++i)
        {
            uint32_t sign = (uint32_t(h[i] & 0x8000) << 16);
            uint32_t exp = (h[i] >> 10) & 0x1F;
            uint32_t mant = h[i] & 0x3FF;
            uint32_t bits;
            if (exp == 0)
            {
                if (mant == 0)
                    bits = sign;
                else
                {
                    exp = 127 - 15 + 1;
                    while ((mant & 0x400) == 0) { mant <<= 1; --exp; }
                    mant &= 0x3FF;
                    bits = sign | (exp << 23) | (mant << 13);
                }
            }
            else if (exp == 31)
                bits = sign | 0x7F800000u | (mant << 13);
            else
                bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
            std::memcpy(&out[i], &bits, 4);
        }
        return true;
    }
    default:
        return false;
    }
}

} // namespace

bool WmeshRoleSelected(const char* role)
{
    if (!role)
        return false;
    if (std::strcmp(role, "test_any") == 0)
        return true;
    static const char* const kRoles[] = {
        "opaque_gbuffer_mrt",
        "terrain_gbuffer_mrt",
        "snow_terrain_gbuffer_mrt",
        "snow_cover_gbuffer_edit",
        "decal_gbuffer_edit",
        "sun_shadow_alpha_depth",
        "sun_shadow_depth",
        "secondary_shadow_color",
        "forward_lit_material",
        "forward_lit_translucent",
        "water_gbuffer",
    };
    for (const char* r : kRoles)
    {
        if (std::strcmp(role, r) == 0)
            return true;
    }
    return false;
}

bool WmeshAnalyzeIndexedMesh(const void* ibData, uint32_t ibBytes, uint32_t startIndex, uint32_t indexCount,
                             uint32_t indexFormat, int32_t baseVertex,
                             const void* vbData, uint32_t vbBytes, uint32_t vbStride,
                             uint32_t posOffset, uint32_t posFormat,
                             WmeshAnalyzeResult* out)
{
    if (!out)
        return false;
    *out = WmeshAnalyzeResult{};
    if (!ibData || !vbData || vbStride == 0 || vbStride < 12)
        return false;
    uint32_t isz = (indexFormat == DXGI_FORMAT_R32_UINT) ? 4 : (indexFormat == DXGI_FORMAT_R16_UINT ? 2 : 0);
    if (isz == 0 || indexCount < 3)
        return false;
    if (uint64_t(startIndex) * isz + uint64_t(indexCount) * isz > uint64_t(ibBytes) + 3)
        return false;
    uint32_t availVerts = vbBytes / vbStride;
    if (availVerts == 0 || availVerts > 4000000u)
        return false;
    if (posFormat != DXGI_FORMAT_R32G32B32_FLOAT && posFormat != DXGI_FORMAT_R32G32B32A32_FLOAT &&
        posFormat != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return false;
    uint32_t posNeed = (posFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 : 12;
    if (posOffset + posNeed > vbStride)
        return false;

    const uint8_t* ib = static_cast<const uint8_t*>(ibData);
    const uint8_t* vb = static_cast<const uint8_t*>(vbData);

    std::vector<uint32_t> idx;
    idx.reserve(indexCount / 3 * 3);
    std::vector<float> positions(size_t(availVerts) * 3, 0.0f);
    std::vector<uint8_t> decoded(availVerts, 0);
    std::vector<uint8_t> used(availVerts, 0);
    float mn[3] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    float mx[3] = {-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
    uint32_t oor = 0;

    auto read_index = [&](uint32_t i) -> int64_t {
        uint32_t raw = (isz == 2)
            ? uint32_t(reinterpret_cast<const uint16_t*>(ib + size_t(startIndex) * 2)[i])
            : reinterpret_cast<const uint32_t*>(ib + size_t(startIndex) * 4)[i];
        return int64_t(raw) + int64_t(baseVertex);
    };

    uint32_t tri_count = indexCount / 3;
    for (uint32_t t = 0; t < tri_count; ++t)
    {
        int64_t v[3];
        bool ok = true;
        for (int k = 0; k < 3; ++k)
        {
            v[k] = read_index(t * 3 + k);
            if (v[k] < 0 || uint64_t(v[k]) >= availVerts)
            {
                ++oor;
                ok = false;
                continue;
            }
            uint32_t vi = uint32_t(v[k]);
            if (!decoded[vi])
            {
                float p[3];
                if (!DecodePosition(vb + size_t(vi) * vbStride, vbStride, posOffset, posFormat, p))
                {
                    ok = false;
                    continue;
                }
                positions[size_t(vi) * 3 + 0] = p[0];
                positions[size_t(vi) * 3 + 1] = p[1];
                positions[size_t(vi) * 3 + 2] = p[2];
                decoded[vi] = 1;
                for (int c = 0; c < 3; ++c)
                {
                    mn[c] = std::min(mn[c], p[c]);
                    mx[c] = std::max(mx[c], p[c]);
                }
            }
        }
        if (ok)
        {
            for (int k = 0; k < 3; ++k)
            {
                uint32_t vi = uint32_t(v[k]);
                used[vi] = 1;
                idx.push_back(vi);
            }
            out->triangles_kept++;
        }
    }
    out->index_count = indexCount;
    out->refs_out_of_range = oor;
    if (idx.size() < 3)
        return false;

    uint32_t used_count = 0;
    for (uint32_t i = 0; i < availVerts; ++i)
        used_count += used[i] ? 1u : 0u;

    out->valid = true;
    out->vertex_count = availVerts;
    out->vertices_used = used_count;
    for (int k = 0; k < 3; ++k)
    {
        out->min_v[k] = mn[k];
        out->max_v[k] = mx[k];
        out->center[k] = 0.5f * (mn[k] + mx[k]);
    }
    float r2 = 0.0f;
    for (int k = 0; k < 3; ++k)
    {
        float d = std::max(std::fabs(mx[k] - out->center[k]), std::fabs(mn[k] - out->center[k]));
        r2 += d * d;
    }
    out->radius = std::sqrt(r2);

    // Geometry-only content hash: used vertex positions (ascending vertex order) + adjusted triangles.
    // Independent of interleaved vertex attributes and of unused vertices.
    uint64_t h = 14695981039346656037ULL;
    auto fnv = [&h](const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    };
    uint32_t first_used = availVerts;
    for (uint32_t i = 0; i < availVerts; ++i)
    {
        if (used[i])
        {
            if (first_used == availVerts)
                first_used = i;
            fnv(&positions[size_t(i) * 3], sizeof(float) * 3);
        }
    }
    for (uint32_t i = 0; i < availVerts; ++i)
    {
        if (!used[i])
            continue;
        uint32_t rel = i - first_used;
        fnv(&rel, sizeof(rel));
    }
    std::vector<uint32_t> rel_idx(idx.size());
    for (size_t i = 0; i < idx.size(); ++i)
        rel_idx[i] = idx[i] - first_used;
    fnv(rel_idx.data(), rel_idx.size() * sizeof(uint32_t));
    out->mesh_hash = h;

    // Repack used vertices into a dense position array for meshoptimizer (keeps LODs working even
    // when the VB slice has gaps / extra vertices).
    std::vector<float> dense_pos(size_t(used_count) * 3);
    std::vector<uint32_t> dense_idx(idx.size());
    {
        std::vector<uint32_t> remap(availVerts, UINT32_MAX);
        uint32_t next = 0;
        for (uint32_t i = 0; i < availVerts; ++i)
        {
            if (!used[i])
                continue;
            remap[i] = next;
            dense_pos[size_t(next) * 3 + 0] = positions[size_t(i) * 3 + 0];
            dense_pos[size_t(next) * 3 + 1] = positions[size_t(i) * 3 + 1];
            dense_pos[size_t(next) * 3 + 2] = positions[size_t(i) * 3 + 2];
            ++next;
        }
        for (size_t i = 0; i < idx.size(); ++i)
            dense_idx[i] = remap[idx[i]];
    }

    // Meshlets + bounds.
    const size_t maxV = 64, maxT = 64;
    size_t bound = meshopt_buildMeshletsBound(dense_idx.size(), maxV, maxT);
    if (bound > 0 && bound < 500000)
    {
        std::vector<meshopt_Meshlet> ml(bound);
        std::vector<unsigned int> mv(bound * maxV);
        std::vector<unsigned char> mt(bound * maxT * 3);
        size_t mc = meshopt_buildMeshlets(ml.data(), mv.data(), mt.data(), dense_idx.data(), dense_idx.size(),
                                          dense_pos.data(), used_count, sizeof(float) * 3, maxV, maxT, 0.5f);
        out->meshlets = uint32_t(mc);
        for (size_t i = 0; i < mc; ++i)
        {
            out->meshlet_vertices += ml[i].vertex_count;
            out->meshlet_triangles += ml[i].triangle_count;
        }
    }

    // Simplified LOD chain sanity check (positional simplification, 75% / 50% / 25% targets).
    if (dense_idx.size() >= 12)
    {
        static const float kRatios[3] = {0.75f, 0.5f, 0.25f};
        std::vector<unsigned int> simp(dense_idx.size());
        for (int li = 0; li < 3; ++li)
        {
            size_t target = size_t(float(dense_idx.size()) * kRatios[li]);
            target = (target / 3) * 3;
            if (target < 3)
                target = 3;
            float err = 0.0f;
            size_t sc = meshopt_simplify(simp.data(), dense_idx.data(), dense_idx.size(), dense_pos.data(), used_count,
                                         sizeof(float) * 3, target, 0.01f, 0, &err);
            out->lod_indices[li] = uint32_t(sc);
            out->lod_error[li] = err;
        }
        out->lod_count = 3;
    }
    return true;
}

namespace {
constexpr uint64_t kMinMirrorCopyBytes = 32;
constexpr uint64_t kMaxMirrorCopyBytes = 64ull << 20;
} // namespace

struct WmeshManager::Impl
{
    mutable std::recursive_mutex mtx;
    ID3D12Device* device = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fence_value = 0;

    struct Tracked { ID3D12Resource* res = nullptr; UINT64 va = 0; UINT64 width = 0; D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT; };
    std::map<UINT64, Tracked> by_va;
    std::unordered_map<void*, UINT64> ptr_va;

    bool enabled = false;
    bool gpu_readback = false;
    uint32_t max_captures = 16;
    uint32_t captures = 0;
    UINT64 max_vb_bytes = 4ull << 20;
    UINT64 max_ib_bytes = 8ull << 20;
    std::unordered_set<uint64_t> seen;
    std::unordered_map<std::string, uint32_t> role_captures;
    std::set<std::string> logged_skip;
    std::vector<std::string> deferred_logs;

    // ---- CPU mirror of engine upload copies (read-only; no GPU commands) ----
    struct MirrorChunk { uint64_t base_va = 0; uint64_t seq = 0; std::vector<uint8_t> data; };
    std::map<uint64_t, MirrorChunk> mirror; // key = chunk start VA
    std::unordered_set<uint64_t> geom_buffers; // buffer base VAs already bound as VB/IB
    uint64_t mirror_bytes = 0;
    uint64_t mirror_seq = 0;
    uint64_t mirror_budget = 192ull << 20;
    bool mirror_budget_logged = false;

    struct Pending
    {
        bool active = false, signaled = false;
        uint32_t polls = 0;
        UINT64 fence_value = 0;
        void* list = nullptr;
        uint64_t key = 0, vs = 0, ps = 0;
        std::string role;
        uint32_t ib_bytes = 0, vb_bytes = 0, vb_stride = 0, pos_offset = 0, pos_format = 0;
        uint32_t index_count = 0, index_format = 0, start_index = 0;
        int32_t base_vertex = 0;
        uint32_t instance_count = 0, start_instance = 0;
        UINT64 ib_dest = 0, vb_dest = 0;
        uint32_t vb_bound = 0;
        bool vb_truncated = false;
        ID3D12Resource* readback = nullptr;
        ID3D12Resource* vb_res = nullptr;
        ID3D12Resource* ib_res = nullptr;
    } pending;
    std::vector<IUnknown*> retired; // never released while GPU may still reference them
    WmeshStats stats;

    const Tracked* FindRes(UINT64 viewVa, UINT64* outOffset)
    {
        auto it = by_va.upper_bound(viewVa);
        if (it == by_va.begin())
            return nullptr;
        --it;
        const Tracked& t = it->second;
        if (viewVa < t.va || viewVa >= t.va + t.width)
            return nullptr;
        *outOffset = viewVa - t.va;
        return &t;
    }

    void DrainDeferred(std::vector<std::string>* outLogs)
    {
        if (outLogs)
        {
            for (const std::string& s : deferred_logs)
                outLogs->push_back(s);
        }
        deferred_logs.clear();
    }

    void Defer(const char* fmt, ...)
    {
        char buf[512];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        if (deferred_logs.size() < 64)
            deferred_logs.emplace_back(buf);
    }

    void LogSkip(std::vector<std::string>* outLogs, const char* reason, const char* role, uint64_t key, uint64_t detail)
    {
        std::string tag = std::string(reason) + ":" + (role ? role : "-");
        if (logged_skip.size() > 96 || !logged_skip.insert(tag).second)
            return;
        char buf[768];
        std::snprintf(buf, sizeof(buf),
                      "wmesh: skip reason=%s role=%s key=%016llx detail=%llu captures=%u/%u stats[draws=%llu cap=%llu an=%llu fail=%llu nores=%llu large=%llu busy=%llu budget=%llu posfmt=%llu fmt=%llu rb=%llu pend=%llu] mirror[chunks=%llu mb=%.1f copied=%llu evict=%llu bskip=%llu miss=%llu]",
                      reason, role ? role : "-", (unsigned long long)key, (unsigned long long)detail,
                      captures, max_captures, (unsigned long long)stats.draws_seen, (unsigned long long)stats.captures,
                      (unsigned long long)stats.analyzed, (unsigned long long)stats.failed,
                      (unsigned long long)stats.skipped_no_resource, (unsigned long long)stats.skipped_too_large,
                      (unsigned long long)stats.skipped_busy, (unsigned long long)stats.skipped_budget,
                      (unsigned long long)stats.skipped_unsupported_posfmt, (unsigned long long)stats.skipped_no_ib_format,
                      (unsigned long long)stats.readback_created, (unsigned long long)stats.pending_signals,
                      (unsigned long long)mirror.size(), double(mirror_bytes) / 1048576.0,
                      (unsigned long long)stats.mirror_copied, (unsigned long long)stats.mirror_evictions,
                      (unsigned long long)stats.mirror_budget_skips, (unsigned long long)stats.mirror_capture_misses);
        if (outLogs)
            outLogs->push_back(buf);
    }

    void EmitLog(std::vector<std::string>* outLogs, uint64_t key, uint64_t vs, uint64_t ps, const char* role,
                 const WmeshAnalyzeResult& r, uint32_t stride, uint32_t posOffset, uint32_t posFmt,
                 uint32_t idxCount, uint32_t instCount,
                 uint32_t startIndex, int32_t baseVertex, uint32_t vbBound, bool vbTruncated, const char* path)
    {
        char buf[1100];
        std::snprintf(buf, sizeof(buf),
                      "wmesh: cap=%u/%u path=%s mesh key=%016llx hash=%016llx role=%s vs=%016llx ps=%016llx idx=%u inst=%u tri=%u/%u oor=%u vdec=%u/%u stride=%u posOff=%u posFmt=%s startIdx=%u baseVtx=%d vbbound=%u trunc=%d bounds=[%.3f,%.3f,%.3f..%.3f,%.3f,%.3f] r=%.3f meshlets=%u mv=%u mt=%u lod=[%u@%.4f,%u@%.4f,%u@%.4f] stats[draws=%llu cap=%llu an=%llu fail=%llu] mirror[chunks=%llu mb=%.1f copied=%llu evict=%llu]",
                      captures, max_captures, path, (unsigned long long)key, (unsigned long long)r.mesh_hash,
                      role ? role : "-", (unsigned long long)vs, (unsigned long long)ps,
                      idxCount, instCount, r.triangles_kept, idxCount / 3, r.refs_out_of_range,
                      r.vertices_used, r.vertex_count, stride, posOffset, PosFormatName(posFmt), startIndex, baseVertex,
                      vbBound, vbTruncated ? 1 : 0,
                      r.min_v[0], r.min_v[1], r.min_v[2], r.max_v[0], r.max_v[1], r.max_v[2], r.radius,
                      r.meshlets, r.meshlet_vertices, r.meshlet_triangles,
                      r.lod_indices[0], r.lod_error[0], r.lod_indices[1], r.lod_error[1], r.lod_indices[2], r.lod_error[2],
                      (unsigned long long)stats.draws_seen, (unsigned long long)stats.captures,
                      (unsigned long long)stats.analyzed, (unsigned long long)stats.failed,
                      (unsigned long long)mirror.size(), double(mirror_bytes) / 1048576.0,
                      (unsigned long long)stats.mirror_copied, (unsigned long long)stats.mirror_evictions);
        if (outLogs)
            outLogs->push_back(buf);
    }

    bool EnsureMirrorSpace(uint64_t need)
    {
        if (mirror_bytes + need <= mirror_budget)
            return true;
        while (mirror_bytes + need > mirror_budget)
        {
            auto victim = mirror.end();
            for (auto it = mirror.begin(); it != mirror.end(); ++it)
            {
                if (geom_buffers.count(it->second.base_va))
                    continue;
                if (victim == mirror.end() || it->second.seq < victim->second.seq)
                    victim = it;
            }
            if (victim == mirror.end())
                break;
            mirror_bytes -= victim->second.data.size();
            mirror.erase(victim);
            stats.mirror_evictions++;
            stats.mirror_chunks = mirror.size();
            stats.mirror_bytes = mirror_bytes;
        }
        if (mirror_bytes + need <= mirror_budget)
            return true;
        stats.mirror_budget_skips++;
        if (!mirror_budget_logged)
        {
            mirror_budget_logged = true;
            Defer("wmesh: mirror budget reached budget_mb=%llu chunks=%llu bytes=%llu evict=%llu bskips=%llu",
                  (unsigned long long)(mirror_budget >> 20), (unsigned long long)mirror.size(),
                  (unsigned long long)mirror_bytes, (unsigned long long)stats.mirror_evictions,
                  (unsigned long long)stats.mirror_budget_skips);
        }
        return false;
    }

    void InsertMirrorChunk(uint64_t va, uint64_t base_va, std::vector<uint8_t>&& data)
    {
        uint64_t len = data.size();
        if (!len)
            return;
        // Erase any overlapping older chunks (geometry uploads are normally disjoint/sequential).
        auto it = mirror.lower_bound(va);
        if (it != mirror.begin())
            --it;
        for (auto cur = it; cur != mirror.end();)
        {
            uint64_t s = cur->first, e = s + cur->second.data.size();
            if (e <= va) { ++cur; continue; }
            if (s >= va + len) break;
            mirror_bytes -= cur->second.data.size();
            cur = mirror.erase(cur);
        }
        MirrorChunk c;
        c.base_va = base_va;
        c.seq = ++mirror_seq;
        c.data = std::move(data);
        mirror.emplace(va, std::move(c));
        mirror_bytes += len;
        stats.mirror_chunks = mirror.size();
        stats.mirror_bytes = mirror_bytes;
    }

    void MirrorFromUpload(const Tracked& dst, ID3D12Resource* srcRes, const Tracked& src,
                          UINT64 srcOffset, UINT64 dstOffset, UINT64 byteCount)
    {
        if (mirror_budget == 0)
        {
            stats.mirror_skipped++;
            return;
        }
        if (byteCount < kMinMirrorCopyBytes || byteCount > kMaxMirrorCopyBytes)
        {
            stats.mirror_skipped++;
            return;
        }
        if (srcOffset + byteCount > src.width || dstOffset + byteCount > dst.width)
        {
            stats.mirror_skipped++;
            return;
        }
        if (!EnsureMirrorSpace(byteCount))
            return;
        void* p = nullptr;
        if (FAILED(srcRes->Map(0, nullptr, &p)) || !p)
        {
            stats.mirror_skipped++;
            return;
        }
        std::vector<uint8_t> data(static_cast<size_t>(byteCount), uint8_t(0));
        std::memcpy(data.data(), static_cast<const uint8_t*>(p) + srcOffset, static_cast<size_t>(byteCount));
        D3D12_RANGE zero = {0, 0};
        srcRes->Unmap(0, &zero);
        InsertMirrorChunk(dst.va + dstOffset, dst.va, std::move(data));
        stats.mirror_copied++;
    }

    bool GatherMirrorFull(uint64_t start, uint64_t len, std::vector<uint8_t>& out)
    {
        if (!len)
            return false;
        out.resize(size_t(len));
        uint64_t pos = start, end = start + len;
        while (pos < end)
        {
            auto it = mirror.upper_bound(pos);
            if (it == mirror.begin())
                return false;
            --it;
            uint64_t cs = it->first, ce = cs + it->second.data.size();
            if (pos < cs || pos >= ce)
                return false;
            uint64_t take = (end < ce ? end : ce) - pos;
            std::memcpy(out.data() + (pos - start), it->second.data.data() + (pos - cs), size_t(take));
            pos += take;
        }
        return true;
    }

    bool GatherMirrorContig(uint64_t start, uint64_t maxLen, std::vector<uint8_t>& out)
    {
        out.clear();
        if (!maxLen)
            return false;
        out.reserve(size_t(maxLen > (8ull << 20) ? (8ull << 20) : maxLen));
        uint64_t pos = start, limit = start + maxLen;
        while (pos < limit)
        {
            auto it = mirror.upper_bound(pos);
            if (it == mirror.begin())
                break;
            --it;
            uint64_t cs = it->first, ce = cs + it->second.data.size();
            if (pos < cs || pos >= ce)
                break;
            uint64_t take = (limit < ce ? limit : ce) - pos;
            const uint8_t* p = it->second.data.data() + (pos - cs);
            out.insert(out.end(), p, p + take);
            pos += take;
        }
        return out.size() >= 12;
    }

    void ReleasePendingResources()
    {
        if (pending.readback) { pending.readback->Release(); pending.readback = nullptr; }
        if (pending.vb_res) { pending.vb_res->Release(); pending.vb_res = nullptr; }
        if (pending.ib_res) { pending.ib_res->Release(); pending.ib_res = nullptr; }
    }

    void RetirePendingResources()
    {
        // GPU may still reference these if the command list was never observed completing:
        // keep them alive until process exit rather than risk a use-after-free on the GPU.
        if (pending.readback) { retired.push_back(pending.readback); pending.readback = nullptr; }
        if (pending.vb_res) { retired.push_back(pending.vb_res); pending.vb_res = nullptr; }
        if (pending.ib_res) { retired.push_back(pending.ib_res); pending.ib_res = nullptr; }
    }
};

WmeshManager::WmeshManager() : impl_(new Impl()) {}
WmeshManager::~WmeshManager() { delete impl_; }

void WmeshManager::Init(ID3D12Device* device)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->device = device;
    if (device && !impl_->fence)
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&impl_->fence));
}

void WmeshManager::Configure(bool enabled, uint32_t maxCaptures, uint32_t maxVbBytes, uint32_t mirrorMb, bool gpuReadback)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->enabled = enabled;
    impl_->gpu_readback = gpuReadback;
    if (maxCaptures > 0)
        impl_->max_captures = maxCaptures;
    if (maxVbBytes > 4096)
        impl_->max_vb_bytes = maxVbBytes;
    impl_->mirror_budget = uint64_t(mirrorMb) << 20;
}

bool WmeshManager::Enabled() const
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    return impl_->enabled;
}

WmeshStats WmeshManager::Stats() const
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    return impl_->stats;
}

void WmeshManager::OnResource(void* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heapType)
{
    if (!res || !desc)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    auto pit = impl_->ptr_va.find(res);
    if (pit != impl_->ptr_va.end())
    {
        auto vit = impl_->by_va.find(pit->second);
        if (vit != impl_->by_va.end() && vit->second.res == res)
            impl_->by_va.erase(vit);
        impl_->ptr_va.erase(pit);
    }
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc->Width == 0 || heapType == D3D12_HEAP_TYPE_READBACK)
        return;
    ID3D12Resource* r = static_cast<ID3D12Resource*>(res);
    UINT64 va = r->GetGPUVirtualAddress();
    if (!va)
        return;
    Impl::Tracked t;
    t.res = r;
    t.va = va;
    t.width = desc->Width;
    t.heap = heapType;
    impl_->by_va[va] = t;
    impl_->ptr_va[res] = va;
}

void WmeshManager::OnResourceUntracked(void* res)
{
    if (!res)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    auto pit = impl_->ptr_va.find(res);
    if (pit != impl_->ptr_va.end())
    {
        auto vit = impl_->by_va.find(pit->second);
        if (vit != impl_->by_va.end() && vit->second.res == res)
            impl_->by_va.erase(vit);
        impl_->ptr_va.erase(pit);
    }
}

void WmeshManager::OnBufferCopy(ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 byteCount)
{
    if (!dst || !src || byteCount == 0)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    if (!impl_->enabled)
        return;
    auto sit = impl_->ptr_va.find(static_cast<void*>(src));
    auto dit = impl_->ptr_va.find(static_cast<void*>(dst));
    if (sit == impl_->ptr_va.end() || dit == impl_->ptr_va.end())
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    auto sbit = impl_->by_va.find(sit->second);
    auto dbit = impl_->by_va.find(dit->second);
    if (sbit == impl_->by_va.end() || dbit == impl_->by_va.end())
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    Impl::Tracked srcT = sbit->second;
    Impl::Tracked dstT = dbit->second;
    if (srcT.heap != D3D12_HEAP_TYPE_UPLOAD)
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    impl_->MirrorFromUpload(dstT, src, srcT, srcOffset, dstOffset, byteCount);
}

void WmeshManager::OnBufferCopyResource(ID3D12Resource* dst, ID3D12Resource* src)
{
    if (!dst || !src)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    if (!impl_->enabled)
        return;
    auto sit = impl_->ptr_va.find(static_cast<void*>(src));
    auto dit = impl_->ptr_va.find(static_cast<void*>(dst));
    if (sit == impl_->ptr_va.end() || dit == impl_->ptr_va.end())
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    auto sbit = impl_->by_va.find(sit->second);
    auto dbit = impl_->by_va.find(dit->second);
    if (sbit == impl_->by_va.end() || dbit == impl_->by_va.end())
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    Impl::Tracked srcT = sbit->second;
    Impl::Tracked dstT = dbit->second;
    if (srcT.heap != D3D12_HEAP_TYPE_UPLOAD)
    {
        impl_->stats.mirror_skipped++;
        return;
    }
    UINT64 bytes = srcT.width < dstT.width ? srcT.width : dstT.width;
    impl_->MirrorFromUpload(dstT, src, srcT, 0, 0, bytes);
}

void WmeshManager::NoteGeometryView(UINT64 viewVa)
{
    if (!viewVa)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    if (!impl_->enabled)
        return;
    UINT64 off = 0;
    const Impl::Tracked* t = impl_->FindRes(viewVa, &off);
    if (!t)
        return;
    if (impl_->geom_buffers.size() < 200000)
        impl_->geom_buffers.insert(t->va);
}

void WmeshManager::OnDrawIndexed(ID3D12GraphicsCommandList* cmd, uint64_t geometryKey,
                                 uint64_t vs_hash, uint64_t ps_hash, const char* role,
                                 const D3D12_VERTEX_BUFFER_VIEW* vb0, bool hasVb,
                                 const D3D12_INDEX_BUFFER_VIEW* ib, bool hasIb,
                                 UINT indexCount, INT baseVertex, UINT startIndex, UINT instanceCount, UINT startInstance,
                                 uint32_t posOffset, uint32_t posFormat, std::vector<std::string>* outLogs)
{
    if (!cmd || !hasVb || !hasIb || !vb0 || !ib || instanceCount == 0)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->DrainDeferred(outLogs);
    if (!impl_->enabled || !impl_->device)
        return;
    if (!WmeshRoleSelected(role))
        return;
    impl_->stats.draws_seen++;
    if (impl_->seen.count(geometryKey))
        return;
    if (impl_->gpu_readback && impl_->pending.active)
    {
        impl_->stats.skipped_busy++;
        impl_->LogSkip(outLogs, "busy", role, geometryKey, 0);
        return;
    }
    if (impl_->captures >= impl_->max_captures)
    {
        impl_->stats.skipped_budget++;
        impl_->LogSkip(outLogs, "budget_total", role, geometryKey, impl_->captures);
        return;
    }
    const uint32_t per_role = std::max(1u, impl_->max_captures / 4u);
    auto rcit = impl_->role_captures.find(role ? role : "-");
    if (rcit != impl_->role_captures.end() && rcit->second >= per_role)
    {
        impl_->stats.skipped_budget++;
        impl_->LogSkip(outLogs, "budget_role", role, geometryKey, rcit->second);
        return;
    }
    if (posFormat != DXGI_FORMAT_R32G32B32_FLOAT && posFormat != DXGI_FORMAT_R32G32B32A32_FLOAT &&
        posFormat != DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        impl_->stats.skipped_unsupported_posfmt++;
        impl_->LogSkip(outLogs, "posfmt", role, geometryKey, posFormat);
        return;
    }
    uint32_t isz = (ib->Format == DXGI_FORMAT_R32_UINT) ? 4 : (ib->Format == DXGI_FORMAT_R16_UINT ? 2 : 0);
    if (isz == 0)
    {
        impl_->stats.skipped_no_ib_format++;
        impl_->LogSkip(outLogs, "ibfmt", role, geometryKey, uint32_t(ib->Format));
        return;
    }
    if (indexCount < 3 || vb0->StrideInBytes == 0 || vb0->SizeInBytes == 0)
        return;

    UINT64 ibOff = 0, vbOff = 0;
    const Impl::Tracked* ibr = impl_->FindRes(ib->BufferLocation, &ibOff);
    const Impl::Tracked* vbr = impl_->FindRes(vb0->BufferLocation, &vbOff);
    if (!ibr || !vbr || !ibr->res || !vbr->res)
    {
        impl_->stats.skipped_no_resource++;
        impl_->LogSkip(outLogs, "no_resource", role, geometryKey, 0);
        return;
    }

    // IB: exact slice covering [startIndex, startIndex+indexCount), aligned down to 4 bytes.
    UINT64 byteStart = UINT64(startIndex) * isz;
    UINT64 byteEnd = byteStart + UINT64(indexCount) * isz;
    if (ibOff + byteEnd > ibr->width || byteEnd > ib->SizeInBytes)
    {
        impl_->stats.skipped_too_large++;
        impl_->LogSkip(outLogs, "ib_range", role, geometryKey, byteEnd);
        return;
    }
    UINT64 alignedStart = byteStart & ~UINT64(3);
    uint32_t pad = uint32_t(byteStart - alignedStart);
    UINT64 ibBytes64 = ((byteEnd - alignedStart) + 3) & ~UINT64(3);
    if (ibBytes64 > impl_->max_ib_bytes || ibOff + alignedStart + ibBytes64 > ibr->width)
    {
        impl_->stats.skipped_too_large++;
        impl_->LogSkip(outLogs, "ib_size", role, geometryKey, ibBytes64);
        return;
    }
    uint32_t ibBytes = uint32_t(ibBytes64);

    // VB: bound view clamped to max_vb_bytes (bound views can cover whole arena buffers).
    UINT64 vbBound = vb0->SizeInBytes;
    UINT64 vbWant = vbBound > impl_->max_vb_bytes ? impl_->max_vb_bytes : vbBound;
    if (vbOff >= vbr->width)
    {
        impl_->stats.skipped_too_large++;
        impl_->LogSkip(outLogs, "vb_range", role, geometryKey, vbOff);
        return;
    }
    if (vbOff + vbWant > vbr->width)
        vbWant = (vbr->width - vbOff) & ~UINT64(3);
    vbWant &= ~UINT64(3);
    if (vbWant < vb0->StrideInBytes)
    {
        impl_->stats.skipped_too_large++;
        impl_->LogSkip(outLogs, "vb_small", role, geometryKey, vbWant);
        return;
    }
    uint32_t vbBound32 = vbBound > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(vbBound);
    bool vbClipped = vbWant < vbBound;

    // ---- Path 1: UPLOAD-heap VB/IB: read-only CPU map (no GPU commands). ----
    if (ibr->heap == D3D12_HEAP_TYPE_UPLOAD && vbr->heap == D3D12_HEAP_TYPE_UPLOAD)
    {
        void* pib = nullptr;
        void* pvb = nullptr;
        HRESULT h1 = ibr->res->Map(0, nullptr, &pib);
        HRESULT h2 = vbr->res->Map(0, nullptr, &pvb);
        if (SUCCEEDED(h1) && SUCCEEDED(h2) && pib && pvb)
        {
            WmeshAnalyzeResult r;
            bool ok = WmeshAnalyzeIndexedMesh(static_cast<const uint8_t*>(pib) + ibOff + alignedStart, ibBytes,
                                              pad / isz, indexCount, ib->Format, baseVertex,
                                              static_cast<const uint8_t*>(pvb) + vbOff, uint32_t(vbWant),
                                              vb0->StrideInBytes, posOffset, posFormat, &r);
            D3D12_RANGE zero = {0, 0};
            vbr->res->Unmap(0, &zero);
            ibr->res->Unmap(0, &zero);
            impl_->seen.insert(geometryKey);
            impl_->captures++;
            impl_->role_captures[role ? role : "-"]++;
            impl_->stats.captures++;
            if (ok && r.valid)
            {
                impl_->stats.analyzed++;
                impl_->EmitLog(outLogs, geometryKey, vs_hash, ps_hash, role, r, vb0->StrideInBytes, posOffset, posFormat,
                               indexCount, instanceCount, startIndex, baseVertex, vbBound32, vbClipped, "upload");
            }
            else
            {
                impl_->stats.failed++;
                impl_->LogSkip(outLogs, "analyze_fail_upload", role, geometryKey, r.refs_out_of_range);
            }
        }
        else
        {
            impl_->stats.failed++;
            impl_->LogSkip(outLogs, "map_fail_upload", role, geometryKey, uint32_t(h1));
        }
        return;
    }

    // ---- Path 2: CPU mirror of engine upload copies (safe default for DEFAULT-heap geometry). ----
    if (impl_->mirror_budget > 0)
    {
        std::vector<uint8_t> ibData, vbData;
        bool ibOk = impl_->GatherMirrorFull(ib->BufferLocation + alignedStart, ibBytes, ibData);
        bool vbOk = false;
        if (ibOk)
        {
            vbOk = impl_->GatherMirrorContig(vb0->BufferLocation, vbWant, vbData);
            if (vbOk && vbData.size() < vb0->StrideInBytes)
                vbOk = false;
        }
        if (ibOk && vbOk)
        {
            uint32_t vbUse = uint32_t(vbData.size() & ~UINT64(3));
            WmeshAnalyzeResult r;
            bool ok = WmeshAnalyzeIndexedMesh(ibData.data(), ibBytes, pad / isz, indexCount, ib->Format, baseVertex,
                                              vbData.data(), vbUse, vb0->StrideInBytes, posOffset, posFormat, &r);
            if (ok && r.valid)
            {
                bool vbTrunc = vbData.size() < vbBound;
                impl_->seen.insert(geometryKey);
                impl_->captures++;
                impl_->role_captures[role ? role : "-"]++;
                impl_->stats.captures++;
                impl_->stats.analyzed++;
                impl_->EmitLog(outLogs, geometryKey, vs_hash, ps_hash, role, r, vb0->StrideInBytes, posOffset, posFormat,
                               indexCount, instanceCount, startIndex, baseVertex, vbBound32, vbTrunc, "mirror");
            }
            else
            {
                impl_->stats.mirror_capture_misses++;
                impl_->stats.failed++;
                impl_->LogSkip(outLogs, "mirror_analyze_fail", role, geometryKey, r.refs_out_of_range);
            }
            return;
        }
        impl_->stats.mirror_capture_misses++;
        impl_->LogSkip(outLogs, "mirror_miss", role, geometryKey, (ibOk ? 1u : 0u) | (vbOk ? 2u : 0u));
        if (!impl_->gpu_readback)
            return;
    }

    // ---- Path 3: optional GPU readback (UNSAFE/experimental: records commands into the engine list). ----
    if (!impl_->gpu_readback)
        return;
    if (!impl_->fence || !impl_->device)
        return;
    if (ibr->heap != D3D12_HEAP_TYPE_DEFAULT || vbr->heap != D3D12_HEAP_TYPE_DEFAULT)
    {
        impl_->stats.skipped_no_resource++;
        impl_->LogSkip(outLogs, "mixed_heap", role, geometryKey, uint32_t(ibr->heap) | (uint32_t(vbr->heap) << 8));
        return;
    }
    UINT64 ibDest = 0;
    UINT64 vbDest = (UINT64(ibBytes) + 255) & ~UINT64(255);
    UINT64 need = vbDest + vbWant;
    D3D12_HEAP_PROPERTIES rhp = {};
    rhp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    UINT64 width = (need + 255) & ~UINT64(255);
    rd.Width = width;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    HRESULT hr = impl_->device->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));
    if (FAILED(hr) || !rb)
    {
        impl_->stats.failed++;
        impl_->LogSkip(outLogs, "readback_fail", role, geometryKey, need);
        return;
    }
    impl_->stats.readback_created++;

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.pResource = ibr->res;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_INDEX_BUFFER;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd->ResourceBarrier(1, &b);
    cmd->CopyBufferRegion(rb, ibDest, ibr->res, ibOff + alignedStart, ibBytes);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER;
    cmd->ResourceBarrier(1, &b);
    if (vbr->res != ibr->res)
    {
        b.Transition.pResource = vbr->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1, &b);
    }
    cmd->CopyBufferRegion(rb, vbDest, vbr->res, vbOff, uint32_t(vbWant));
    if (vbr->res != ibr->res)
    {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        cmd->ResourceBarrier(1, &b);
    }

    impl_->pending = Impl::Pending{};
    impl_->pending.active = true;
    impl_->pending.list = static_cast<void*>(cmd);
    impl_->pending.key = geometryKey;
    impl_->pending.vs = vs_hash;
    impl_->pending.ps = ps_hash;
    impl_->pending.role = role ? role : "-";
    impl_->pending.ib_bytes = ibBytes;
    impl_->pending.vb_bytes = uint32_t(vbWant);
    impl_->pending.vb_stride = vb0->StrideInBytes;
    impl_->pending.pos_offset = posOffset;
    impl_->pending.pos_format = posFormat;
    impl_->pending.index_count = indexCount;
    impl_->pending.index_format = ib->Format;
    impl_->pending.start_index = pad / isz;
    impl_->pending.base_vertex = baseVertex;
    impl_->pending.instance_count = instanceCount;
    impl_->pending.start_instance = startInstance;
    impl_->pending.ib_dest = ibDest;
    impl_->pending.vb_dest = vbDest;
    impl_->pending.vb_bound = vbBound32;
    impl_->pending.vb_truncated = vbClipped;
    impl_->pending.readback = rb;
    if (vbr->res == ibr->res)
    {
        ibr->res->AddRef();
        impl_->pending.ib_res = ibr->res;
        impl_->pending.vb_res = ibr->res;
        impl_->pending.vb_res->AddRef();
    }
    else
    {
        ibr->res->AddRef();
        impl_->pending.ib_res = ibr->res;
        vbr->res->AddRef();
        impl_->pending.vb_res = vbr->res;
    }
    impl_->seen.insert(geometryKey);
    impl_->captures++;
    impl_->role_captures[role ? role : "-"]++;
    impl_->stats.captures++;
}

void WmeshManager::AfterExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists,
                                            std::vector<std::string>* outLogs)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->DrainDeferred(outLogs);
    if (!queue || !impl_->gpu_readback)
        return;
    if (!impl_->pending.active || !impl_->fence || !impl_->device)
        return;
    if (!impl_->pending.signaled)
    {
        bool submitted = false;
        if (lists)
        {
            for (UINT i = 0; i < numLists; ++i)
            {
                if (lists[i] && static_cast<void*>(lists[i]) == impl_->pending.list)
                {
                    submitted = true;
                    break;
                }
            }
        }
        if (!submitted)
            return;
        UINT64 v = ++impl_->fence_value;
        HRESULT hr = queue->Signal(impl_->fence, v);
        if (FAILED(hr))
        {
            impl_->stats.failed++;
            impl_->LogSkip(outLogs, "signal_fail", impl_->pending.role.c_str(), impl_->pending.key, uint32_t(hr));
            impl_->RetirePendingResources();
            impl_->pending.active = false;
            return;
        }
        impl_->pending.signaled = true;
        impl_->pending.fence_value = v;
        impl_->stats.pending_signals++;
        return; // polled on a later ExecuteCommandLists call
    }
    impl_->stats.pending_polls++;
    if (impl_->fence->GetCompletedValue() < impl_->pending.fence_value)
    {
        if (++impl_->pending.polls > 4000)
        {
            impl_->stats.failed++;
            impl_->LogSkip(outLogs, "poll_timeout", impl_->pending.role.c_str(), impl_->pending.key, impl_->pending.polls);
            impl_->RetirePendingResources();
            impl_->pending.active = false;
        }
        return;
    }
    if (impl_->pending.readback)
    {
        UINT64 need = impl_->pending.vb_dest + impl_->pending.vb_bytes;
        D3D12_RANGE rr = {0, (SIZE_T)need};
        void* p = nullptr;
        if (SUCCEEDED(impl_->pending.readback->Map(0, &rr, &p)) && p)
        {
            const uint8_t* base = static_cast<const uint8_t*>(p);
            WmeshAnalyzeResult r;
            bool ok = WmeshAnalyzeIndexedMesh(base + impl_->pending.ib_dest, impl_->pending.ib_bytes,
                                              impl_->pending.start_index, impl_->pending.index_count,
                                              impl_->pending.index_format, impl_->pending.base_vertex,
                                              base + impl_->pending.vb_dest, impl_->pending.vb_bytes,
                                              impl_->pending.vb_stride, impl_->pending.pos_offset, impl_->pending.pos_format,
                                              &r);
            D3D12_RANGE zero = {0, 0};
            impl_->pending.readback->Unmap(0, &zero);
            if (ok && r.valid)
            {
                impl_->stats.analyzed++;
                impl_->EmitLog(outLogs, impl_->pending.key, impl_->pending.vs, impl_->pending.ps,
                               impl_->pending.role.c_str(), r, impl_->pending.vb_stride, impl_->pending.pos_offset,
                               impl_->pending.pos_format, impl_->pending.index_count, impl_->pending.instance_count,
                               impl_->pending.start_index, impl_->pending.base_vertex, impl_->pending.vb_bound,
                               impl_->pending.vb_truncated, "gpuread");
            }
            else
            {
                impl_->stats.failed++;
                impl_->LogSkip(outLogs, "analyze_fail_default", impl_->pending.role.c_str(), impl_->pending.key,
                               r.refs_out_of_range);
            }
        }
    }
    impl_->ReleasePendingResources();
    impl_->pending.active = false;
}

WmeshManager& Wmesh()
{
    static WmeshManager* mgr = new WmeshManager();
    return *mgr;
}

} // namespace rtwh
