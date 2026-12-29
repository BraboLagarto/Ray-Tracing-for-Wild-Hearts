// RTWH M2.7: CPU-side descriptor/constant-buffer bridge for LOD replay.
// Tracks CBV descriptors through the official creation/copy APIs (so hardware descriptor formats do
// not have to be decoded), reads engine shader-visible descriptor tables (CBV -> GPU VA -> CPU-mapped
// upload buffer), and owns private shader-visible CBV/SRV/UAV + sampler heaps with an upload ring for
// patched replay draws.
#pragma once
#include <cstdint>
#include <d3d12.h>

namespace rtwh {

struct LodCbGen;

// Engine metadata feed (called from hooks).
void LodCbInit(ID3D12Device* device);
void LodCbTrackResource(ID3D12Resource* res);
void LodCbTrackRootSignature(ID3D12RootSignature* rs, UINT numParams, const D3D12_ROOT_PARAMETER* params);
void LodCbNoteHeaps(UINT count, ID3D12DescriptorHeap* const* heaps);
void LodCbNoteCbv(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc);
void LodCbNoteCopyDescriptorsSimple(UINT num, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                    D3D12_DESCRIPTOR_HEAP_TYPE type);
void LodCbNoteCopyDescriptors(UINT numDstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dstStarts, const UINT* dstSizes,
                              UINT numSrcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* srcStarts, const UINT* srcSizes,
                              D3D12_DESCRIPTOR_HEAP_TYPE type);
void LodCbOnQueueExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);

// Resolve helpers.
bool LodCbRootTableInfo(ID3D12RootSignature* rs, UINT rootParam, bool* isTable, uint32_t* tableSize);
// First descriptor-table root parameter whose ShaderVisibility equals `visibility` (D3D12_SHADER_VISIBILITY_*).
bool LodCbRootFirstTableForVisibility(ID3D12RootSignature* rs, uint32_t visibility, uint32_t* outArg, uint32_t* outCount);
bool LodCbRootParamVisibility(ID3D12RootSignature* rs, UINT rootParam, uint8_t* outVis);
bool LodCbIsSamplerHeap(ID3D12DescriptorHeap* heap);
bool LodCbClassifyHandle(uint64_t handle, bool* isSampler, uint32_t* availCount);
// Raw 32-byte descriptor read (diagnostics only).
bool LodCbReadCbv(uint64_t handle, uint64_t* outVa, uint32_t* outSizeField, uint8_t outDesc32[32]);
// CBV provenance lookup for a descriptor-table GPU handle (first descriptor of the table).
bool LodCbResolveCbv(uint64_t handle, uint64_t* outVa, uint32_t* outSize);
// Read raw descriptor bytes of a table (count descriptors) from a registered engine heap.
bool LodCbReadTableRaw(uint64_t handle, uint32_t count, uint8_t* out, bool* outIsSampler, uint32_t* outInc);
bool LodCbReadVa(uint64_t va, uint8_t* out, uint32_t len);
// Raw buffer lookup for pinning: returns an AddRef'd resource pointer owned by the caller (release it when done).
bool LodCbFindBuffer(uint64_t va, ID3D12Resource** outRes, uint64_t* outSizeFromVa);

// Private heaps + replay generation (frame) slots.
bool LodCbOwnHeapReady();
ID3D12DescriptorHeap* LodCbOwnHeap();
ID3D12DescriptorHeap* LodCbOwnSamplerHeap();
LodCbGen* LodCbAcquireGen(ID3D12GraphicsCommandList* cmd);
void LodCbEndFrame();
// Copy a descriptor table (bytes = count * increment) into our own CBV or sampler heap.
// Sampler tables are deduplicated persistently across generations (immutable descriptors);
// non-sampler tables are deduplicated within a generation when `cacheable` (tables whose slot 0
// will be patched with LodCbGenPatchCbSlot must pass cacheable=false).
bool LodCbGenCopyTable(LodCbGen* gen, bool sampler, const uint8_t* bytes, uint32_t count,
                       D3D12_GPU_DESCRIPTOR_HANDLE* outHandle, bool cacheable = true);
// Write a fresh CBV into slot 0 of a CBV table previously copied into our own heap (ring-backed data).
bool LodCbGenPatchCbSlot(LodCbGen* gen, D3D12_GPU_DESCRIPTOR_HANDLE tableHandle, const uint8_t* data, uint32_t dataLen,
                         uint32_t byteWidth);

} // namespace rtwh
