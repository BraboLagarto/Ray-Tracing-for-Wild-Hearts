// RTWH M2.7: native LOD popping attenuation (Tier 1 hold/replay with camera-patched constants).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <d3d12.h>

namespace rtwh {

enum class LodMode : int { Off = 0, Dry = 1, Active = 2 };

constexpr UINT kLodMaxVb = 8;
constexpr UINT kLodMaxRootArgs = 64;
constexpr UINT kLodMaxRootConsts = 8;
constexpr UINT kLodMaxViewports = 8;
constexpr UINT kLodMaxScissors = 8;
constexpr UINT kLodMaxHeaps = 4;

struct LodRootArg {
    // 0 none, 1 descriptor table, 2 root CBV, 3 root SRV, 4 root UAV, 5 root 32-bit constants
    uint8_t kind = 0;
    uint8_t overflow = 0;
    uint32_t num = 0;     // dword count for constants
    uint32_t offset = 0;  // dword offset for constants
    uint64_t ptr = 0;     // descriptor handle ptr or GPU VA
    uint32_t c[kLodMaxRootConsts] = {};
};

struct LodState {
    ID3D12PipelineState* pso = nullptr;
    ID3D12RootSignature* root_sig = nullptr;
    std::vector<LodRootArg> args; // indexed by root parameter index
    D3D12_VERTEX_BUFFER_VIEW vb[kLodMaxVb] = {};
    uint8_t vb_bound_mask = 0;
    bool vb_overflow = false;
    D3D12_INDEX_BUFFER_VIEW ib = {};
    bool ib_bound = false;
    uint32_t topology = 0;
    bool topology_bound = false;
    D3D12_VIEWPORT viewports[kLodMaxViewports] = {};
    UINT viewport_count = 0;
    D3D12_RECT scissors[kLodMaxScissors] = {};
    UINT scissor_count = 0;
    ID3D12DescriptorHeap* heaps[kLodMaxHeaps] = {};
    UINT heap_count = 0;
    bool heap_overflow = false;
};

struct LodDrawInfo {
    uint64_t vs = 0, ps = 0;
    uint32_t idx = 0, idx_fmt = 0, stride = 0, start_index = 0, inst = 0, start_instance = 0;
    int32_t base_vertex = 0;
    uint64_t vb_va = 0, ib_va = 0;
    bool has_vb = false, has_ib = false;
    bool is_opaque = false;
    uint8_t vb_used_mask = 0xFF; // input-layout vertex buffer slots used by the PSO (0xFF = unknown)
    // Stages that have a shader in the PSO: 1=VS, 2=HS, 4=DS, 8=GS, 16=PS (0xFF = unknown).
    uint8_t stage_mask = 0xFF;
};

struct LodReplayApi {
    void(WINAPI* SetPipelineState)(ID3D12GraphicsCommandList*, ID3D12PipelineState*) = nullptr;
    void(WINAPI* SetGraphicsRootSignature)(ID3D12GraphicsCommandList*, ID3D12RootSignature*) = nullptr;
    void(WINAPI* SetGraphicsRootDescriptorTable)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) = nullptr;
    void(WINAPI* SetGraphicsRoot32BitConstant)(ID3D12GraphicsCommandList*, UINT, UINT, UINT) = nullptr;
    void(WINAPI* SetGraphicsRoot32BitConstants)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT) = nullptr;
    void(WINAPI* SetGraphicsRootConstantBufferView)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void(WINAPI* SetGraphicsRootShaderResourceView)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void(WINAPI* SetGraphicsRootUnorderedAccessView)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void(WINAPI* IASetVertexBuffers)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*) = nullptr;
    void(WINAPI* IASetIndexBuffer)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*) = nullptr;
    void(WINAPI* IASetPrimitiveTopology)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY) = nullptr;
    void(WINAPI* RSSetViewports)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*) = nullptr;
    void(WINAPI* RSSetScissorRects)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*) = nullptr;
    void(WINAPI* SetDescriptorHeaps)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*) = nullptr;
    void(WINAPI* DrawIndexedInstanced)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) = nullptr;
};

class LodManager {
public:
    LodManager();
    ~LodManager();
    LodManager(const LodManager&) = delete;
    LodManager& operator=(const LodManager&) = delete;

    void Configure(LodMode mode, const LodReplayApi* api);
    // generic=false disables automatic discovery/replay of non-preset families (default; unsafe/noisy).
    // discover=true enables lightweight offline-analysis swap-event logging (lod: disc lines).
    void ConfigureOptions(bool generic, bool discover, bool matdisc, bool place, bool auto_place);
    LodMode Mode() const;

    // Called while recording (not holding g_state_mutex) for opaque GBuffer draws only.
    // May replay saved detailed draws (via original command-list functions) and/or set *out_suppress.
    void OnDrawIndexed(ID3D12GraphicsCommandList* cmd, const LodDrawInfo& info, const LodState& state,
                       bool* out_suppress, std::vector<std::string>* outLogs);

    // Called when the frame-delimiter draw is recorded (before it is recorded).
    void OnFrameBoundary(std::vector<std::string>* outLogs);

private:
    struct Impl;
    Impl* impl_;
};

LodManager& Lod();

} // namespace rtwh
