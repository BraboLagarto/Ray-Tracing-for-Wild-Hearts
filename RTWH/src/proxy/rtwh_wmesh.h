// RTWH M2: wmesh geometry capture + meshoptimizer build (experimental, opt-in).
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <d3d12.h>

namespace rtwh {

struct WmeshAnalyzeResult {
    bool valid = false;
    uint64_t mesh_hash = 0;
    float min_v[3] = {0, 0, 0};
    float max_v[3] = {0, 0, 0};
    float center[3] = {0, 0, 0};
    float radius = 0.0f;
    uint32_t vertex_count = 0;       // vertices available in the captured VB slice
    uint32_t vertices_used = 0;      // distinct vertices referenced by kept triangles
    uint32_t index_count = 0;        // indices in the original draw
    uint32_t triangles_kept = 0;     // triangles whose 3 vertices decoded
    uint32_t refs_out_of_range = 0;  // index references outside the captured VB slice
    uint32_t meshlets = 0;
    uint32_t meshlet_vertices = 0;
    uint32_t meshlet_triangles = 0;
    uint32_t lod_count = 0;
    uint32_t lod_indices[3] = {0, 0, 0};
    float lod_error[3] = {0, 0, 0};
};

struct WmeshStats {
    uint64_t draws_seen = 0;
    uint64_t captures = 0;
    uint64_t analyzed = 0;
    uint64_t failed = 0;
    uint64_t skipped_no_resource = 0;
    uint64_t skipped_too_large = 0;
    uint64_t skipped_busy = 0;
    uint64_t skipped_budget = 0;
    uint64_t skipped_unsupported_posfmt = 0;
    uint64_t skipped_no_ib_format = 0;
    uint64_t readback_created = 0;
    uint64_t pending_signals = 0;
    uint64_t pending_polls = 0;
    // CPU mirror of engine upload copies (safe, no GPU commands inserted).
    uint64_t mirror_chunks = 0;
    uint64_t mirror_bytes = 0;
    uint64_t mirror_copied = 0;       // OnBufferCopy calls mirrored
    uint64_t mirror_skipped = 0;      // copies not mirrored (heap/size/untracked)
    uint64_t mirror_budget_skips = 0; // copies skipped due to mirror budget
    uint64_t mirror_evictions = 0;
    uint64_t mirror_capture_misses = 0;
};

// Pure CPU analysis of one indexed primitive (index range [startIndex, startIndex+indexCount) of ibData,
// vertices addressed with baseVertex; positions decoded at posOffset/posFormat inside vbData with stride).
bool WmeshAnalyzeIndexedMesh(const void* ibData, uint32_t ibBytes, uint32_t startIndex, uint32_t indexCount,
                             uint32_t indexFormat, int32_t baseVertex,
                             const void* vbData, uint32_t vbBytes, uint32_t vbStride,
                             uint32_t posOffset, uint32_t posFormat,
                             WmeshAnalyzeResult* out);

// True for render roles whose indexed draws should be sampled for wmesh (scene geometry passes only).
bool WmeshRoleSelected(const char* role);

class WmeshManager {
public:
    WmeshManager();
    ~WmeshManager();
    WmeshManager(const WmeshManager&) = delete;
    WmeshManager& operator=(const WmeshManager&) = delete;

    void Init(ID3D12Device* device);
    // gpuReadback is UNSAFE/experimental (inserts barriers+copies into the engine's command lists);
    // default live path uses the CPU mirror of engine upload copies.
    void Configure(bool enabled, uint32_t maxCaptures, uint32_t maxVbBytes, uint32_t mirrorMb, bool gpuReadback);

    void OnResource(void* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heapType);
    void OnResourceUntracked(void* res);

    // Read-only CPU mirror of engine buffer uploads (called from CopyBufferRegion/CopyResource hooks;
    // runs from process start when wmesh is enabled, before the trace trigger, so geometry is available
    // once gameplay draws start). Never records GPU work.
    void OnBufferCopy(ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 byteCount);
    void OnBufferCopyResource(ID3D12Resource* dst, ID3D12Resource* src);

    // Called from IASetVertexBuffers / IASetIndexBuffer hooks: marks the resource containing viewVa as a
    // geometry buffer so mirror eviction keeps its chunks.
    void NoteGeometryView(UINT64 viewVa);

    // Call BEFORE the engine's DrawIndexedInstanced is recorded. Analyzes from the CPU mirror (or direct
    // CPU map for UPLOAD-heap buffers); only the optional gpuReadback path records commands into cmd.
    void OnDrawIndexed(ID3D12GraphicsCommandList* cmd, uint64_t geometryKey,
                       uint64_t vs_hash, uint64_t ps_hash, const char* role,
                       const D3D12_VERTEX_BUFFER_VIEW* vb0, bool hasVb,
                       const D3D12_INDEX_BUFFER_VIEW* ib, bool hasIb,
                       UINT indexCount, INT baseVertex, UINT startIndex, UINT instanceCount, UINT startInstance,
                       uint32_t posOffset, uint32_t posFormat, std::vector<std::string>* outLogs);

    // Call AFTER the engine's ExecuteCommandLists returns (lists = ppCommandLists). Used only by the
    // optional gpuReadback path: signals only when the captured list was actually submitted.
    void AfterExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists,
                                  std::vector<std::string>* outLogs);

    WmeshStats Stats() const;
    bool Enabled() const;

private:
    struct Impl;
    Impl* impl_;
};

WmeshManager& Wmesh();

} // namespace rtwh
