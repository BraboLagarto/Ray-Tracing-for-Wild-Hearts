// RTWH: statically linked meshoptimizer (MIT, v1.3) wrapper.
// Provides a tiny deterministic self-test to verify the vendored library links
// and executes correctly inside dxgi.dll; meshlet/LOD/geometry APIs are used by
// the upcoming wmesh/wlod modules.
#pragma once
#include <cstddef>
#include <cstdint>

namespace rtwh {

struct MeshoptSelfTestResult {
    bool ok = false;
    int version = 0;
    size_t meshlets = 0;
    size_t triangles = 0;
    float bound_radius = 0.0f;
    size_t simplified_indices = 0;
};

MeshoptSelfTestResult MeshoptSelfTest();

} // namespace rtwh
