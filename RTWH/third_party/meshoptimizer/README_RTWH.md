# meshoptimizer (vendored, static)

- Upstream: https://github.com/zeux/meshoptimizer (tag `v1.3`, `MESHOPTIMIZER_VERSION` 1030)
- License: MIT (see `LICENSE.md`)
- Usage: compiled statically into `dxgi.dll` (no runtime DLL). Initial subset:
  `clusterizer.cpp`, `meshletutils.cpp`, `simplifier.cpp`, `indexgenerator.cpp`,
  `vcacheoptimizer.cpp`, `overdrawoptimizer.cpp`, `vfetchoptimizer.cpp`,
  `allocator.cpp`, `indexanalyzer.cpp`, plus `meshoptimizer.h`.
- Wrapper/self-test: `src/proxy/rtwh_meshopt.{h,cpp}` — called at hook init and logged
  as `meshopt: v1030 selftest ok=1 ...` in the trace.
- Planned use: `wmesh` geometry cache (meshlet/cluster bounds + cones, attribute-aware
  simplified LOD chain), `wlod` native-LOD anti-pop (Tier 2 continuous LOD), `wcull`
  Fix 2 GPU culling bounds. Raw game meshes are decoded at runtime only; nothing is
  redistributed.
