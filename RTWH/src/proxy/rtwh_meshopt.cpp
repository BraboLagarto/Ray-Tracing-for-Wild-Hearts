// RTWH: meshoptimizer smoke/self-test (compiled into dxgi.dll).
#include "rtwh_meshopt.h"
#include "meshoptimizer.h"

#include <cmath>
#include <vector>

namespace rtwh {

MeshoptSelfTestResult MeshoptSelfTest()
{
    MeshoptSelfTestResult r;
    r.version = MESHOPTIMIZER_VERSION;

    // 17x17 grid (289 verts, 512 triangles) with UVs as an attribute stream.
    const int N = 17;
    const int V = N * N;
    std::vector<float> positions;
    positions.reserve(size_t(V) * 3);
    std::vector<float> uvs;
    uvs.reserve(size_t(V) * 2);
    for (int y = 0; y < N; ++y)
    {
        for (int x = 0; x < N; ++x)
        {
            positions.push_back(float(x) * 0.1f);
            positions.push_back(0.15f * std::sin(float(x) * 0.7f) * std::cos(float(y) * 0.6f));
            positions.push_back(float(y) * 0.1f);
            uvs.push_back(float(x) / float(N - 1));
            uvs.push_back(float(y) / float(N - 1));
        }
    }
    std::vector<unsigned int> indices;
    indices.reserve(size_t(N - 1) * (N - 1) * 6);
    for (int y = 0; y < N - 1; ++y)
    {
        for (int x = 0; x < N - 1; ++x)
        {
            unsigned int a = unsigned(y * N + x), b = a + 1, c = a + N, d = c + 1;
            indices.push_back(a); indices.push_back(c); indices.push_back(b);
            indices.push_back(b); indices.push_back(c); indices.push_back(d);
        }
    }

    // Meshlet build + bounds.
    const size_t max_vertices = 64, max_triangles = 64;
    size_t max_meshlets = meshopt_buildMeshletsBound(indices.size(), max_vertices, max_triangles);
    std::vector<meshopt_Meshlet> meshlets(max_meshlets);
    std::vector<unsigned int> meshlet_vertices(max_meshlets * max_vertices);
    std::vector<unsigned char> meshlet_triangles(max_meshlets * max_triangles * 3);
    size_t mc = meshopt_buildMeshlets(meshlets.data(), meshlet_vertices.data(), meshlet_triangles.data(),
                                      indices.data(), indices.size(), positions.data(), size_t(V), sizeof(float) * 3,
                                      max_vertices, max_triangles, 0.5f);
    if (mc == 0 || mc > max_meshlets)
        return r;
    /* meshopt_buildMeshlets returns meshlet count; resize arrays for bounds */
    const meshopt_Meshlet& m0 = meshlets[0];
    meshopt_Bounds b = meshopt_computeMeshletBounds(&meshlet_vertices[m0.vertex_offset], &meshlet_triangles[m0.triangle_offset],
                                                   m0.triangle_count, positions.data(), size_t(V), sizeof(float) * 3);
    r.meshlets = mc;
    r.triangles = meshlets[mc - 1].triangle_offset + meshlets[mc - 1].triangle_count;
    r.bound_radius = b.radius;

    // Simplification with attribute (UV) weights.
    std::vector<unsigned int> simplified(indices.size());
    float attr_weights[2] = {0.5f, 0.25f};
    size_t target = indices.size() / 2;
    size_t sc = meshopt_simplifyWithAttributes(simplified.data(), indices.data(), indices.size(),
                                               positions.data(), size_t(V), sizeof(float) * 3,
                                               uvs.data(), sizeof(float) * 2, attr_weights, 2, nullptr,
                                               target, 0.01f, 0, nullptr);
    r.simplified_indices = sc;
    r.ok = (mc > 0 && b.radius > 0.0f && sc > 0 && sc < indices.size());
    return r;
}

} // namespace rtwh
