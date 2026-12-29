// RTWH M2.7: native LOD popping attenuation (Tier 1 hold/replay with camera-patched constants).
//
// Root cause (M2.5a): for the diagnosed tree family the engine swaps a detailed group of four large
// opaque GBuffer draws for a 6-index billboard proxy at close range. The detailed draws' vertex-shader
// constant buffer holds BOTH per-frame camera matrices (mW2P at bytes 0..63, vmPrevW2P at bytes 208..271)
// and the per-draw static world matrix (mL2W at bytes 112..207); the pixel-shader CB holds material
// constants plus the per-frame view matrix (mWV at bytes 16..63).
//
// Strategy: snapshot the detailed draws' full command-list state while they are still drawn natively,
// plus a CPU copy of their CB data and a recovered projection matrix P = mW2P * inv(mWV). When the
// engine substitutes the proxy, replay the saved detailed draws with freshly built CBs:
//   VS CB: saved L2W + current-frame mW2P/vmPrevW2P taken from the proxy's own current-frame VS CB
//          (same VS shader / CB layout).
//   PS CB: saved material constants + current-frame mWV = inv(P) * mW2P_cur (validated orthonormal).
// The patched CBs live in a private shader-visible descriptor heap + upload ring owned by rtwh_lod_cb.
// Every step fails closed to the native proxy draw when a layout/descriptor validation fails.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include "rtwh_lod.h"
#include "rtwh_lod_cb.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <vector>

namespace rtwh {

namespace {

uint64_t FnvBytes(uint64_t h, const void* data, size_t len)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

template <typename T>
uint64_t FnvVal(uint64_t h, const T& v)
{
    return FnvBytes(h, &v, sizeof(T));
}

struct DrawKey
{
    uint64_t vs = 0, ps = 0, vb_va = 0, ib_va = 0;
    uint32_t idx = 0, idx_fmt = 0, stride = 0, start_index = 0, inst = 0, start_instance = 0;
    int32_t base_vertex = 0;
    // Placement identity (quantized VS-CB mL2W world-matrix fingerprint). 0 when not tracked
    // (preset-only modes) or when no valid VS camera/world CB layout was available.
    uint64_t mat = 0;
    bool operator==(const DrawKey& o) const
    {
        return vs == o.vs && ps == o.ps && vb_va == o.vb_va && ib_va == o.ib_va && idx == o.idx &&
               idx_fmt == o.idx_fmt && stride == o.stride && start_index == o.start_index &&
               inst == o.inst && start_instance == o.start_instance && base_vertex == o.base_vertex &&
               mat == o.mat;
    }
};

struct DrawKeyHash
{
    size_t operator()(const DrawKey& k) const
    {
        uint64_t h = 14695981039346656037ULL;
        h = FnvVal(h, k.vs);
        h = FnvVal(h, k.ps);
        h = FnvVal(h, k.vb_va);
        h = FnvVal(h, k.ib_va);
        h = FnvVal(h, k.idx);
        h = FnvVal(h, k.idx_fmt);
        h = FnvVal(h, k.stride);
        h = FnvVal(h, k.start_index);
        h = FnvVal(h, k.inst);
        h = FnvVal(h, k.start_instance);
        h = FnvVal(h, k.base_vertex);
        h = FnvVal(h, k.mat);
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

DrawKey KeyFromInfo(const LodDrawInfo& i)
{
    DrawKey k;
    k.vs = i.vs;
    k.ps = i.ps;
    k.vb_va = i.vb_va;
    k.ib_va = i.ib_va;
    k.idx = i.idx;
    k.idx_fmt = i.idx_fmt;
    k.stride = i.stride;
    k.start_index = i.start_index;
    k.inst = i.inst;
    k.start_instance = i.start_instance;
    k.base_vertex = i.base_vertex;
    return k;
}

// Signature of a detailed draw without VA identity (used by the generic watch list).
struct SigKey
{
    uint64_t vs = 0, ps = 0;
    uint32_t idx = 0, stride = 0;
    bool operator==(const SigKey& o) const
    {
        return vs == o.vs && ps == o.ps && idx == o.idx && stride == o.stride;
    }
};

struct SigKeyHash
{
    size_t operator()(const SigKey& k) const
    {
        uint64_t h = 14695981039346656037ULL;
        h = FnvVal(h, k.vs);
        h = FnvVal(h, k.ps);
        h = FnvVal(h, k.idx);
        h = FnvVal(h, k.stride);
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

SigKey SigOf(const DrawKey& k)
{
    return SigKey{k.vs, k.ps, k.idx, k.stride};
}

// ---- Preset band T (build-fingerprinted to live runs 8b/9, Fuyufusagi Fort) ----
constexpr uint64_t kTreeVS_A = 0x8da84775d1a6df4dULL;
constexpr uint64_t kTreePS_A = 0xf9f98457b5a9c9fcULL;
constexpr uint64_t kTreeVS_B = 0x7267cf421dd2b046ULL;
constexpr uint64_t kTreePS_B = 0xa02f808c313df64dULL;
constexpr uint64_t kTreeVS_C = 0x6e77527a5090af61ULL;
constexpr uint64_t kTreePS_C = 0xb20be35459a2018cULL;
constexpr uint64_t kProxyVS = 0x6e77527a5090af61ULL;
constexpr uint64_t kProxyPS = 0x95e232e309da5e12ULL;

struct PresetDetail
{
    uint64_t vs, ps;
    uint32_t idx, stride;
};
constexpr PresetDetail kPresetTDetailed[4] = {
    {kTreeVS_A, kTreePS_A, 232500, 32},
    {kTreeVS_B, kTreePS_B, 246945, 36},
    {kTreeVS_B, kTreePS_B, 60387, 36},
    {kTreeVS_C, kTreePS_C, 82500, 32},
};

constexpr uint32_t kMinStableStruct = 2; // require >= 3 consecutive natively drawn frames with identical structure
constexpr int64_t kPresetOrdinalWindow = 64; // opaque draw-ordinal distance for preset proxy<->detailed matching
constexpr uint64_t kMaxHoldAgeFrames = 40000; // ~10-15 min max hold using a stale snapshot (pinned VB/IB + AddRef'd state)
constexpr uint32_t kMaxFamilyDetailed = 16;
constexpr uint32_t kMaxProxyIdx = 24;
constexpr int64_t kMaxOrdinalDist = 128;
constexpr uint64_t kMinFamilyIdxSum = 50000;

bool IsOpaqueCandidateKey(const DrawKey& k)
{
    return k.idx >= 1000 && k.inst == 1 && k.stride > 0;
}

bool IsProxyLikeKey(const DrawKey& k)
{
    return k.idx >= 1 && k.idx <= kMaxProxyIdx && k.inst == 1 && k.stride > 0;
}

bool IsPresetTProxy(const LodDrawInfo& i)
{
    return i.is_opaque && i.has_vb && i.has_ib && i.vs == kProxyVS && i.ps == kProxyPS && i.idx == 6 &&
           i.stride == 32 && i.inst == 1;
}

bool IsPresetTDetailedSig(const LodDrawInfo& i)
{
    if (i.inst != 1)
        return false;
    for (const PresetDetail& d : kPresetTDetailed)
        if (i.vs == d.vs && i.ps == d.ps && i.idx == d.idx && i.stride == d.stride)
            return true;
    return false;
}

bool IsPresetTDetailedSigKey(const SigKey& s)
{
    for (const PresetDetail& d : kPresetTDetailed)
        if (s.vs == d.vs && s.ps == d.ps && s.idx == d.idx && s.stride == d.stride)
            return true;
    return false;
}

// ---- small matrix helpers: column-vector math, row-major double[16] (m[r*4+c]) ----

bool AllFinite(const double* v, int n)
{
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i]))
            return false;
    return true;
}

double MaxAbs(const double* v, int n)
{
    double m = 0.0;
    for (int i = 0; i < n; ++i)
    {
        double a = std::fabs(v[i]);
        if (a > m)
            m = a;
    }
    return m;
}

bool MatMul4(const double* a, const double* b, double* out)
{
    if (!AllFinite(a, 16) || !AllFinite(b, 16))
        return false;
    double t[16];
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            double s = 0.0;
            for (int k = 0; k < 4; ++k)
                s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    }
    if (!AllFinite(t, 16))
        return false;
    std::memcpy(out, t, sizeof(t));
    return true;
}

bool MatInv4(const double* m, double* out)
{
    if (!AllFinite(m, 16))
        return false;
    double a[4][8];
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
            a[r][c] = m[r * 4 + c];
        for (int c = 0; c < 4; ++c)
            a[r][4 + c] = (r == c) ? 1.0 : 0.0;
    }
    for (int c = 0; c < 4; ++c)
    {
        int piv = c;
        double best = std::fabs(a[c][c]);
        for (int r = c + 1; r < 4; ++r)
        {
            double v = std::fabs(a[r][c]);
            if (v > best)
            {
                best = v;
                piv = r;
            }
        }
        if (!(best > 1e-13))
            return false;
        if (piv != c)
            for (int j = 0; j < 8; ++j)
                std::swap(a[c][j], a[piv][j]);
        double d = a[c][c];
        for (int j = 0; j < 8; ++j)
            a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
        {
            if (r == c)
                continue;
            double f = a[r][c];
            if (f == 0.0)
                continue;
            for (int j = 0; j < 8; ++j)
                a[r][j] -= f * a[c][j];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = a[r][4 + c];
    return AllFinite(out, 16);
}

// Orthogonal rows with independent (possibly different, non-unit) lengths: world matrices may carry
// non-uniform object scale (e.g., stretched architecture meshes), so only orthogonality is required.
bool IsScaledOrthonormal3(const double* m, double tol)
{
    double n[3];
    for (int i = 0; i < 3; ++i)
    {
        double s = 0.0;
        for (int j = 0; j < 3; ++j)
            s += m[i * 4 + j] * m[i * 4 + j];
        n[i] = std::sqrt(s);
        if (!(n[i] > 0.02) || n[i] > 1e4)
            return false;
    }
    for (int i = 0; i < 3; ++i)
    {
        for (int j = i + 1; j < 3; ++j)
        {
            double d = 0.0;
            for (int k = 0; k < 3; ++k)
                d += m[i * 4 + k] * m[j * 4 + k];
            if (std::fabs(d) > tol * n[i] * n[j])
                return false;
        }
    }
    return true;
}

bool IsOrthonormal3(const double* m, double tol)
{
    for (int i = 0; i < 3; ++i)
    {
        double n = 0.0;
        for (int j = 0; j < 3; ++j)
            n += m[i * 4 + j] * m[i * 4 + j];
        if (std::fabs(std::sqrt(n) - 1.0) > tol)
            return false;
        for (int j = i + 1; j < 3; ++j)
        {
            double d = 0.0;
            for (int k = 0; k < 3; ++k)
                d += m[i * 4 + k] * m[j * 4 + k];
            if (std::fabs(d) > tol)
                return false;
        }
    }
    return true;
}

void VsCbToFloats(const uint8_t* b, double f[68])
{
    float tmp[68];
    std::memcpy(tmp, b, sizeof(tmp));
    for (int i = 0; i < 68; ++i)
        f[i] = double(tmp[i]);
}

void PsCbToFloats(const uint8_t* b, double f[17])
{
    float tmp[17];
    std::memcpy(tmp, b, sizeof(tmp));
    for (int i = 0; i < 17; ++i)
        f[i] = double(tmp[i]);
}

// VS $Globals layouts observed in this build (from shader dumps):
//   L0: mW2P @0,  mL2WT @64,  mL2W @112, vmPrevW2P @208   (8da84775, 6e77527a, ...)
//   L1: texIdx @0, mW2P @16, mL2WT @80, mL2W @128, vmPrevW2P @224  (7267cf42, ...)
//   L2: mW2P @0,  mL2WT @64,  mL2W @112 (no vmPrevW2P; CB is 160 B)  (e944f14c, ...)
struct VsCbLayout
{
    uint32_t mw2p, l2wt, l2w, prev;
    bool has_prev;
};
constexpr uint32_t kVsCbLayoutCount = 3;
constexpr VsCbLayout kVsCbLayouts[kVsCbLayoutCount] = {{0, 64, 112, 208, true},
                                                       {16, 80, 128, 224, true},
                                                       {0, 64, 112, 0, false}};
constexpr uint32_t kVsCbReadLen = 288; // max(prev + 64) across layouts
constexpr uint32_t kVsCbMinRead = 160; // L2 layout size (mW2P + mL2WT + mL2W)

void ReadCbFloats(const uint8_t* b, uint32_t byteOff, double* out, int n)
{
    float tmp[32];
    std::memcpy(tmp, b + byteOff, size_t(n) * sizeof(float));
    for (int i = 0; i < n; ++i)
        out[i] = double(tmp[i]);
}

bool ValidateVsCbLayoutAt(const uint8_t* b, uint32_t len, const VsCbLayout& L, const char** why)
{
    if (why)
        *why = "ok";
    const uint32_t need = L.has_prev ? L.prev + 64 : L.l2w + 48;
    if (len < need)
    {
        if (why) *why = "size";
        return false;
    }
    double w2p[16];
    ReadCbFloats(b, L.mw2p, w2p, 16);
    bool z = true;
    for (int i = 0; i < 16; ++i)
        if (w2p[i] != 0.0)
        {
            z = false;
            break;
        }
    if (z)
    {
        if (why) *why = "w2p_zero";
        return false;
    }
    if (!AllFinite(w2p, 16) || MaxAbs(w2p, 16) > 1e8)
    {
        if (why) *why = "w2p_range";
        return false;
    }
    double l2wt[12], l2w[24];
    ReadCbFloats(b, L.l2wt, l2wt, 12);
    ReadCbFloats(b, L.l2w, l2w, 24);
    bool z2 = true;
    for (int i = 0; i < 24; ++i)
        if (l2w[i] != 0.0)
        {
            z2 = false;
            break;
        }
    if (z2)
    {
        if (why) *why = "zero";
        return false;
    }
    if (!AllFinite(l2w, 24) || !AllFinite(l2wt, 12))
    {
        if (why) *why = "nan";
        return false;
    }
    double l2w16[16] = {l2w[0], l2w[1], l2w[2], l2w[3], l2w[4], l2w[5], l2w[6], l2w[7],
                        l2w[8], l2w[9], l2w[10], l2w[11], 0, 0, 0, 1};
    if (!IsScaledOrthonormal3(l2w16, 0.03))
    {
        if (why) *why = "l2w_orth";
        return false;
    }
    for (int i = 0; i < 3; ++i)
        if (std::fabs(l2w[4 * i + 3]) > 2e6)
        {
            if (why) *why = "l2w_trans";
            return false;
        }
    // mL2W[3..5] duplicates mL2W[0..2]
    for (int i = 0; i < 12; ++i)
        if (std::fabs(l2w[12 + i] - l2w[i]) > 5e-3)
        {
            if (why) *why = "dup";
            return false;
        }
    // mL2WT: same 3x3 rotation (or its transpose; scaled or unit), zero last column
    bool same = true, transposed = true, sameNorm = true, transposedNorm = true;
    for (int i = 0; i < 3; ++i)
    {
        double rn16 = 0.0, rn28 = 0.0;
        for (int j = 0; j < 3; ++j)
        {
            rn16 += l2wt[4 * i + j] * l2wt[4 * i + j];
            rn28 += l2w[4 * i + j] * l2w[4 * i + j];
        }
        rn16 = std::sqrt(rn16);
        rn28 = std::sqrt(rn28);
        if (rn16 < 1e-6 || rn28 < 1e-6)
            sameNorm = transposedNorm = false;
        for (int j = 0; j < 3; ++j)
        {
            if (std::fabs(l2wt[4 * i + j] - l2w[4 * i + j]) > 3e-2)
                same = false;
            if (std::fabs(l2wt[4 * i + j] - l2w[4 * j + i]) > 3e-2)
                transposed = false;
            if (rn16 >= 1e-6 && rn28 >= 1e-6)
            {
                if (std::fabs(l2wt[4 * i + j] / rn16 - l2w[4 * i + j] / rn28) > 3e-2)
                    sameNorm = false;
                if (std::fabs(l2wt[4 * i + j] / rn16 - l2w[4 * j + i] / rn28) > 3e-2)
                    transposedNorm = false;
            }
        }
        if (std::fabs(l2wt[4 * i + 3]) > 1e-2)
            same = transposed = sameNorm = transposedNorm = false;
    }
    if (!same && !transposed && !sameNorm && !transposedNorm)
    {
        if (why) *why = "l2wt";
        return false;
    }
    if (L.has_prev)
    {
        double prev[16];
        ReadCbFloats(b, L.prev, prev, 16);
        bool pz = true;
        for (int i = 0; i < 16; ++i)
            if (prev[i] != 0.0)
            {
                pz = false;
                break;
            }
        if (!AllFinite(prev, 16) || MaxAbs(prev, 16) > 1e8)
        {
            if (why) *why = "prev_range";
            return false;
        }
        if (pz)
        {
            if (why) *why = "prev_zero";
            return false;
        }
    }
    return true;
}

bool ValidateVsCbLayoutAuto(const uint8_t* b, uint32_t len, uint32_t* outLayout, const char** why)
{
    if (outLayout)
        *outLayout = 0xFFFFFFFFu;
    // Layouts 0/1 require vmPrevW2P at the tail; prefer them before L2 (no-prev) so a full 288-byte
    // CB never silently matches L2 when its tail is wrong.
    const char* w[3] = {nullptr, nullptr, nullptr};
    for (uint32_t i = 0; i < kVsCbLayoutCount; ++i)
    {
        if (ValidateVsCbLayoutAt(b, len, kVsCbLayouts[i], &w[i]))
        {
            if (outLayout)
                *outLayout = i;
            if (why)
                *why = "ok";
            return true;
        }
    }
    if (why)
    {
        static thread_local char buf[96];
        std::snprintf(buf, sizeof(buf), "L0:%s/L1:%s/L2:%s", w[0] ? w[0] : "?", w[1] ? w[1] : "?",
                      w[2] ? w[2] : "?");
        *why = buf;
    }
    return false;
}

// PS $Globals: view matrix mWV[3] (48 B) sits at different offsets depending on material params:
//   16 (95e232e3, b20be354, ...), 80 (f9f98457: vEye/cSpec/vDithAlp/vOcRange/vOcTarget before),
//   112 (a02f808c: cSpec + vMMPrms[6] before).
constexpr uint32_t kPsWvOffsets[3] = {16, 80, 112};

bool ValidatePsWvAt(const uint8_t* b, uint32_t len, uint32_t off, const char** why)
{
    if (why)
        *why = "ok";
    if (len < off + 48)
    {
        if (why) *why = "size";
        return false;
    }
    double wv[12];
    ReadCbFloats(b, off, wv, 12);
    bool z = true;
    for (int i = 0; i < 12; ++i)
        if (wv[i] != 0.0)
        {
            z = false;
            break;
        }
    if (z)
    {
        if (why) *why = "zero";
        return false;
    }
    if (!AllFinite(wv, 12))
    {
        if (why) *why = "nan";
        return false;
    }
    double wv16[16] = {wv[0], wv[1], wv[2], wv[3], wv[4], wv[5], wv[6], wv[7], wv[8], wv[9], wv[10], wv[11], 0, 0, 0, 1};
    if (!IsOrthonormal3(wv16, 0.03))
    {
        if (why) *why = "wv_orth";
        return false;
    }
    for (int i = 0; i < 3; ++i)
        if (std::fabs(wv[4 * i + 3]) > 2e7)
        {
            if (why) *why = "wv_trans";
            return false;
        }
    return true;
}

bool ValidatePsCbLayoutAuto(const uint8_t* b, uint32_t len, uint32_t* outWvOff, const char** why)
{
    if (outWvOff)
        *outWvOff = 0xFFFFFFFFu;
    const char* last = "none";
    for (uint32_t off : kPsWvOffsets)
    {
        const char* w = nullptr;
        if (ValidatePsWvAt(b, len, off, &w))
        {
            if (outWvOff)
                *outWvOff = off;
            if (why)
                *why = "ok";
            return true;
        }
        last = w ? w : "none";
    }
    if (why)
        *why = last;
    return false;
}

// mW2P in CB memory stores float4 j = column j of the math matrix (column-major).
void W2PMemToMath(const uint8_t* mem, double out[16])
{
    float m[16];
    std::memcpy(m, mem, sizeof(m));
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = double(m[c * 4 + r]);
}

// mWV in CB memory stores float4 row r = row r of the math matrix (3 rows, implicit [0,0,0,1]).
void WvMemToMath(const uint8_t* mem, double out[16])
{
    float m[12];
    std::memcpy(m, mem, sizeof(m));
    for (int i = 0; i < 12; ++i)
        out[i] = double(m[i]);
    out[12] = out[13] = out[14] = 0.0;
    out[15] = 1.0;
}

void WvMathToMem(const double wv[16], uint8_t* mem)
{
    float m[12];
    for (int i = 0; i < 12; ++i)
        m[i] = float(wv[i]);
    std::memcpy(mem, m, sizeof(m));
}

bool ValidateProjection(const double P[16])
{
    if (!AllFinite(P, 16) || MaxAbs(P, 16) > 1e6)
        return false;
    if (std::fabs(P[15]) > 0.05 || std::fabs(std::fabs(P[14]) - 1.0) > 0.05)
        return false;
    if (std::fabs(P[12]) > 0.05 || std::fabs(P[13]) > 0.05)
        return false;
    return true;
}

bool ValidateViewMat(const double V[16])
{
    if (!AllFinite(V, 16) || !IsOrthonormal3(V, 0.03))
        return false;
    if (std::fabs(V[12]) > 0.05 || std::fabs(V[13]) > 0.05 || std::fabs(V[14]) > 0.05 || std::fabs(V[15] - 1.0) > 0.05)
        return false;
    for (int i = 0; i < 3; ++i)
        if (std::fabs(V[i * 4 + 3]) > 2e7)
            return false;
    return true;
}

void Emit(std::vector<std::string>* outLogs, const char* fmt, ...)
{
    if (!outLogs)
        return;
    char buf[3200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    outLogs->push_back(buf);
}

} // namespace

struct LodManager::Impl
{
    struct ArgTable
    {
        uint8_t kind = 0;    // 0 none, 1 CBV table (volatile content), 2 other CBV-heap table, 3 sampler table
        uint8_t sampler = 0;
        uint8_t inc = 0;
        uint8_t vis = 0;     // D3D12_SHADER_VISIBILITY of the root parameter
        uint32_t offset = 0; // byte offset into Snapshot::table_blob
        uint32_t count = 0;
    };

    struct CbArg
    {
        uint32_t arg = 0;
        uint64_t va = 0;
        uint32_t size = 0;
    };

    struct Snapshot
    {
        bool valid = false;
        DrawKey key;
        LodState state;
        uint64_t struct_hash = 0;
        uint64_t quick_hash = 0; // lightweight LodState-only hash to skip redundant full snapshot updates
        uint64_t last_frame = 0;
        uint32_t seen = 0;
        uint32_t stable_struct = 0;
        uint32_t last_ordinal = 0;
        uint32_t idx = 0, inst = 0;

        bool cb_ready = false;
        uint32_t vs_arg = 0xFFFFFFFFu, ps_arg = 0xFFFFFFFFu;
        uint8_t vs_cb[kVsCbReadLen] = {};
        uint8_t vs_layout = 0;            // index into kVsCbLayouts
        uint8_t ps_cb[68] = {};
        uint32_t ps_wv_off = 0xFFFFFFFFu; // byte offset of mWV[3] inside PS $Globals (0xFFFFFFFF = unknown)
        double proj[16] = {};
        bool proj_valid = false;
        std::vector<ArgTable> arg_tables; // per root arg (kind==1 entries captured)
        std::vector<uint8_t> table_blob;  // raw snapshot of all descriptor tables (engine heap bytes)
        std::vector<CbArg> cb_args;       // resolver-ready CBV tables (arg index, GPU VA, size)
        std::vector<uint8_t> ps_cb_full;  // raw PS $Globals CB snapshot (256/512 B)
        uint32_t ps_size = 0;
        bool cb_pending = false;          // draw-time CB read failed; retry at frame boundary
        uint8_t retry_logged = 0;
        uint32_t stab_mask = 0;           // hash-field difference mask vs previous frame (0 = stable)
        bool stab_logged = false;
        uint8_t vb_used_mask = 0xFF;      // input-layout VB slots used by the PSO (others ignored)
        uint8_t stage_mask = 0xFF;        // shader stages present in the PSO (1=VS,2=HS,4=DS,8=GS,16=PS)

        ID3D12Resource* pin_vb = nullptr;
        ID3D12Resource* pin_ib = nullptr;
        bool pinned = false;
        bool held_by_family = false;
        uint64_t fail_logged_mask = 0;

        void ReleasePins()
        {
            if (pin_vb)
            {
                pin_vb->Release();
                pin_vb = nullptr;
            }
            if (pin_ib)
            {
                pin_ib->Release();
                pin_ib = nullptr;
            }
            pinned = false;
        }
        void ReleaseRefs()
        {
            if (state.pso)
            {
                state.pso->Release();
                state.pso = nullptr;
            }
            if (state.root_sig)
            {
                state.root_sig->Release();
                state.root_sig = nullptr;
            }
            ReleasePins();
        }
    };

    struct Family
    {
        DrawKey proxy;
        std::vector<DrawKey> detailed;
        uint64_t learned_frame = 0;
        bool preset = false;
        uint32_t idx_sum = 0;
        uint32_t replay_hits = 0;
        uint32_t replays = 0;
        uint32_t fallback_count = 0;
        uint64_t placement_mat = 0; // nonzero for auto placement-keyed families
    };

    struct FrameRec
    {
        uint32_t count = 0;
        uint32_t ordinal = 0;
        uint32_t nord = 0;
        uint32_t ords[8] = {};
        // per-occurrence quantized VS-CB mL2W world-matrix fingerprints (matdisc mode; up to 4)
        uint64_t mat_hash[4] = {};
        float mat_tr[4][3] = {};
        uint8_t nmat = 0;
    };

    mutable std::recursive_mutex mtx;
    LodMode mode = LodMode::Off;
    LodReplayApi api{};
    bool api_ready = false;
    bool generic_enabled = false;  // experimental auto-discovery/replay (config lod_generic; default off)
    bool discover_enabled = false; // lightweight swap-event logging for offline analysis (config lod_discover)
    bool matdisc_enabled = false;  // world-matrix matched proxy/detailed exit logging (config lod_matdisc)
    bool place_enabled = false;    // placement-group LOD downgrade transition logging (config lod_place)
    bool auto_enabled = false;     // automatic placement-keyed family learning + hold/replay (config lod_auto)
    std::unordered_set<DrawKey, DrawKeyHash> auto_watch_keys; // detailed keys of observed downgrades (incl. mat)
    struct AutoPending
    {
        DrawKey proxy;
        std::vector<DrawKey> detailed;
        uint64_t first_frame = 0;
        uint32_t swaps = 0;
    };
    uint64_t auto_rounds = 0;
    std::unordered_map<uint64_t, AutoPending> auto_pending; // placement matrix -> pending detailed/proxy
    std::unordered_map<uint64_t, uint64_t> auto_last_replay; // placement matrix -> last frame replayed
    uint64_t auto_families = 0;
    uint64_t auto_pending_seen = 0;
    uint64_t auto_watch_hits = 0;
    // Caches for placement fingerprinting: root signature -> first VERTEX table arg, and
    // (PSO, VS table handle) -> world matrix fingerprint. Avoids re-reading/validating the VS CB of
    // every static opaque draw every frame (main remaining CPU overhead in auto mode).
    struct MatFp
    {
        uint64_t hash = 0;
        float tr[3] = {};
    };
    // Order-independent multiset hash of a draw signature (vs/ps/idx/stride), used to recognize
    // detailed placement groups that downgrade to tiny proxies across placements/frames.
    static uint64_t Mix64(uint64_t x)
    {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }
    static uint64_t AutoSigOfKey(const DrawKey& k)
    {
        uint64_t h = 14695981039346656037ULL;
        h = FnvVal(h, k.vs);
        h = FnvVal(h, k.ps);
        h = FnvVal(h, k.idx);
        h = FnvVal(h, k.stride);
        return Mix64(h);
    }
    std::unordered_map<ID3D12RootSignature*, uint32_t> rs_vsarg_cache;
    std::unordered_map<uint64_t, MatFp> mat_fp_cache;
    uint64_t mat_fp_hits = 0;
    uint64_t mat_fp_misses = 0;
    uint64_t snap_full_updates = 0;
    // Signature-set level learning: only detailed groups whose (detailed) signature multiset has
    // actually been observed downgrading to a tiny proxy group are proactively snapshotted. This
    // keeps auto mode cheap (no snapshotting of every static prop) while still generalizing across
    // all placements of the same mesh family.
    std::unordered_set<uint64_t> auto_prone_sigs;
    uint64_t auto_prone_logged = 0;
    uint64_t disc_events = 0;
    uint64_t disc_logged = 0;
    uint64_t matdisc_events = 0;
    uint64_t matdisc_logged = 0;
    uint64_t matdisc_samples = 0;
    uint64_t matdisc_ok = 0;
    uint64_t place_transitions = 0;
    uint64_t place_logged = 0;
    uint64_t place_groups_seen = 0;

    uint64_t frame = 0;
    uint32_t cur_ordinal = 0;
    std::unordered_map<DrawKey, FrameRec, DrawKeyHash> cur, prev;
    std::unordered_map<DrawKey, Snapshot, DrawKeyHash> snaps;
    std::unordered_map<DrawKey, Family, DrawKeyHash> families;
    std::unordered_set<DrawKey, DrawKeyHash> family_keys; // detailed draw keys of learned families (always tracked)
    // Generic discovery: signatures of detailed draws seen exiting with a proxy entry. Bounded LRU
    // (max kMaxWatchSigs); oldest signatures are evicted when new exit groups appear so later meshes
    // (e.g. the castle staircase) still get watched and snapshotted.
    std::unordered_map<SigKey, uint64_t, SigKeyHash> watch_sigs; // sig -> LRU sequence
    std::deque<std::pair<SigKey, uint64_t>> watch_order;
    uint64_t watch_seq = 0;
    uint64_t watch_added = 0;
    uint64_t watch_evicted = 0;
    uint64_t generic_families = 0;
    std::unordered_map<void*, std::pair<uint32_t, uint32_t>> pso_cb_hints;
    std::set<std::string> logged_once;

    uint64_t draws_seen = 0;
    uint64_t candidates_tracked = 0;
    uint64_t proxy_like_seen = 0;
    uint64_t families_learned = 0;
    uint64_t proxy_hits = 0;
    uint64_t replays = 0;
    uint64_t suppressed = 0;
    uint64_t fallbacks = 0;
    uint64_t preset_fail_count = 0;
    uint64_t exit_diag_count = 0;
    uint64_t cb_boundary_checks = 0;
    uint64_t cb_ready_snaps = 0;
    uint64_t cb_deferred = 0;
    std::unordered_map<std::string, uint64_t> fb_reasons;
    std::unordered_map<std::string, uint64_t> dry_reasons;
    uint64_t snapshots_evicted = 0;

    void LogOnce(std::vector<std::string>* outLogs, const std::string& tag, const char* fmt, ...)
    {
        if (logged_once.size() > 512 || !logged_once.insert(tag).second)
            return;
        if (!outLogs)
            return;
        char buf[1600];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        outLogs->push_back(buf);
    }

    // ---- descriptor / CB resolution helpers ----

    bool TryResolveVsCbAt(const LodState& st, UINT argIdx, uint8_t out288[kVsCbReadLen], uint32_t* outLayout,
                          uint64_t* outVa, std::string* diag)
    {
        if (argIdx >= st.args.size())
        {
            if (diag) *diag = "arg_oob";
            return false;
        }
        const LodRootArg& a = st.args[argIdx];
        if (a.kind != 1 || !a.ptr)
        {
            if (diag) *diag = "not_table";
            return false;
        }
        bool isT = false;
        uint32_t ts = 0;
        if (!LodCbRootTableInfo(st.root_sig, argIdx, &isT, &ts) || !isT || ts == 0 || ts > 128)
        {
            if (diag) *diag = "table_info";
            return false;
        }
        bool isSampler = false;
        uint32_t avail = 0;
        if (!LodCbClassifyHandle(a.ptr, &isSampler, &avail) || isSampler || avail == 0)
        {
            if (diag) *diag = "handle_unclassified";
            return false;
        }
        uint64_t va = 0;
        uint32_t cbsize = 0;
        if (!LodCbResolveCbv(a.ptr, &va, &cbsize))
        {
            if (diag) *diag = "cbv_unresolved";
            return false;
        }
        if (!va || (va & 0xFF) != 0 || cbsize < kVsCbMinRead)
        {
            if (diag) *diag = "va_invalid";
            return false;
        }
        const uint32_t rl = cbsize < kVsCbReadLen ? cbsize : kVsCbReadLen;
        uint8_t tmp[kVsCbReadLen] = {};
        if (!LodCbReadVa(va, tmp, rl))
        {
            if (diag) *diag = "va_unmapped";
            return false;
        }
        uint32_t layout = 0xFFFFFFFFu;
        const char* why = nullptr;
        if (!ValidateVsCbLayoutAuto(tmp, rl, &layout, &why))
        {
            if (diag) *diag = std::string("layout(") + (why ? why : "?") + ")";
            return false;
        }
        std::memcpy(out288, tmp, kVsCbReadLen);
        if (outLayout)
            *outLayout = layout;
        if (outVa)
            *outVa = va;
        return true;
    }

    // Cheap hash of the recorded command-list state (no descriptor tables / CB reads). Used to skip
    // expensive UpdateSnapshot() refreshes for auto-watched static draws whose state is unchanged and
    // whose snapshot is already stable.
    uint64_t QuickStateHash(const LodState& st) const
    {
        uint64_t h = 14695981039346656037ULL;
        h = FnvVal(h, reinterpret_cast<uint64_t>(st.pso));
        h = FnvVal(h, reinterpret_cast<uint64_t>(st.root_sig));
        uint32_t n = static_cast<uint32_t>(st.args.size());
        h = FnvVal(h, n);
        for (uint32_t i = 0; i < n; ++i)
        {
            const LodRootArg& a = st.args[i];
            h = FnvVal(h, a.kind);
            h = FnvVal(h, a.overflow);
            h = FnvVal(h, a.num);
            h = FnvVal(h, a.offset);
            h = FnvVal(h, a.ptr);
            for (uint32_t j = 0; j < kLodMaxRootConsts; ++j)
                h = FnvVal(h, a.c[j]);
        }
        h = FnvVal(h, st.vb_bound_mask);
        h = FnvVal(h, static_cast<uint8_t>(st.vb_overflow ? 1 : 0));
        for (UINT i = 0; i < kLodMaxVb; ++i)
        {
            if (!(st.vb_bound_mask & (1u << i)))
                continue;
            h = FnvVal(h, st.vb[i].BufferLocation);
            h = FnvVal(h, st.vb[i].SizeInBytes);
            h = FnvVal(h, st.vb[i].StrideInBytes);
        }
        h = FnvVal(h, static_cast<uint8_t>(st.ib_bound ? 1 : 0));
        if (st.ib_bound)
        {
            h = FnvVal(h, st.ib.BufferLocation);
            h = FnvVal(h, st.ib.SizeInBytes);
            h = FnvVal(h, static_cast<uint32_t>(st.ib.Format));
        }
        h = FnvVal(h, st.topology);
        h = FnvVal(h, static_cast<uint8_t>(st.topology_bound ? 1 : 0));
        h = FnvVal(h, st.viewport_count);
        for (UINT i = 0; i < st.viewport_count && i < kLodMaxViewports; ++i)
        {
            h = FnvVal(h, st.viewports[i].TopLeftX);
            h = FnvVal(h, st.viewports[i].TopLeftY);
            h = FnvVal(h, st.viewports[i].Width);
            h = FnvVal(h, st.viewports[i].Height);
            h = FnvVal(h, st.viewports[i].MinDepth);
            h = FnvVal(h, st.viewports[i].MaxDepth);
        }
        h = FnvVal(h, st.scissor_count);
        for (UINT i = 0; i < st.scissor_count && i < kLodMaxScissors; ++i)
        {
            h = FnvVal(h, st.scissors[i].left);
            h = FnvVal(h, st.scissors[i].top);
            h = FnvVal(h, st.scissors[i].right);
            h = FnvVal(h, st.scissors[i].bottom);
        }
        return h;
    }

    // World-matrix fingerprint from a draw's VS CB (mL2W, layout L0/L1/L2). Used by the matdisc
    // diagnostic to pair a proxy draw with the detailed draws of the same placement: both carry the
    // same placement/world matrix, unlike unrelated camera-culled draws that exit in the same frame.
    bool DrawWorldFingerprint(const LodState& st, uint64_t* outHash, float outTr[3])
    {
        if (!st.root_sig || st.args.empty())
            return false;
        uint32_t vsArg = 0xFFFFFFFFu;
        auto rit = rs_vsarg_cache.find(st.root_sig);
        if (rit != rs_vsarg_cache.end())
        {
            vsArg = rit->second;
        }
        else
        {
            uint32_t cnt = 0;
            if (!LodCbRootFirstTableForVisibility(st.root_sig, D3D12_SHADER_VISIBILITY_VERTEX, &vsArg, &cnt))
                vsArg = 0xFFFFFFFFu;
            if (rs_vsarg_cache.size() < 4096)
                rs_vsarg_cache.emplace(st.root_sig, vsArg);
        }
        if (vsArg >= st.args.size() || st.args[vsArg].kind != 1)
            return false;
        const uint64_t vsHandle = st.args[vsArg].ptr;
        const uint64_t cacheKey = vsHandle * 1099511628211ULL ^
                                  (reinterpret_cast<uint64_t>(st.pso) * 0x9e3779b97f4a7c15ULL);
        auto cit = mat_fp_cache.find(cacheKey);
        if (cit != mat_fp_cache.end())
        {
            mat_fp_hits++;
            if (outHash)
                *outHash = cit->second.hash;
            if (outTr)
            {
                outTr[0] = cit->second.tr[0];
                outTr[1] = cit->second.tr[1];
                outTr[2] = cit->second.tr[2];
            }
            return true;
        }
        uint8_t buf[kVsCbReadLen] = {};
        uint32_t layout = 0xFFFFFFFFu;
        mat_fp_misses++;
        if (!TryResolveVsCbAt(st, vsArg, buf, &layout, nullptr, nullptr) || layout >= kVsCbLayoutCount)
            return false;
        const VsCbLayout& L = kVsCbLayouts[layout];
        float m[12];
        std::memcpy(m, buf + L.l2w, sizeof(m));
        for (int i = 0; i < 12; ++i)
            if (!std::isfinite(m[i]))
                return false;
        if (outTr)
        {
            outTr[0] = m[3];
            outTr[1] = m[7];
            outTr[2] = m[11];
        }
        uint64_t h = 14695981039346656037ULL;
        for (int i = 0; i < 12; ++i)
        {
            // Quantize to 1/64 to tolerate tiny float drift while keeping distinct placements apart.
            int64_t q = static_cast<int64_t>(std::llround(static_cast<double>(m[i]) * 64.0));
            h = FnvVal(h, q);
        }
        if (outHash)
            *outHash = h;
        if (mat_fp_cache.size() >= 8192)
            mat_fp_cache.clear();
        MatFp fp;
        fp.hash = h;
        fp.tr[0] = m[3];
        fp.tr[1] = m[7];
        fp.tr[2] = m[11];
        mat_fp_cache.emplace(cacheKey, fp);
        return true;
    }

    // Resolve descriptor tables + CBV candidate VAs (provenance). Does not require the CB bytes to be
    // populated yet: some engine CB slots (notably 256 B PS CBs) are filled after the draw is recorded.
    bool CaptureTablesAndCandidates(Snapshot& s, std::vector<std::string>* outLogs)
    {
        LodState& st = s.state;
        if (!st.pso || !st.root_sig)
            return false;
        for (UINT i = 0; i < st.args.size(); ++i)
        {
            const LodRootArg& a = st.args[i];
            if (a.overflow)
                return false;
            if ((a.kind >= 2 && a.kind <= 4) && a.ptr != 0)
            {
                LogOnce(outLogs, "rootview:" + std::to_string((uintptr_t)st.pso),
                        "lod: cb-fail pso=%p idx=%u reason=root_view_arg arg=%u kind=%u", (void*)st.pso, s.idx, i, (unsigned)a.kind);
                return false;
            }
        }
        std::vector<uint32_t> ts(st.args.size(), 0);
        for (UINT i = 0; i < st.args.size(); ++i)
        {
            if (st.args[i].kind != 1)
                continue;
            bool isT = false;
            uint32_t sz = 0;
            if (!LodCbRootTableInfo(st.root_sig, i, &isT, &sz) || !isT || sz == 0 || sz > 128)
            {
                LogOnce(outLogs, "tblinfo:" + std::to_string((uintptr_t)st.pso),
                        "lod: cb-fail pso=%p idx=%u vs=%016llx ps=%016llx reason=root_table_info arg=%u args=%zu",
                        (void*)st.pso, s.idx, (unsigned long long)s.key.vs, (unsigned long long)s.key.ps, i, st.args.size());
                return false;
            }
            ts[i] = sz;
        }

        std::vector<ArgTable> tabs(st.args.size());
        std::vector<uint8_t> blob;
        std::vector<CbArg> cb_args;
        for (UINT i = 0; i < st.args.size(); ++i)
        {
            const LodRootArg& a = st.args[i];
            if (a.kind != 1)
                continue;
            uint32_t count = ts[i];
            size_t off = blob.size();
            blob.resize(off + size_t(count) * 64);
            bool isSampler = false;
            uint32_t inc = 0;
            if (!LodCbReadTableRaw(a.ptr, count, blob.data() + off, &isSampler, &inc) || inc == 0 || inc > 64)
            {
                LogOnce(outLogs, "tabcap:" + std::to_string((uintptr_t)st.pso),
                        "lod: cb-fail pso=%p idx=%u vs=%016llx ps=%016llx reason=table_snapshot arg=%u",
                        (void*)st.pso, s.idx, (unsigned long long)s.key.vs, (unsigned long long)s.key.ps, i);
                return false;
            }
            blob.resize(off + size_t(count) * inc);
            ArgTable t;
            t.sampler = isSampler ? 1 : 0;
            t.inc = static_cast<uint8_t>(inc);
            uint8_t vis = 0;
            LodCbRootParamVisibility(st.root_sig, i, &vis);
            t.vis = vis;
            t.offset = static_cast<uint32_t>(off);
            t.count = count;
            if (isSampler)
            {
                t.kind = 3;
            }
            else
            {
                uint64_t cva = 0;
                uint32_t csz = 0;
                if (LodCbResolveCbv(a.ptr, &cva, &csz) && cva != 0 && (cva & 0xFF) == 0 && csz > 0)
                {
                    t.kind = 1;
                    cb_args.push_back(CbArg{i, cva, csz});
                }
                else
                {
                    t.kind = 2;
                }
            }
            tabs[i] = t;
        }
        s.arg_tables = std::move(tabs);
        s.table_blob = std::move(blob);
        s.cb_args = std::move(cb_args);
        return true;
    }

    void LogCbCandidates(Snapshot& s, bool boundary, std::vector<std::string>* outLogs)
    {
        char detail[1400];
        int off = 0;
        int shown = 0;
        for (const CbArg& c : s.cb_args)
        {
            if (shown >= 6 || off >= (int)sizeof(detail) - 170)
                break;
            const char* vw = (c.size >= kVsCbMinRead) ? "sz" : "small";
            const char* pw = (c.size >= 68) ? "sz" : "small";
            float f0[4] = {0, 0, 0, 0};
            float l2n = 0.0f;
            if (c.size >= kVsCbMinRead)
            {
                const uint32_t rl = c.size < kVsCbReadLen ? c.size : kVsCbReadLen;
                uint8_t t[kVsCbReadLen] = {};
                if (LodCbReadVa(c.va, t, rl))
                {
                    uint32_t lay = 0xFFFFFFFFu;
                    ValidateVsCbLayoutAuto(t, rl, &lay, &vw);
                    uint32_t mw = lay < kVsCbLayoutCount ? kVsCbLayouts[lay].mw2p : 0;
                    uint32_t l2 = lay < kVsCbLayoutCount ? kVsCbLayouts[lay].l2w : 112;
                    std::memcpy(f0, t + mw, sizeof(f0));
                    float r[3];
                    std::memcpy(r, t + l2, sizeof(r));
                    l2n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
                }
                else
                {
                    vw = "read";
                }
            }
            if (c.size >= 68)
            {
                uint32_t n = c.size < 512 ? c.size : 512;
                uint8_t t[512];
                if (LodCbReadVa(c.va, t, n))
                    ValidatePsCbLayoutAuto(t, n, nullptr, &pw);
                else
                    pw = "read";
            }
            off += std::snprintf(detail + off, sizeof(detail) - off,
                                 " [a%u va=%llx sz=%u vs=%s ps=%s f=%.3f/%.3f/%.3f/%.3f l2n=%.3f]",
                                 c.arg, (unsigned long long)c.va, c.size, vw, pw, f0[0], f0[1], f0[2], f0[3], l2n);
            shown++;
        }
        LogOnce(outLogs, std::string(boundary ? "cbpend:" : "cbdiag:") + std::to_string((uintptr_t)s.state.pso),
                "lod: %s pso=%p vs=%016llx ps=%016llx cands=%zu:%s", boundary ? "cb-pending" : "cb-diag",
                (void*)s.state.pso, (unsigned long long)s.key.vs, (unsigned long long)s.key.ps, s.cb_args.size(), detail);
    }

    // Validate the snapshot's VS/PS camera CBs. Args are identified by root-signature visibility
    // (first VERTEX/PIXEL descriptor table). VS: layout-auto-detected (L0/L1) camera/world layout check.
    // PS: raw $Globals CB bytes are saved for any 256/512 B PS CB; the view-matrix offset (16/80/112)
    // and projection P = W2P * inv(WV) are recovered when the layout matches a known variant.
    bool TryValidateCameraCbs(Snapshot& s, bool boundary, std::vector<std::string>* outLogs)
    {
        const LodState& st = s.state;
        if (!st.root_sig || s.cb_args.empty())
        {
            s.cb_pending = false;
            return false;
        }
        auto find_cand = [&](uint32_t arg) -> const CbArg* {
            for (const CbArg& c : s.cb_args)
                if (c.arg == arg)
                    return &c;
            return nullptr;
        };
        uint32_t vis_vs = 0xFFFFFFFFu, vis_ps = 0xFFFFFFFFu, vcnt = 0, pcnt = 0;
        if (!LodCbRootFirstTableForVisibility(st.root_sig, D3D12_SHADER_VISIBILITY_VERTEX, &vis_vs, &vcnt) ||
            vis_vs >= st.args.size() || st.args[vis_vs].kind != 1)
            vis_vs = 0xFFFFFFFFu;
        if (!LodCbRootFirstTableForVisibility(st.root_sig, D3D12_SHADER_VISIBILITY_PIXEL, &vis_ps, &pcnt) ||
            vis_ps >= st.args.size() || st.args[vis_ps].kind != 1)
            vis_ps = 0xFFFFFFFFu;

        bool vs_ok = false;
        uint8_t vsb[kVsCbReadLen] = {};
        uint32_t vs_layout = 0xFFFFFFFFu;
        uint32_t vs_arg = 0xFFFFFFFFu;
        auto try_vs = [&](const CbArg& c) -> bool {
            if (c.size < kVsCbMinRead)
                return false;
            const uint32_t rl = c.size < kVsCbReadLen ? c.size : kVsCbReadLen;
            uint8_t tmp[kVsCbReadLen] = {};
            uint32_t lay = 0xFFFFFFFFu;
            if (!LodCbReadVa(c.va, tmp, rl) || !ValidateVsCbLayoutAuto(tmp, rl, &lay, nullptr))
                return false;
            vs_ok = true;
            vs_layout = lay;
            vs_arg = c.arg;
            std::memcpy(vsb, tmp, kVsCbReadLen);
            return true;
        };
        const CbArg* vc = vis_vs != 0xFFFFFFFFu ? find_cand(vis_vs) : nullptr;
        if (vc)
            try_vs(*vc);
        if (!vs_ok)
        {
            for (const CbArg& c : s.cb_args)
            {
                if (c.arg == vis_ps)
                    continue;
                if (try_vs(c))
                    break;
            }
        }

        bool ps_ok = false;
        uint32_t ps_arg = 0xFFFFFFFFu;
        uint8_t psraw[512] = {};
        uint32_t pslen = 0;
        auto grab_ps = [&](const CbArg& c) -> bool {
            if (c.size < 16 || c.size > 512 || (c.size & 0xFF) != 0)
                return false;
            uint8_t tmp[512] = {};
            if (!LodCbReadVa(c.va, tmp, c.size))
                return false;
            bool nz = false;
            for (uint32_t i = 0; i < c.size; ++i)
                if (tmp[i])
                {
                    nz = true;
                    break;
                }
            if (!nz)
                return false;
            std::memcpy(psraw, tmp, c.size);
            pslen = c.size;
            return true;
        };
        const CbArg* pc = vis_ps != 0xFFFFFFFFu ? find_cand(vis_ps) : nullptr;
        if (pc && grab_ps(*pc))
        {
            ps_ok = true;
            ps_arg = pc->arg;
        }
        if (!ps_ok)
        {
            for (const CbArg& c : s.cb_args)
            {
                if (c.arg == vs_arg || c.arg == vis_vs)
                    continue;
                if (grab_ps(c))
                {
                    ps_ok = true;
                    ps_arg = c.arg;
                    break;
                }
            }
        }

        if (vs_ok && ps_ok)
        {
            bool p_ok = false;
            uint32_t wv_off = 0xFFFFFFFFu;
            if (vs_layout < kVsCbLayoutCount)
            {
                for (uint32_t cand : kPsWvOffsets)
                {
                    if (!ValidatePsWvAt(psraw, pslen, cand, nullptr))
                        continue;
                    double w2p_math[16], wv_math[16], wv_inv[16];
                    W2PMemToMath(vsb + kVsCbLayouts[vs_layout].mw2p, w2p_math);
                    WvMemToMath(psraw + cand, wv_math);
                    if (MatInv4(wv_math, wv_inv) && MatMul4(w2p_math, wv_inv, s.proj) && ValidateProjection(s.proj))
                    {
                        p_ok = true;
                        wv_off = cand;
                        break;
                    }
                }
            }
            s.vs_arg = vs_arg;
            s.ps_arg = ps_arg;
            s.vs_layout = static_cast<uint8_t>(vs_layout < kVsCbLayoutCount ? vs_layout : 0);
            s.ps_wv_off = wv_off;
            std::memcpy(s.vs_cb, vsb, kVsCbReadLen);
            s.ps_cb_full.assign(psraw, psraw + pslen);
            s.ps_size = pslen;
            s.proj_valid = p_ok;
            s.cb_ready = true;
            s.cb_pending = false;
            if (pso_cb_hints.size() < 2048)
                pso_cb_hints[static_cast<void*>(st.pso)] = {vs_arg, ps_arg};
            LogOnce(outLogs, "cbok:" + std::to_string((uintptr_t)st.pso),
                    "lod: cb-ok%s pso=%p idx=%u vs=%016llx ps=%016llx vs_arg=%u(lay%u) ps_arg=%u(sz%u wv@%u) proj_ok=%d P=[%.4f %.4f %.4f %.4f | %.4f %.5f]",
                    boundary ? "-deferred" : "", (void*)st.pso, s.idx, (unsigned long long)s.key.vs,
                    (unsigned long long)s.key.ps, vs_arg, vs_layout < kVsCbLayoutCount ? vs_layout : 99u, ps_arg, pslen,
                    wv_off == 0xFFFFFFFFu ? 999u : wv_off, p_ok ? 1 : 0, s.proj[0], s.proj[5],
                    s.proj[10], s.proj[11], s.proj[14], s.proj[15]);
            return true;
        }
        s.cb_pending = true;
        if (!boundary || s.retry_logged < 1)
        {
            LogCbCandidates(s, boundary, outLogs);
            if (boundary)
                s.retry_logged++;
        }
        return false;
    }

    void PinGeometry(Snapshot& s, const LodState& st)

    {
        ID3D12Resource* newVb = nullptr;
        ID3D12Resource* newIb = nullptr;
        if ((st.vb_bound_mask & 1) && st.vb[0].BufferLocation && st.vb[0].SizeInBytes)
        {
            ID3D12Resource* r = nullptr;
            uint64_t avail = 0;
            if (LodCbFindBuffer(st.vb[0].BufferLocation, &r, &avail))
            {
                if (r && avail >= st.vb[0].SizeInBytes)
                    newVb = r;
                else if (r)
                    r->Release();
            }
        }
        if (st.ib_bound && st.ib.BufferLocation && st.ib.SizeInBytes)
        {
            ID3D12Resource* r = nullptr;
            uint64_t avail = 0;
            if (LodCbFindBuffer(st.ib.BufferLocation, &r, &avail))
            {
                if (r && avail >= st.ib.SizeInBytes)
                    newIb = r;
                else if (r)
                    r->Release();
            }
        }
        // LodCbFindBuffer now returns an AddRef'd pointer; transfer that reference into the pin or
        // release the extra reference if the same resource was already pinned.
        if (newVb != s.pin_vb)
        {
            if (s.pin_vb)
                s.pin_vb->Release();
            s.pin_vb = newVb;
        }
        else if (newVb)
        {
            newVb->Release();
        }
        if (newIb != s.pin_ib)
        {
            if (s.pin_ib)
                s.pin_ib->Release();
            s.pin_ib = newIb;
        }
        else if (newIb)
        {
            newIb->Release();
        }
        s.pinned = (s.pin_vb != nullptr && s.pin_ib != nullptr);
    }

    bool ArgRelevant(ID3D12RootSignature* rs, size_t argIdx, uint8_t stageMask) const
    {
        if (stageMask == 0xFF)
            return true;
        uint8_t vis = 0;
        if (!LodCbRootParamVisibility(rs, static_cast<UINT>(argIdx), &vis))
            return true;
        switch (vis)
        {
        case D3D12_SHADER_VISIBILITY_VERTEX: return (stageMask & 1) != 0;
        case D3D12_SHADER_VISIBILITY_HULL: return (stageMask & 2) != 0;
        case D3D12_SHADER_VISIBILITY_DOMAIN: return (stageMask & 4) != 0;
        case D3D12_SHADER_VISIBILITY_GEOMETRY: return (stageMask & 8) != 0;
        case D3D12_SHADER_VISIBILITY_PIXEL: return (stageMask & 16) != 0;
        default: return true; // ALL / unknown
        }
    }

    uint32_t StabDiff(const LodState& a, const std::vector<ArgTable>& ta, const std::vector<uint8_t>& ba,
                      const LodState& b, const std::vector<ArgTable>& tb, const std::vector<uint8_t>& bb,
                      uint8_t vbMask, uint8_t stageMask, char* det, size_t detCap) const
    {
        uint32_t m = 0;
        size_t dl = 0;
        if (det && detCap)
            det[0] = 0;
        auto D = [&](const char* fmt, ...) {
            if (!det || dl >= detCap)
                return;
            va_list ap;
            va_start(ap, fmt);
            int n = vsnprintf(det + dl, detCap - dl, fmt, ap);
            va_end(ap);
            if (n > 0)
                dl += (size_t)n;
            if (dl > detCap)
                dl = detCap;
        };
        if (a.pso != b.pso)
        {
            m |= 0x1;
            D("pso ");
        }
        if (a.root_sig != b.root_sig)
        {
            m |= 0x2;
            D("rootsig ");
        }
        if (a.args.size() != b.args.size())
        {
            m |= 0x4;
            D("argc %zu->%zu ", a.args.size(), b.args.size());
        }
        else
        {
            for (size_t i = 0; i < a.args.size(); ++i)
            {
                if (!ArgRelevant(a.root_sig, i, stageMask))
                    continue; // root param for a shader stage this PSO does not have
                const LodRootArg& x = a.args[i];
                const LodRootArg& y = b.args[i];
                if (x.kind != y.kind || x.overflow != y.overflow || x.num != y.num || x.offset != y.offset ||
                    std::memcmp(x.c, y.c, sizeof(x.c)) != 0)
                {
                    m |= 0x4;
                    D("arg%zu:meta(k%u->%u n%u->%u off%u->%u) ", i, x.kind, y.kind, x.num, y.num, x.offset, y.offset);
                }
                if (x.kind != 1)
                {
                    if (x.ptr != y.ptr)
                    {
                        m |= 0x40;
                        D("arg%zu:ptr(%llx->%llx) ", i, (unsigned long long)x.ptr, (unsigned long long)y.ptr);
                    }
                    continue;
                }
                const bool ha = i < ta.size() && ta[i].kind != 0;
                const bool hb = i < tb.size() && tb[i].kind != 0;
                if (!hb)
                {
                    m |= 0x2000;
                    D("arg%zu:nocap ", i);
                    continue;
                }
                if (!ha || ta[i].kind != tb[i].kind || ta[i].count != tb[i].count || ta[i].inc != tb[i].inc)
                {
                    m |= 0x10;
                    D("arg%zu:tabmeta(k%u->%u c%u->%u) ", i, ha ? ta[i].kind : 0u, tb[i].kind, ha ? ta[i].count : 0u, tb[i].count);
                    continue;
                }
                if (tb[i].kind == 1)
                    continue; // CBV tables: handles/content are per-frame volatile
                // Only the pixel-stage (or all-stage) bindings are content-checked: other stages' SRV
                // tables can point at shared per-frame streams the shader does not consume.
                if (!(tb[i].vis == D3D12_SHADER_VISIBILITY_PIXEL || tb[i].vis == D3D12_SHADER_VISIBILITY_ALL))
                    continue;
                // Only the first descriptor (the shader's slot 0 binding) is compared; the rest of a
                // root-table range may contain ring leftovers that legitimately change every frame.
                size_t na = size_t(ta[i].count) * ta[i].inc;
                size_t nb = size_t(tb[i].count) * tb[i].inc;
                size_t cmp = (nb < (size_t)tb[i].inc) ? nb : (size_t)tb[i].inc;
                if (na != nb || size_t(ta[i].offset) + cmp > ba.size() || size_t(tb[i].offset) + cmp > bb.size())
                {
                    m |= 0x10;
                    D("arg%zu:tabrange ", i);
                }
                else if (std::memcmp(ba.data() + ta[i].offset, bb.data() + tb[i].offset, cmp) != 0)
                {
                    uint64_t o0 = 0, n0 = 0;
                    if (cmp >= 8)
                    {
                        std::memcpy(&o0, ba.data() + ta[i].offset, 8);
                        std::memcpy(&n0, bb.data() + tb[i].offset, 8);
                    }
                    m |= (tb[i].kind == 3) ? 0x20 : 0x10;
                    D("arg%zu:tab(k%u c%u %016llx->%016llx) ", i, tb[i].kind, tb[i].count,
                      (unsigned long long)o0, (unsigned long long)n0);
                }
            }
        }
        if ((a.vb_bound_mask & vbMask) != (b.vb_bound_mask & vbMask) || a.vb_overflow != b.vb_overflow)
        {
            m |= 0x80;
            D("vbmask(%x->%x ovf%u->%u) ", a.vb_bound_mask & vbMask, b.vb_bound_mask & vbMask, a.vb_overflow ? 1 : 0,
              b.vb_overflow ? 1 : 0);
        }
        for (UINT i = 0; i < kLodMaxVb; ++i)
        {
            if (!(vbMask & (1u << i)))
                continue;
            if ((a.vb_bound_mask & (1u << i)) != (b.vb_bound_mask & (1u << i)))
                continue;
            if (!(a.vb_bound_mask & (1u << i)))
                continue;
            if (a.vb[i].BufferLocation != b.vb[i].BufferLocation || a.vb[i].SizeInBytes != b.vb[i].SizeInBytes ||
                a.vb[i].StrideInBytes != b.vb[i].StrideInBytes)
            {
                m |= 0x80;
                D("vb%u(loc %llx->%llx sz %u->%u str %u->%u) ", i, (unsigned long long)a.vb[i].BufferLocation,
                  (unsigned long long)b.vb[i].BufferLocation, a.vb[i].SizeInBytes, b.vb[i].SizeInBytes,
                  a.vb[i].StrideInBytes, b.vb[i].StrideInBytes);
            }
        }
        if (a.ib_bound != b.ib_bound)
        {
            m |= 0x100;
            D("ibbound(%u->%u) ", a.ib_bound ? 1 : 0, b.ib_bound ? 1 : 0);
        }
        else if (a.ib_bound)
            if (a.ib.BufferLocation != b.ib.BufferLocation || a.ib.SizeInBytes != b.ib.SizeInBytes || a.ib.Format != b.ib.Format)
            {
                m |= 0x100;
                D("ib(loc %llx->%llx sz %u->%u fmt %u->%u) ", (unsigned long long)a.ib.BufferLocation,
                  (unsigned long long)b.ib.BufferLocation, a.ib.SizeInBytes, b.ib.SizeInBytes, (unsigned)a.ib.Format,
                  (unsigned)b.ib.Format);
            }
        if (a.topology_bound != b.topology_bound || a.topology != b.topology)
        {
            m |= 0x200;
            D("topo(%u->%u) ", a.topology, b.topology);
        }
        if (a.viewport_count != b.viewport_count)
        {
            m |= 0x400;
            D("vpc(%u->%u) ", a.viewport_count, b.viewport_count);
        }
        else if (a.viewport_count > 0 && a.viewport_count <= kLodMaxViewports &&
                 std::memcmp(a.viewports, b.viewports, sizeof(D3D12_VIEWPORT) * a.viewport_count) != 0)
        {
            m |= 0x400;
            D("viewport ");
        }
        if (a.scissor_count != b.scissor_count)
        {
            m |= 0x800;
            D("scc(%u->%u) ", a.scissor_count, b.scissor_count);
        }
        else if (a.scissor_count > 0 && a.scissor_count <= kLodMaxScissors &&
                 std::memcmp(a.scissors, b.scissors, sizeof(D3D12_RECT) * a.scissor_count) != 0)
        {
            m |= 0x800;
            D("scissor ");
        }
        return m;
    }

    uint64_t HashStruct(const LodState& st, uint32_t vs_arg, uint32_t ps_arg, const std::vector<ArgTable>& tabs,
                        const std::vector<uint8_t>& blob, uint8_t vbMask, uint8_t stageMask) const
    {
        uint64_t h = 14695981039346656037ULL;
        h = FnvVal(h, st.pso);
        h = FnvVal(h, st.root_sig);
        uint32_t nargs = static_cast<uint32_t>(st.args.size());
        h = FnvVal(h, nargs);
        for (uint32_t i = 0; i < nargs; ++i)
        {
            if (!ArgRelevant(st.root_sig, i, stageMask))
                continue; // root param for a shader stage this PSO does not have
            const LodRootArg& a = st.args[i];
            h = FnvVal(h, a.kind);
            h = FnvVal(h, a.overflow);
            h = FnvVal(h, a.num);
            h = FnvVal(h, a.offset);
            if (a.kind == 1)
            {
                const bool captured = i < tabs.size() && tabs[i].kind != 0;
                const bool isCbTable = (i == vs_arg || i == ps_arg) || (captured && tabs[i].kind == 1);
                if (!isCbTable)
                {
                    if (captured)
                    {
                        const ArgTable& t = tabs[i];
                        h = FnvVal(h, t.kind);
                        h = FnvVal(h, t.count);
                        if (t.vis == D3D12_SHADER_VISIBILITY_PIXEL || t.vis == D3D12_SHADER_VISIBILITY_ALL)
                        {
                            // Hash only the first descriptor (slot 0 binding); remaining range slots may be
                            // ring leftovers that change every frame even for a static material.
                            size_t bytes = (t.count * t.inc < (uint32_t)t.inc) ? size_t(t.count) * t.inc : size_t(t.inc);
                            if (t.offset + bytes <= blob.size())
                                h = FnvBytes(h, blob.data() + t.offset, bytes);
                        }
                    }
                    else
                    {
                        h = FnvVal(h, a.ptr);
                    }
                }
            }
            else
            {
                h = FnvVal(h, a.ptr);
            }
            h = FnvBytes(h, a.c, sizeof(a.c));
        }
        uint8_t vbm = st.vb_bound_mask & vbMask;
        h = FnvVal(h, vbm);
        h = FnvVal(h, st.vb_overflow);
        for (UINT i = 0; i < kLodMaxVb; ++i)
        {
            if (vbm & (1u << i))
            {
                h = FnvVal(h, st.vb[i].BufferLocation);
                h = FnvVal(h, st.vb[i].SizeInBytes);
                h = FnvVal(h, st.vb[i].StrideInBytes);
            }
        }
        h = FnvVal(h, st.ib_bound);
        if (st.ib_bound)
        {
            h = FnvVal(h, st.ib.BufferLocation);
            h = FnvVal(h, st.ib.SizeInBytes);
            h = FnvVal(h, st.ib.Format);
        }
        h = FnvVal(h, st.topology_bound);
        h = FnvVal(h, st.topology);
        h = FnvVal(h, st.viewport_count);
        if (st.viewport_count <= kLodMaxViewports)
            h = FnvBytes(h, st.viewports, sizeof(D3D12_VIEWPORT) * st.viewport_count);
        h = FnvVal(h, st.scissor_count);
        if (st.scissor_count <= kLodMaxScissors)
            h = FnvBytes(h, st.scissors, sizeof(D3D12_RECT) * st.scissor_count);
        return h;
    }

    void UpdateSnapshot(const DrawKey& k, const LodDrawInfo& info, const LodState& st, uint32_t ordinal,
                        std::vector<std::string>* outLogs)
    {
        snap_full_updates++;
        Snapshot& s = snaps[k];
        const bool had = s.valid;
        const uint64_t old_struct = had ? s.struct_hash : 0;
        const uint64_t old_last = had ? s.last_frame : 0;
        const uint32_t old_stable = had ? s.stable_struct : 0;
        void* old_pso = had ? static_cast<void*>(s.state.pso) : nullptr;
        const bool pso_changed = !had || old_pso != static_cast<void*>(st.pso) || s.key != k;
        const bool have_old = had && s.cb_ready;
        LodState oldSt;
        std::vector<ArgTable> oldTabs;
        std::vector<uint8_t> oldBlob;
        if (have_old)
        {
            oldSt = s.state;
            oldTabs = s.arg_tables;
            oldBlob = s.table_blob;
        }

        ID3D12PipelineState* prev_pso_ref = s.state.pso;
        ID3D12RootSignature* prev_rs_ref = s.state.root_sig;
        if (st.pso)
            st.pso->AddRef();
        if (st.root_sig)
            st.root_sig->AddRef();
        s.state = st;
        if (prev_pso_ref)
            prev_pso_ref->Release();
        if (prev_rs_ref)
            prev_rs_ref->Release();

        if (pso_changed)
        {
            s.vs_arg = 0xFFFFFFFFu;
            s.ps_arg = 0xFFFFFFFFu;
            auto hit = pso_cb_hints.find(static_cast<void*>(st.pso));
            if (hit != pso_cb_hints.end())
            {
                s.vs_arg = hit->second.first;
                s.ps_arg = hit->second.second;
            }
            s.cb_ready = false;
            s.proj_valid = false;
            s.arg_tables.clear();
            s.table_blob.clear();
            s.cb_args.clear();
            s.cb_pending = false;
            s.retry_logged = 0;
            s.stab_logged = false;
            s.stab_mask = 0;
            s.stable_struct = 0;
        }
        s.valid = true;
        s.key = k;
        s.idx = info.idx;
        s.inst = info.inst;
        s.seen += 1;
        s.last_ordinal = ordinal;

        const uint8_t vbMask = info.vb_used_mask;
        const uint8_t stageMask = info.stage_mask;
        s.vb_used_mask = vbMask;
        s.stage_mask = stageMask;
        if (vbMask != 0xFF)
        {
            // The engine keeps unrelated leftover VB slots bound (e.g. a rotating shared stream on slot 1
            // that these shaders never read). Only the input-layout streams matter for replay.
            s.state.vb_bound_mask &= vbMask;
            for (UINT slot = 0; slot < kLodMaxVb; ++slot)
                if (!(vbMask & (1u << slot)))
                    s.state.vb[slot] = D3D12_VERTEX_BUFFER_VIEW{};
        }

        const bool tabs_now = CaptureTablesAndCandidates(s, outLogs);
        if (tabs_now)
            TryValidateCameraCbs(s, false, outLogs);
        else
            s.cb_pending = s.cb_ready; // no refresh this frame; retry at boundary with the previous candidates
        PinGeometry(s, st);
        const uint64_t h = HashStruct(st, s.vs_arg, s.ps_arg, s.arg_tables, s.table_blob, vbMask, stageMask);
        const bool consecutive = had && !pso_changed && old_last + 1 == frame && tabs_now;
        const bool stable_now = consecutive && old_struct == h;
        s.stable_struct = stable_now ? old_stable + 1 : 0;
        if (have_old)
        {
            char sdet[360];
            uint32_t mask = StabDiff(oldSt, oldTabs, oldBlob, st, s.arg_tables, s.table_blob, vbMask, stageMask, sdet, sizeof(sdet));
            if (old_last + 1 != frame)
                mask |= 0x1000;
            if (!tabs_now)
                mask |= 0x2000;
            s.stab_mask = mask;
            if (!stable_now && !s.stab_logged)
            {
                s.stab_logged = true;
                LogOnce(outLogs, "stab:" + std::to_string((uintptr_t)st.pso),
                        "lod: stab pso=%p idx=%u vs=%016llx ps=%016llx mask=0x%x old_last=%llu frame=%llu tabs=%d det=%s",
                        (void*)st.pso, s.idx, (unsigned long long)s.key.vs, (unsigned long long)s.key.ps, mask,
                        (unsigned long long)old_last, (unsigned long long)frame, tabs_now ? 1 : 0, sdet);
            }
        }
        s.struct_hash = h;
        s.quick_hash = QuickStateHash(st);
        s.last_frame = frame;
    }

    bool ReplayFamily(ID3D12GraphicsCommandList* cmd, Family& fam, const DrawKey& proxyKey, const LodState& curState,
                      bool dry, std::string* whyOut, std::vector<std::string>* outLogs, bool* ps_derived)
    {
        (void)outLogs;
        auto fail = [&](const char* w) -> bool {
            if (whyOut)
                *whyOut = w;
            return false;
        };
        if (ps_derived)
            *ps_derived = false;
        if (curState.heap_count == 0 || curState.heap_overflow)
            return fail("heap_state");
        if (!curState.pso || !curState.root_sig)
            return fail("cur_state");
        if (curState.viewport_count == 0 || curState.viewport_count > kLodMaxViewports || curState.scissor_count == 0 ||
            curState.scissor_count > kLodMaxScissors)
            return fail("vp_overflow");
        if (fam.detailed.empty() || fam.detailed.size() > kMaxFamilyDetailed)
            return fail("family_size");

        for (const DrawKey& dk : fam.detailed)
        {
            auto it = snaps.find(dk);
            if (it == snaps.end() || !it->second.valid)
                return fail("missing_snapshot");
            const Snapshot& sn = it->second;
            if (!sn.cb_ready)
                return fail("cb_not_ready");
            if (sn.ps_cb_full.empty() || sn.ps_size < 16 || sn.ps_size > 512 || (sn.ps_size & 0xFF) != 0 ||
                sn.ps_cb_full.size() < sn.ps_size)
                return fail("ps_cb_raw");
            if (!sn.pinned)
                return fail("not_pinned");
            if (sn.stable_struct < kMinStableStruct)
                return fail("unstable_struct");
            if (sn.last_frame > frame || frame - sn.last_frame > kMaxHoldAgeFrames)
                return fail("stale_snapshot");
            if (sn.state.heap_overflow || sn.state.vb_overflow || sn.state.viewport_count == 0 ||
                sn.state.viewport_count > kLodMaxViewports || sn.state.scissor_count == 0 ||
                sn.state.scissor_count > kLodMaxScissors)
                return fail("saved_overflow");
            if (!sn.state.pso || !sn.state.root_sig)
                return fail("saved_state");
            if (sn.vs_arg == 0xFFFFFFFFu || sn.ps_arg == 0xFFFFFFFFu || sn.state.args.size() <= sn.vs_arg ||
                sn.state.args.size() <= sn.ps_arg)
                return fail("arg_indices");
            if (sn.state.args[sn.vs_arg].kind != 1 || sn.state.args[sn.ps_arg].kind != 1)
                return fail("arg_kind");
            if (sn.arg_tables.size() < sn.state.args.size())
                return fail("table_info");
            for (UINT i = 0; i < sn.state.args.size(); ++i)
            {
                if (sn.state.args[i].kind != 1)
                    continue;
                const ArgTable& t = sn.arg_tables[i];
                if (t.kind == 0 || t.count == 0 || t.count > 128 ||
                    size_t(t.offset) + size_t(t.count) * t.inc > sn.table_blob.size())
                    return fail("table_info");
            }
            if (sn.arg_tables[sn.vs_arg].kind != 1 || sn.arg_tables[sn.ps_arg].kind != 1)
                return fail("cb_table_info");
        }

        // Resolve the proxy draw's current-frame camera VS CB.
        uint8_t cam[kVsCbReadLen];
        uint32_t camLayout = 0xFFFFFFFFu;
        bool cam_ok = false;
        // Try the detailed snapshots' VS-CB parameter indices first, then all kind-1 args.
        for (const DrawKey& dk : fam.detailed)
        {
            auto it = snaps.find(dk);
            if (it == snaps.end())
                continue;
            if (TryResolveVsCbAt(curState, it->second.vs_arg, cam, &camLayout, nullptr, nullptr))
            {
                cam_ok = true;
                break;
            }
        }
        for (UINT i = 0; i < curState.args.size() && !cam_ok; ++i)
        {
            if (TryResolveVsCbAt(curState, i, cam, &camLayout, nullptr, nullptr))
                cam_ok = true;
        }
        if (!cam_ok || camLayout >= kVsCbLayoutCount)
            return fail("proxy_cam_cb");
        const VsCbLayout& camL = kVsCbLayouts[camLayout];

        double w2p_cur[16];
        W2PMemToMath(cam + camL.mw2p, w2p_cur);
        if (!AllFinite(w2p_cur, 16) || MaxAbs(w2p_cur, 16) > 1e8)
            return fail("proxy_cam_matrix");

        struct Prep
        {
            const Snapshot* sn = nullptr;
            DrawKey key;
            uint8_t vs[kVsCbReadLen] = {};
            uint8_t ps[512] = {};
            uint32_t ps_len = 0;
            std::vector<std::pair<UINT, uint64_t>> overrides;
        };
        std::vector<Prep> prep;
        prep.reserve(fam.detailed.size());

        LodCbGen* gen = nullptr;
        if (!dry)
        {
            gen = LodCbAcquireGen(cmd);
            if (!gen)
                return fail("no_gen");
        }

        bool any_ps_derived = false;
        bool any_ps_stale = false;
        for (const DrawKey& dk : fam.detailed)
        {
            auto it = snaps.find(dk);
            const Snapshot& sn = it->second;
            Prep p;
            p.sn = &sn;
            p.key = dk;
            std::memcpy(p.vs, sn.vs_cb, kVsCbReadLen);
            // Camera matrices come straight from the proxy's current-frame VS CB; each shader's
            // cbuffer layout puts mW2P / vmPrevW2P at layout-specific offsets.
            const VsCbLayout& dL =
                kVsCbLayouts[sn.vs_layout < kVsCbLayoutCount ? sn.vs_layout : 0];
            std::memcpy(p.vs + dL.mw2p, cam + camL.mw2p, 64);
            if (dL.has_prev)
            {
                // Detailed motion-vector shaders may expect vmPrevW2P even when the proxy shader has
                // no previous-frame matrix: fall back to the current matrix (zero motion) then.
                if (camL.has_prev)
                    std::memcpy(p.vs + dL.prev, cam + camL.prev, 64);
                else
                    std::memcpy(p.vs + dL.prev, cam + camL.mw2p, 64);
            }
            p.ps_len = sn.ps_size;
            std::memcpy(p.ps, sn.ps_cb_full.data(), sn.ps_size);

            // Patch PS view matrix: WV_cur = inv(P_saved) * W2P_cur (only when the PS layout matched
            // a known variant and P recovered cleanly; otherwise reuse saved PS bytes).
            if (sn.proj_valid && sn.ps_wv_off != 0xFFFFFFFFu && sn.ps_wv_off + 48 <= p.ps_len)
            {
                double p_inv[16], wv_cur[16];
                if (MatInv4(sn.proj, p_inv) && MatMul4(p_inv, w2p_cur, wv_cur) && ValidateViewMat(wv_cur))
                {
                    WvMathToMem(wv_cur, p.ps + sn.ps_wv_off);
                    any_ps_derived = true;
                }
                else
                {
                    any_ps_stale = true;
                }
            }
            else
            {
                any_ps_stale = true;
            }

            if (!dry)
            {
                // Copy every descriptor table from the snapshot into our own heaps; patch the first
                // descriptor (the $Globals CBV) of the VS / PS constant-buffer tables with fresh data.
                for (UINT i = 0; i < sn.state.args.size(); ++i)
                {
                    if (sn.state.args[i].kind != 1)
                        continue;
                    const ArgTable& t = sn.arg_tables[i];
                    D3D12_GPU_DESCRIPTOR_HANDLE th = {};
                    // Sampler tables are deduplicated persistently; SRV/other CBV tables are deduplicated
                    // within the generation. The VS/PS CB tables get slot 0 patched below, so copy fresh.
                    const bool cacheable = (i != sn.vs_arg && i != sn.ps_arg);
                    if (!LodCbGenCopyTable(gen, t.sampler != 0, sn.table_blob.data() + t.offset, t.count, &th,
                                           cacheable))
                        return fail(t.sampler ? "sampler_table_copy" : "table_copy");
                    if (i == sn.vs_arg)
                    {
                        if (!LodCbGenPatchCbSlot(gen, th, p.vs, kVsCbReadLen, 512))
                            return fail("ring_full");
                    }
                    else if (i == sn.ps_arg)
                    {
                        if (!LodCbGenPatchCbSlot(gen, th, p.ps, p.ps_len, p.ps_len))
                            return fail("ring_full");
                    }
                    p.overrides.push_back({i, th.ptr});
                }
            }
            prep.push_back(std::move(p));
        }
        if (ps_derived)
            *ps_derived = any_ps_derived && !any_ps_stale;
        if (dry)
            return true;

        // ---- Phase B: replay ----
        ID3D12DescriptorHeap* ownHeap = LodCbOwnHeap();
        ID3D12DescriptorHeap* ownSamplerHeap = LodCbOwnSamplerHeap();
        if (!ownHeap || !ownSamplerHeap)
            return fail("own_heap");
        ID3D12DescriptorHeap* replayHeaps[2] = {ownHeap, ownSamplerHeap};
        api.SetDescriptorHeaps(cmd, 2, replayHeaps);

        for (const Prep& p : prep)
        {
            ApplyStateWithOverrides(cmd, p.sn->state, &p.overrides);
            api.DrawIndexedInstanced(cmd, p.key.idx, p.key.inst, p.key.start_index, p.key.base_vertex, p.key.start_instance);
        }

        // Restore the engine's heaps + full graphics state.
        api.SetDescriptorHeaps(cmd, curState.heap_count, curState.heaps);
        ApplyStateWithOverrides(cmd, curState, nullptr);
        (void)proxyKey;
        return true;
    }

    void ApplyRootArgs(ID3D12GraphicsCommandList* cmd, const LodState& st,
                       const std::vector<std::pair<UINT, uint64_t>>* overrides)
    {
        api.SetGraphicsRootSignature(cmd, st.root_sig);
        for (UINT i = 0; i < st.args.size(); ++i)
        {
            const LodRootArg& a = st.args[i];
            switch (a.kind)
            {
            case 0:
                break;
            case 1:
            {
                uint64_t handle = a.ptr;
                if (overrides)
                {
                    for (const auto& o : *overrides)
                    {
                        if (o.first == i)
                        {
                            handle = o.second;
                            break;
                        }
                    }
                }
                D3D12_GPU_DESCRIPTOR_HANDLE h = {};
                h.ptr = handle;
                api.SetGraphicsRootDescriptorTable(cmd, i, h);
                break;
            }
            case 2:
                api.SetGraphicsRootConstantBufferView(cmd, i, a.ptr);
                break;
            case 3:
                api.SetGraphicsRootShaderResourceView(cmd, i, a.ptr);
                break;
            case 4:
                api.SetGraphicsRootUnorderedAccessView(cmd, i, a.ptr);
                break;
            case 5:
                if (a.num > 0 && a.offset < kLodMaxRootConsts)
                {
                    UINT n = a.num;
                    if (a.offset + n > kLodMaxRootConsts)
                        n = kLodMaxRootConsts - a.offset;
                    api.SetGraphicsRoot32BitConstants(cmd, i, n, a.c, a.offset);
                }
                break;
            default:
                break;
            }
        }
    }

    void ApplyStateWithOverrides(ID3D12GraphicsCommandList* cmd, const LodState& st,
                                 const std::vector<std::pair<UINT, uint64_t>>* overrides)
    {
        api.SetPipelineState(cmd, st.pso);
        ApplyRootArgs(cmd, st, overrides);
        if (st.topology_bound)
            api.IASetPrimitiveTopology(cmd, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(st.topology));
        for (UINT slot = 0; slot < kLodMaxVb; ++slot)
        {
            if (st.vb_bound_mask & (1u << slot))
                api.IASetVertexBuffers(cmd, slot, 1, &st.vb[slot]);
        }
        api.IASetIndexBuffer(cmd, st.ib_bound ? &st.ib : nullptr);
        if (st.viewport_count > 0 && st.viewport_count <= kLodMaxViewports)
            api.RSSetViewports(cmd, st.viewport_count, st.viewports);
        if (st.scissor_count > 0 && st.scissor_count <= kLodMaxScissors)
            api.RSSetScissorRects(cmd, st.scissor_count, st.scissors);
    }

    void EvictOldSnapshots()
    {
        if (snaps.size() <= 2048)
            return;
        for (auto it = snaps.begin(); it != snaps.end();)
        {
            Snapshot& s = it->second;
            if (!s.held_by_family && s.last_frame + 900 < frame && s.last_frame + 1 != frame)
            {
                s.ReleaseRefs();
                it = snaps.erase(it);
                snapshots_evicted++;
            }
            else
            {
                ++it;
            }
        }
    }

    void RefreshFamilyHeldFlags()
    {
        for (auto& kv : snaps)
            kv.second.held_by_family = false;
        for (const auto& fkv : families)
            for (const DrawKey& dk : fkv.second.detailed)
            {
                auto it = snaps.find(dk);
                if (it != snaps.end())
                    it->second.held_by_family = true;
            }
    }
};

LodManager::LodManager() : impl_(new Impl()) {}
LodManager::~LodManager() { delete impl_; }

void LodManager::Configure(LodMode mode, const LodReplayApi* api)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->mode = mode;
    if (api)
    {
        impl_->api = *api;
        const LodReplayApi& a = impl_->api;
        impl_->api_ready = a.SetPipelineState && a.SetGraphicsRootSignature && a.SetGraphicsRootDescriptorTable &&
                           a.SetGraphicsRoot32BitConstant && a.SetGraphicsRoot32BitConstants &&
                           a.SetGraphicsRootConstantBufferView && a.SetGraphicsRootShaderResourceView &&
                           a.SetGraphicsRootUnorderedAccessView && a.IASetVertexBuffers && a.IASetIndexBuffer &&
                           a.IASetPrimitiveTopology && a.RSSetViewports && a.RSSetScissorRects &&
                           a.SetDescriptorHeaps && a.DrawIndexedInstanced;
    }
}

void LodManager::ConfigureOptions(bool generic, bool discover, bool matdisc, bool place, bool auto_place)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    impl_->generic_enabled = generic;
    impl_->discover_enabled = discover;
    impl_->matdisc_enabled = matdisc;
    impl_->place_enabled = place;
    impl_->auto_enabled = auto_place;
}

LodMode LodManager::Mode() const
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    return impl_->mode;
}

void LodManager::OnDrawIndexed(ID3D12GraphicsCommandList* cmd, const LodDrawInfo& info, const LodState& state,
                               bool* out_suppress, std::vector<std::string>* outLogs)
{
    if (out_suppress)
        *out_suppress = false;
    if (!cmd)
        return;
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    Impl& m = *impl_;
    if (m.mode == LodMode::Off || !info.is_opaque)
        return;

    DrawKey k = KeyFromInfo(info);
    const bool proxy_like = info.has_vb && info.has_ib && IsProxyLikeKey(k);
    uint64_t mat_hash = 0;
    float mat_tr[3] = {};
    bool mat_ok = false;
    const bool mat_needed = m.matdisc_enabled || m.place_enabled || m.auto_enabled;
    if (mat_needed && (proxy_like || IsOpaqueCandidateKey(k)))
    {
        mat_ok = m.DrawWorldFingerprint(state, &mat_hash, mat_tr);
        if (mat_ok)
            k.mat = mat_hash; // placement identity is part of the draw/snapshot/family key
        if (m.matdisc_enabled)
        {
            m.matdisc_samples++;
            if (mat_ok)
                m.matdisc_ok++;
        }
    }
    // All opaque draws get lightweight per-frame key counts (for generic exit/proxy detection), but
    // snapshots are only taken for draws that can belong to a known or watched family:
    // preset band T signatures, learned family keys, auto-watch keys, or signatures promoted by the
    // generic watcher.
    const bool auto_watched = m.auto_watch_keys.find(k) != m.auto_watch_keys.end();
    if (auto_watched && m.auto_enabled)
        m.auto_watch_hits++;
    const bool tracked_sig = IsPresetTDetailedSig(info) || m.family_keys.find(k) != m.family_keys.end() ||
                             auto_watched || (m.watch_sigs.find(SigOf(k)) != m.watch_sigs.end());
    // (watch list is an LRU map sig -> last promotion frame; membership above is the snapshot gate.)
    const bool candidate = info.has_vb && info.has_ib && IsOpaqueCandidateKey(k) && tracked_sig;
    m.draws_seen++;
    if (proxy_like)
        m.proxy_like_seen++;
    if (candidate)
        m.candidates_tracked++;

    bool suppress = false;

    if (proxy_like)
    {
        auto fit = m.families.find(k);

        // Preset band T families are learned at the frame boundary (OnFrameBoundary) where the full
        // frame's proxy draws and exited detailed snapshots are known.

        if (fit != m.families.end())
        {
            Impl::Family& fam = fit->second;
            bool dup_auto = false;
            if (m.auto_enabled && fam.placement_mat != 0)
            {
                auto lit = m.auto_last_replay.find(fam.placement_mat);
                dup_auto = (lit != m.auto_last_replay.end() && lit->second == m.frame);
            }
            if (dup_auto)
            {
                // Additional low-detail draws of a placement already replayed this frame: suppress
                // without replaying the detailed group a second time.
                fam.replay_hits++;
                fam.replays++;
                m.proxy_hits++;
                m.suppressed++;
                suppress = true;
            }
            else
            {
            fam.replay_hits++;
            m.proxy_hits++;
            std::string why = "ok";
            bool ps_derived = false;
            bool ok = false;
            if (!m.api_ready)
            {
                why = "api_missing";
            }
            else if (m.mode == LodMode::Active)
            {
                ok = m.ReplayFamily(cmd, fam, k, state, false, &why, outLogs, &ps_derived);
            }
            else
            {
                ok = m.ReplayFamily(cmd, fam, k, state, true, &why, outLogs, &ps_derived);
            }

            if (m.mode == LodMode::Active)
            {
                if (ok)
                {
                    suppress = true;
                    fam.replays++;
                    m.replays++;
                    m.suppressed++;
                    if (fam.placement_mat != 0)
                        m.auto_last_replay[fam.placement_mat] = m.frame;
                    if (fam.replays <= 3 || (fam.replays % 300) == 0)
                    {
                        auto oit = m.cur.find(k);
                        uint32_t occ = oit != m.cur.end() ? oit->second.count : 0;
                        Emit(outLogs, "lod: replay proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u detailed=%zu idxsum=%u ps_derived=%d replays=%u families=%zu occ=%u frame=%llu",
                             (unsigned long long)k.vs, (unsigned long long)k.ps, (unsigned long long)k.vb_va,
                             (unsigned long long)k.ib_va, k.idx, fam.detailed.size(), fam.idx_sum, ps_derived ? 1 : 0,
                             fam.replays, m.families.size(), occ, (unsigned long long)m.frame);
                    }
                }
                else
                {
                    fam.fallback_count++;
                    m.fallbacks++;
                    m.fb_reasons[why]++;
                    if (fam.fallback_count <= 5 || (fam.fallback_count % 300) == 0)
                    {
                        Emit(outLogs, "lod: fallback proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u reason=%s count=%u frame=%llu",
                             (unsigned long long)k.vs, (unsigned long long)k.ps, (unsigned long long)k.vb_va,
                             (unsigned long long)k.ib_va, k.idx, why.c_str(), fam.fallback_count,
                             (unsigned long long)m.frame);
                    }
                }
            }
            else
            {
                m.dry_reasons[why]++;
                if (fam.replay_hits <= 4 || (fam.replay_hits % 300) == 0)
                {
                    Emit(outLogs, "lod: dry proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u would_replay=%d reason=%s ps_derived=%d hits=%u frame=%llu",
                         (unsigned long long)k.vs, (unsigned long long)k.ps, (unsigned long long)k.vb_va,
                         (unsigned long long)k.ib_va, k.idx, ok ? 1 : 0, why.c_str(), ps_derived ? 1 : 0,
                         fam.replay_hits, (unsigned long long)m.frame);
                }
            }
            } // !dup_auto
        }
    }

    // Track occurrence (needed for ordinals / learning / swap gating) even when the proxy was suppressed.
    const uint32_t ord = m.cur_ordinal;
    Impl::FrameRec& fr = m.cur[k];
    if (fr.count == 0)
        fr.ordinal = ord;
    if (mat_ok && fr.nmat < 4)
    {
        fr.mat_hash[fr.nmat] = mat_hash;
        fr.mat_tr[fr.nmat][0] = mat_tr[0];
        fr.mat_tr[fr.nmat][1] = mat_tr[1];
        fr.mat_tr[fr.nmat][2] = mat_tr[2];
        fr.nmat++;
    }
    if (fr.nord < 8)
        fr.ords[fr.nord++] = ord;
    fr.count += 1;
    m.cur_ordinal++;

    if (candidate && !suppress)
    {
        bool skipRefresh = false;
        if (m.auto_enabled && auto_watched && !IsPresetTDetailedSig(info) &&
            m.family_keys.find(k) == m.family_keys.end())
        {
            auto sit = m.snaps.find(k);
            if (sit != m.snaps.end())
            {
                Impl::Snapshot& sn = sit->second;
                if (sn.valid && sn.stable_struct >= kMinStableStruct && !sn.cb_pending &&
                    sn.quick_hash != 0 && sn.quick_hash == m.QuickStateHash(state))
                {
                    sn.last_frame = m.frame;
                    sn.last_ordinal = ord;
                    sn.seen += 1;
                    skipRefresh = true;
                }
            }
        }
        if (!skipRefresh)
            m.UpdateSnapshot(k, info, state, ord, outLogs);
    }

    if (out_suppress)
        *out_suppress = suppress;
}

void LodManager::OnFrameBoundary(std::vector<std::string>* outLogs)
{
    std::lock_guard<std::recursive_mutex> lock(impl_->mtx);
    Impl& m = *impl_;
    if (m.mode == LodMode::Off)
        return;

    LodCbEndFrame();

    // Deferred constant-buffer validation: some CB slots (notably 256 B PS CBs) are populated after
    // the draw is recorded, so pending snapshots retry the read at the frame boundary.
    ++m.cb_boundary_checks;
    for (auto& kv : m.snaps)
    {
        Impl::Snapshot& sn = kv.second;
        if (!sn.valid)
            continue;
        if (sn.cb_ready)
            m.cb_ready_snaps++;
        if (!sn.cb_pending)
            continue;
        if (sn.last_frame + 8 < m.frame)
        {
            sn.cb_pending = false;
            continue;
        }
        if (m.TryValidateCameraCbs(sn, true, outLogs))
        {
            sn.cb_pending = false;
            m.cb_deferred++;
            m.LogOnce(outLogs, "cbdef:" + std::to_string((uintptr_t)sn.state.pso),
                      "lod: cb-deferred-ok pso=%p vs=%016llx ps=%016llx vs_arg=%u ps_arg=%u frame=%llu",
                      (void*)sn.state.pso, (unsigned long long)sn.key.vs, (unsigned long long)sn.key.ps,
                      sn.vs_arg, sn.ps_arg, (unsigned long long)m.frame);
        }
    }

    // Preset band T boundary learning: at the swap frame the four detailed snapshots were last
    // updated in the previous frame and are absent now; the replacement is the proxy-like draw
    // (same VS/PS/idx/stride signature) that ENTERED this frame and sits closest to the detailed
    // group's opaque-draw ordinal span.
    {
        const Impl::Snapshot* detSn[4] = {};
        DrawKey detKey[4] = {};
        bool detOk = true;
        uint32_t minLo = 0xFFFFFFFFu, maxLo = 0;
        for (int p = 0; p < 4 && detOk; ++p)
        {
            const Impl::Snapshot* best = nullptr;
            DrawKey bestKey;
            for (const auto& kv : m.snaps)
            {
                const Impl::Snapshot& sn = kv.second;
                if (!sn.valid)
                    continue;
                if (kv.first.vs != kPresetTDetailed[p].vs || kv.first.ps != kPresetTDetailed[p].ps ||
                    kv.first.idx != kPresetTDetailed[p].idx || kv.first.stride != kPresetTDetailed[p].stride ||
                    kv.first.inst != 1)
                    continue;
                if (!sn.cb_ready || !sn.pinned || sn.stable_struct < kMinStableStruct)
                    continue;
                if (sn.last_frame + 1 != m.frame)
                    continue;
                auto cit = m.cur.find(kv.first);
                if (cit != m.cur.end() && cit->second.count > 0)
                    continue; // still drawn this frame
                if (!best || sn.last_frame > best->last_frame || sn.stable_struct > best->stable_struct)
                {
                    best = &sn;
                    bestKey = kv.first;
                }
            }
            if (!best)
            {
                detOk = false;
                break;
            }
            detSn[p] = best;
            detKey[p] = bestKey;
            if (best->last_ordinal < minLo)
                minLo = best->last_ordinal;
            if (best->last_ordinal > maxLo)
                maxLo = best->last_ordinal;
        }
        if (detOk)
        {
            struct PCand
            {
                DrawKey k;
                uint32_t ord;
                int64_t dist;
                int64_t dStart;
                uint32_t prevCount;
                uint32_t curCount;
            };
            std::vector<PCand> cands;
            for (const auto& kv : m.cur)
            {
                if (!IsProxyLikeKey(kv.first))
                    continue;
                if (kv.first.vs != kProxyVS || kv.first.ps != kProxyPS || kv.first.idx != 6 || kv.first.stride != 32 ||
                    kv.first.inst != 1)
                    continue;
                // The replacement placement adds one occurrence of the proxy key this frame. The key may
                // already be present for other placements of the same billboard mesh, so require the
                // per-frame occurrence count to INCREASE rather than prev count == 0.
                auto pit = m.prev.find(kv.first);
                uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
                uint32_t cc = kv.second.count;
                if (cc <= pc)
                    continue;
                uint32_t oBest = kv.second.ordinal;
                int64_t distBest = INT64_MAX, dStartBest = INT64_MAX;
                uint32_t nord = kv.second.nord ? kv.second.nord : 1;
                for (uint32_t oi = 0; oi < nord; ++oi)
                {
                    uint32_t o = kv.second.nord ? kv.second.ords[oi] : kv.second.ordinal;
                    int64_t dist = 0;
                    if (o < minLo)
                        dist = int64_t(minLo) - int64_t(o);
                    else if (o > maxLo)
                        dist = int64_t(o) - int64_t(maxLo);
                    int64_t dStart = int64_t(o) - int64_t(minLo);
                    if (dStart < 0)
                        dStart = -dStart;
                    if (dist < distBest || (dist == distBest && dStart < dStartBest))
                    {
                        distBest = dist;
                        dStartBest = dStart;
                        oBest = o;
                    }
                }
                cands.push_back({kv.first, oBest, distBest, dStartBest, pc, cc});
            }
            m.exit_diag_count++;
            if (m.exit_diag_count <= 8 || (m.exit_diag_count % 200) == 0)
            {
                char det2[1200];
                int d2 = 0;
                d2 += std::snprintf(det2 + d2, sizeof(det2) - d2, " new=[");
                int shown = 0;
                for (const auto& kv : m.cur)
                {
                    if (!IsProxyLikeKey(kv.first) || shown >= 4)
                        continue;
                    auto pit = m.prev.find(kv.first);
                    uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
                    uint32_t cc = kv.second.count;
                    if (cc <= pc)
                        continue;
                    uint32_t nord = kv.second.nord ? kv.second.nord : 1;
                    uint32_t oBest = kv.second.ordinal;
                    int64_t distBest = INT64_MAX;
                    for (uint32_t oi = 0; oi < nord; ++oi)
                    {
                        uint32_t o = kv.second.nord ? kv.second.ords[oi] : kv.second.ordinal;
                        int64_t dd = 0;
                        if (o < minLo)
                            dd = int64_t(minLo) - int64_t(o);
                        else if (o > maxLo)
                            dd = int64_t(o) - int64_t(maxLo);
                        if (dd < distBest)
                        {
                            distBest = dd;
                            oBest = o;
                        }
                    }
                    d2 += std::snprintf(det2 + d2, sizeof(det2) - d2,
                                        " [vb=%llx ib=%llx vs=%016llx ps=%016llx idx=%u str=%u ord=%u dist=%lld n=%u->%u]",
                                        (unsigned long long)kv.first.vb_va, (unsigned long long)kv.first.ib_va,
                                        (unsigned long long)kv.first.vs, (unsigned long long)kv.first.ps,
                                        kv.first.idx, kv.first.stride, oBest, (long long)distBest, pc, cc);
                    shown++;
                }
                d2 += std::snprintf(det2 + d2, sizeof(det2) - d2, "] near=[");
                struct Near
                {
                    DrawKey k;
                    uint32_t ord;
                    int64_t dist;
                    uint32_t pc, cc;
                };
                std::vector<Near> nearv;
                for (const auto& kv : m.cur)
                {
                    if (!IsProxyLikeKey(kv.first))
                        continue;
                    if (kv.first.vs != kProxyVS || kv.first.ps != kProxyPS || kv.first.idx != 6 || kv.first.stride != 32 ||
                        kv.first.inst != 1)
                        continue;
                    auto pit = m.prev.find(kv.first);
                    uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
                    uint32_t cc = kv.second.count;
                    uint32_t nord = kv.second.nord ? kv.second.nord : 1;
                    uint32_t oBest = kv.second.ordinal;
                    int64_t distBest = INT64_MAX;
                    for (uint32_t oi = 0; oi < nord; ++oi)
                    {
                        uint32_t o = kv.second.nord ? kv.second.ords[oi] : kv.second.ordinal;
                        int64_t dd = 0;
                        if (o < minLo)
                            dd = int64_t(minLo) - int64_t(o);
                        else if (o > maxLo)
                            dd = int64_t(o) - int64_t(maxLo);
                        if (dd < distBest)
                        {
                            distBest = dd;
                            oBest = o;
                        }
                    }
                    nearv.push_back({kv.first, oBest, distBest, pc, cc});
                }
                std::sort(nearv.begin(), nearv.end(), [](const Near& a, const Near& b) { return a.dist < b.dist; });
                for (size_t ni = 0; ni < nearv.size() && ni < 4 && d2 < (int)sizeof(det2) - 100; ++ni)
                    d2 += std::snprintf(det2 + d2, sizeof(det2) - d2, " [vb=%llx ib=%llx ord=%u dist=%lld n=%u->%u]",
                                        (unsigned long long)nearv[ni].k.vb_va, (unsigned long long)nearv[ni].k.ib_va,
                                        nearv[ni].ord, (long long)nearv[ni].dist, nearv[ni].pc, nearv[ni].cc);
                d2 += std::snprintf(det2 + d2, sizeof(det2) - d2, "]");
                Emit(outLogs, "lod: exit-diag #%u frame=%llu span=[%u..%u]%s", m.exit_diag_count,
                     (unsigned long long)m.frame, minLo, maxLo, det2);
            }
            if (!cands.empty())
            {
                // The replacement proxy is emitted in the engine's own batch order and is NOT ordinal-near
                // the detailed draws (e.g., proxy at ord ~310 while detailed span drifts 665..1394). The
                // reliable signal is: a preset-signature proxy key whose occurrence count increases in the
                // exact frame the detailed group exits (fresh keys n=0->1 first, then nearest to span).
                std::sort(cands.begin(), cands.end(), [](const PCand& a, const PCand& b) {
                    if (a.prevCount != b.prevCount)
                        return a.prevCount < b.prevCount; // fresh 0->1 first
                    if (a.dist != b.dist)
                        return a.dist < b.dist;
                    return a.dStart < b.dStart;
                });
                const PCand& best = cands[0];
                bool learnedAny = false;
                if ((best.prevCount == 0 || best.dist <= 256) && m.families.find(best.k) == m.families.end())
                {
                    Impl::Family fam;
                    fam.proxy = best.k;
                    fam.preset = true;
                    fam.learned_frame = m.frame;
                    int order[4] = {0, 1, 2, 3};
                    std::sort(order, order + 4, [&](int a, int b) { return detSn[a]->last_ordinal < detSn[b]->last_ordinal; });
                    for (int q = 0; q < 4; ++q)
                    {
                        const DrawKey& dk = detKey[order[q]];
                        fam.detailed.push_back(dk);
                        fam.idx_sum += dk.idx;
                        m.family_keys.insert(dk);
                    }
                    m.families[best.k] = fam;
                    m.families_learned++;
                    learnedAny = true;
                    Emit(outLogs, "lod: learned family preset=T proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u detailed=4 idxsum=%u ord=%u span=[%u..%u] dist=%lld dStart=%lld cands=%zu frame=%llu",
                         (unsigned long long)best.k.vs, (unsigned long long)best.k.ps, (unsigned long long)best.k.vb_va,
                         (unsigned long long)best.k.ib_va, best.k.idx, fam.idx_sum, best.ord, minLo, maxLo,
                         (long long)best.dist, (long long)best.dStart, cands.size(), (unsigned long long)m.frame);
                }
                if (!learnedAny)
                {
                    std::string tag = "presetb:";
                    for (int q = 0; q < 4; ++q)
                        tag += std::to_string(detKey[q].vb_va) + "/" + std::to_string(detKey[q].ib_va) + ";";
                    tag += std::to_string(best.k.vb_va) + "/" + std::to_string(best.k.ib_va);
                    char detail[700];
                    int off = 0;
                    for (size_t ci = 0; ci < cands.size() && ci < 4 && off < (int)sizeof(detail) - 120; ++ci)
                        off += std::snprintf(detail + off, sizeof(detail) - off,
                                             " [vb=%llx ib=%llx ord=%u dist=%lld dStart=%lld n=%u->%u]",
                                             (unsigned long long)cands[ci].k.vb_va, (unsigned long long)cands[ci].k.ib_va,
                                             cands[ci].ord, (long long)cands[ci].dist, (long long)cands[ci].dStart,
                                             cands[ci].prevCount, cands[ci].curCount);
                    m.LogOnce(outLogs, tag,
                              "lod: preset-T boundary-miss span=[%u..%u] learned_proxy_exists=%d cands=%zu:%s frame=%llu",
                              minLo, maxLo, m.families.find(best.k) != m.families.end() ? 1 : 0, cands.size(), detail,
                              (unsigned long long)m.frame);
                }
            }
        }
    }

    // Swap-event discovery log (config lod_discover=1; no replay/learning side effects). Logs compact
    // exit + proxy-increase key sets whenever a meaningful group of opaque candidate draws exits while
    // proxy-like draws increase; used to identify a family's true detailed group offline (the same way
    // preset tree family T was derived from live run 9).
    if (m.discover_enabled)
    {
        struct DExit
        {
            const DrawKey* k;
            uint32_t count;
            uint32_t ord;
        };
        std::vector<DExit> ex;
        uint64_t exIdx = 0;
        for (const auto& kv : m.prev)
        {
            if (kv.second.count == 0 || !IsOpaqueCandidateKey(kv.first))
                continue;
            auto cit = m.cur.find(kv.first);
            if (cit != m.cur.end() && cit->second.count > 0)
                continue;
            ex.push_back({&kv.first, kv.second.count, kv.second.ordinal});
            exIdx += kv.first.idx;
        }
        struct DPro
        {
            const DrawKey* k;
            uint32_t pc, cc, ord;
        };
        std::vector<DPro> pr;
        for (const auto& kv : m.cur)
        {
            if (kv.second.count == 0 || !IsProxyLikeKey(kv.first))
                continue;
            auto pit = m.prev.find(kv.first);
            uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
            if (kv.second.count > pc)
                pr.push_back({&kv.first, pc, kv.second.count, kv.second.ordinal});
        }
        if (!ex.empty() && !pr.empty() && exIdx >= 50000)
        {
            m.disc_events++;
            if (m.disc_logged < 4000)
            {
                std::sort(ex.begin(), ex.end(), [](const DExit& a, const DExit& b) { return a.k->idx > b.k->idx; });
                std::sort(pr.begin(), pr.end(), [](const DPro& a, const DPro& b) { return a.k->idx < b.k->idx; });
                char line[6000];
                int off = std::snprintf(line, sizeof(line), "lod: disc #%llu f=%llu exn=%zu exidx=%llu prn=%zu",
                                        (unsigned long long)(m.disc_logged + 1), (unsigned long long)m.frame, ex.size(),
                                        (unsigned long long)exIdx, pr.size());
                size_t shown = 0;
                for (const DExit& e : ex)
                {
                    if (shown >= 16 || off > (int)sizeof(line) - 280)
                        break;
                    off += std::snprintf(line + off, sizeof(line) - off,
                                         " ex[vs=%016llx ps=%016llx idx=%u str=%u vb=%llx ib=%llx si=%u bv=%d c=%u o=%u]",
                                         (unsigned long long)e.k->vs, (unsigned long long)e.k->ps, e.k->idx,
                                         e.k->stride, (unsigned long long)e.k->vb_va, (unsigned long long)e.k->ib_va,
                                         e.k->start_index, e.k->base_vertex, e.count, e.ord);
                    shown++;
                }
                shown = 0;
                for (const DPro& p : pr)
                {
                    if (shown >= 10 || off > (int)sizeof(line) - 230)
                        break;
                    off += std::snprintf(line + off, sizeof(line) - off,
                                         " pr[vs=%016llx ps=%016llx idx=%u str=%u vb=%llx ib=%llx si=%u bv=%d n=%u->%u o=%u]",
                                         (unsigned long long)p.k->vs, (unsigned long long)p.k->ps, p.k->idx, p.k->stride,
                                         (unsigned long long)p.k->vb_va, (unsigned long long)p.k->ib_va,
                                         p.k->start_index, p.k->base_vertex, p.pc, p.cc, p.ord);
                    shown++;
                }
                if (outLogs)
                    outLogs->push_back(line);
                m.disc_logged++;
            }
        }
    }

    // Generic family discovery (experimental; default off via config lod_generic=1):
    //  - A detailed group exiting while some small proxy-like draw's count increases is a candidate LOD
    //    swap. Exited draw signatures are promoted to the watch list, so the next time those draws are
    //    rendered natively they get snapshots (cb/pin/stability). On a later exit they are learned as a
    //    family (if snapshots are ready) and replayed whenever that proxy draw appears.
    //  WARNING: run 25 showed unconstrained same-frame pairing produces many false families (it hijacked
    //  tree proxy draws and exhausted the sampler pool), so this path stays disabled until discovery can
    //  be verified (see reports/m1/m2_7_run25_generic_analysis.md).
    if (m.generic_enabled)
    {
        struct PIn2
        {
            DrawKey k;
            uint32_t ord;
            uint32_t pc, cc;
        };
        std::vector<PIn2> proxyIncs;
        for (const auto& kv : m.cur)
        {
            if (!IsProxyLikeKey(kv.first))
                continue;
            auto pit = m.prev.find(kv.first);
            uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
            uint32_t cc = kv.second.count;
            if (cc > pc)
                proxyIncs.push_back({kv.first, kv.second.ordinal, pc, cc});
        }
        std::vector<DrawKey> exitKeys;
        uint64_t exitIdxSum = 0;
        for (const auto& kv : m.prev)
        {
            auto cit = m.cur.find(kv.first);
            if (cit != m.cur.end() && cit->second.count > 0)
                continue;
            if (!IsOpaqueCandidateKey(kv.first))
                continue;
            exitKeys.push_back(kv.first);
            exitIdxSum += kv.first.idx;
        }
        // Watch promotion (cheap: bounded LRU of signatures; snapshots start next time they are drawn).
        // LRU refresh keeps signatures that keep exiting (e.g. an FOV-culled LOD family being tested)
        // alive, while old one-off signatures age out so later meshes can still be watched.
        constexpr size_t kMaxWatchSigs = 1024;
        if (!exitKeys.empty() && !proxyIncs.empty() && exitIdxSum >= 20000)
        {
            for (const DrawKey& ek : exitKeys)
            {
                const SigKey sg = SigOf(ek);
                if (IsPresetTDetailedSigKey(sg))
                    continue; // already tracked by preset T
                if (m.family_keys.find(ek) != m.family_keys.end())
                    continue;
                const uint64_t seq = ++m.watch_seq;
                auto wit = m.watch_sigs.find(sg);
                if (wit != m.watch_sigs.end())
                {
                    wit->second = seq; // refresh LRU position
                    m.watch_order.push_back({sg, seq});
                    continue;
                }
                while (m.watch_sigs.size() >= kMaxWatchSigs && !m.watch_order.empty())
                {
                    const auto front = m.watch_order.front();
                    m.watch_order.pop_front();
                    auto cur = m.watch_sigs.find(front.first);
                    if (cur != m.watch_sigs.end() && cur->second == front.second)
                    {
                        m.watch_sigs.erase(cur);
                        m.watch_evicted++;
                    }
                }
                m.watch_sigs.emplace(sg, seq);
                m.watch_order.push_back({sg, seq});
                m.watch_added++;
                if (m.watch_added <= 24 || (m.watch_added % 256) == 0)
                {
                    Emit(outLogs, "lod: watch add sig vs=%016llx ps=%016llx idx=%u stride=%u (exit frame=%llu exits=%zu proxies=%zu n=%llu)",
                         (unsigned long long)sg.vs, (unsigned long long)sg.ps, sg.idx, sg.stride,
                         (unsigned long long)m.frame, exitKeys.size(), proxyIncs.size(),
                         (unsigned long long)m.watch_added);
                }
            }
        }
        // Generic family learning: exited tracked snapshots that are ready/stable.
        if (!exitKeys.empty() && !proxyIncs.empty())
        {
            std::vector<DrawKey> ready;
            uint32_t spanLo = 0xFFFFFFFFu, spanHi = 0;
            bool skip = false;
            for (const DrawKey& ek : exitKeys)
            {
                const SigKey sg = SigOf(ek);
                if (IsPresetTDetailedSigKey(sg))
                {
                    skip = true; // preset T block owns this group
                    break;
                }
                if (m.family_keys.find(ek) != m.family_keys.end())
                {
                    skip = true; // already owned by a learned family
                    break;
                }
                auto sit = m.snaps.find(ek);
                if (sit == m.snaps.end())
                    continue;
                const Impl::Snapshot& sn = sit->second;
                if (!sn.valid || !sn.cb_ready || !sn.pinned || sn.stable_struct < kMinStableStruct)
                    continue;
                if (sn.last_frame + 1 != m.frame)
                    continue;
                ready.push_back(ek);
                if (sn.last_ordinal < spanLo)
                    spanLo = sn.last_ordinal;
                if (sn.last_ordinal > spanHi)
                    spanHi = sn.last_ordinal;
            }
            if (!skip && !ready.empty() && ready.size() <= kMaxFamilyDetailed)
            {
                uint32_t idxsum = 0;
                for (const DrawKey& dk : ready)
                    idxsum += dk.idx;
                if (idxsum >= kMinFamilyIdxSum)
                {
                    // choose proxy: fresh 0->1 first, then nearest to exited ordinal span (min over occurrences)
                    size_t bestI = proxyIncs.size();
                    int64_t bestPc = 0, bestDist = INT64_MAX;
                    for (size_t i = 0; i < proxyIncs.size(); ++i)
                    {
                        auto cit = m.cur.find(proxyIncs[i].k);
                        uint32_t nord = cit != m.cur.end() && cit->second.nord ? cit->second.nord : 1;
                        int64_t dmin = INT64_MAX;
                        for (uint32_t oi = 0; oi < nord; ++oi)
                        {
                            uint32_t o = cit != m.cur.end() && cit->second.nord ? cit->second.ords[oi] : proxyIncs[i].ord;
                            int64_t d = 0;
                            if (o < spanLo)
                                d = int64_t(spanLo) - int64_t(o);
                            else if (o > spanHi)
                                d = int64_t(o) - int64_t(spanHi);
                            if (d < dmin)
                                dmin = d;
                        }
                        int64_t pcv = proxyIncs[i].pc;
                        bool better = bestI == proxyIncs.size() || (pcv < bestPc) || (pcv == bestPc && dmin < bestDist);
                        if (better)
                        {
                            bestI = i;
                            bestPc = pcv;
                            bestDist = dmin;
                        }
                    }
                    if (bestI < proxyIncs.size())
                    {
                        const DrawKey& pk = proxyIncs[bestI].k;
                        auto fit = m.families.find(pk);
                        if (fit == m.families.end())
                        {
                            std::sort(ready.begin(), ready.end(), [&](const DrawKey& a, const DrawKey& b) {
                                return m.snaps[a].last_ordinal < m.snaps[b].last_ordinal;
                            });
                            Impl::Family fam;
                            fam.proxy = pk;
                            fam.learned_frame = m.frame;
                            fam.idx_sum = idxsum;
                            for (const DrawKey& dk : ready)
                            {
                                fam.detailed.push_back(dk);
                                m.family_keys.insert(dk);
                            }
                            m.families[pk] = fam;
                            m.families_learned++;
                            m.generic_families++;
                            char det[1200];
                            int doff = 0;
                            for (const DrawKey& dk : fam.detailed)
                            {
                                const Impl::Snapshot& dsn = m.snaps[dk];
                                uint32_t sdesc = 0, tables = 0, samptabs = 0;
                                for (const auto& at : dsn.arg_tables)
                                    if (at.kind == 1 && at.count)
                                    {
                                        tables++;
                                        if (at.sampler)
                                        {
                                            sdesc += at.count;
                                            samptabs++;
                                        }
                                    }
                                if (doff < (int)sizeof(det) - 140)
                                    doff += std::snprintf(det + doff, sizeof(det) - doff,
                                                          " [vs=%016llx ps=%016llx vb=%llx ib=%llx idx=%u str=%u tabs=%u/%u s=%u]",
                                                          (unsigned long long)dk.vs, (unsigned long long)dk.ps,
                                                          (unsigned long long)dk.vb_va, (unsigned long long)dk.ib_va,
                                                          dk.idx, dk.stride, tables, samptabs, sdesc);
                            }
                            Emit(outLogs, "lod: learned family generic proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u detailed=%zu idxsum=%u span=[%u..%u] proxy_ord=%u dist=%lld pn=%u->%u cands=%zu frame=%llu%s",
                                 (unsigned long long)pk.vs, (unsigned long long)pk.ps, (unsigned long long)pk.vb_va,
                                 (unsigned long long)pk.ib_va, pk.idx, fam.detailed.size(), idxsum, spanLo, spanHi,
                                 proxyIncs[bestI].ord, (long long)bestDist, proxyIncs[bestI].pc,
                                 proxyIncs[bestI].cc, proxyIncs.size(), (unsigned long long)m.frame, det);
                        }
                        else if (fit->second.detailed.size() != ready.size())
                        {
                            m.LogOnce(outLogs, "fammis:" + std::to_string(pk.vb_va) + ":" + std::to_string(pk.ib_va),
                                      "lod: family-mismatch proxy=%016llx/%016llx vb=%llx ib=%llx known=%zu new=%zu (keeping first)",
                                      (unsigned long long)pk.vs, (unsigned long long)pk.ps, (unsigned long long)pk.vb_va,
                                      (unsigned long long)pk.ib_va, fit->second.detailed.size(), ready.size());
                        }
                    }
                }
            }
        }
    }

    // World-matrix matched swap diagnostics (config lod_matdisc=1; no replay/learning side effects).
    // Detailed draws and the proxy draw for the same model placement carry the same VS-CB mL2W world
    // matrix; grouping exited candidates by that fingerprint filters out unrelated camera-culled draws.
    if (m.matdisc_enabled)
    {
        struct Hit
        {
            const DrawKey* k;
            float tr[3];
        };
        std::unordered_map<uint64_t, std::vector<Hit>> exitsByMat;
        for (const auto& kv : m.prev)
        {
            if (kv.second.count == 0 || kv.second.nmat == 0 || !IsOpaqueCandidateKey(kv.first))
                continue;
            auto cit = m.cur.find(kv.first);
            if (cit != m.cur.end() && cit->second.count > 0)
                continue;
            for (uint8_t mi = 0; mi < kv.second.nmat; ++mi)
                exitsByMat[kv.second.mat_hash[mi]].push_back({&kv.first, {kv.second.mat_tr[mi][0], kv.second.mat_tr[mi][1], kv.second.mat_tr[mi][2]}});
        }
        if (!exitsByMat.empty())
        {
            for (const auto& kv : m.cur)
            {
                if (kv.second.count == 0 || !IsProxyLikeKey(kv.first) || kv.second.nmat == 0)
                    continue;
                auto pit = m.prev.find(kv.first);
                uint32_t pc = pit == m.prev.end() ? 0 : pit->second.count;
                if (kv.second.count <= pc)
                    continue;
                for (uint8_t mi = 0; mi < kv.second.nmat; ++mi)
                {
                    auto eit = exitsByMat.find(kv.second.mat_hash[mi]);
                    if (eit == exitsByMat.end() || eit->second.empty())
                        continue;
                    // unique exit keys + idx sum for this world matrix
                    std::vector<const Hit*> hv;
                    uint64_t idxsum = 0;
                    for (const Hit& h : eit->second)
                    {
                        bool dup = false;
                        for (const Hit* o : hv)
                            if (o->k == h.k) { dup = true; break; }
                        if (dup) continue;
                        hv.push_back(&h);
                        idxsum += h.k->idx;
                    }
                    if (hv.empty() || idxsum < 5000)
                        continue;
                    m.matdisc_events++;
                    if (m.matdisc_logged < 1000)
                    {
                        char line[3200];
                        int off = std::snprintf(line, sizeof(line),
                            "lod: matdisc #%llu f=%llu proxy=%016llx/%016llx idx=%u vb=%llx ib=%llx n=%u->%u m=%016llx tr=%.2f/%.2f/%.2f detn=%zu idxsum=%llu",
                            (unsigned long long)(m.matdisc_logged + 1), (unsigned long long)m.frame,
                            (unsigned long long)kv.first.vs, (unsigned long long)kv.first.ps, kv.first.idx,
                            (unsigned long long)kv.first.vb_va, (unsigned long long)kv.first.ib_va, pc, kv.second.count,
                            (unsigned long long)kv.second.mat_hash[mi], kv.second.mat_tr[mi][0], kv.second.mat_tr[mi][1],
                            kv.second.mat_tr[mi][2], hv.size(), (unsigned long long)idxsum);
                        size_t shown = 0;
                        for (const Hit* hp : hv)
                        {
                            if (shown >= 8 || off > (int)sizeof(line) - 210)
                                break;
                            off += std::snprintf(line + off, sizeof(line) - off,
                                " det[vs=%016llx ps=%016llx idx=%u str=%u vb=%llx ib=%llx si=%u bv=%d]",
                                (unsigned long long)hp->k->vs, (unsigned long long)hp->k->ps, hp->k->idx,
                                hp->k->stride, (unsigned long long)hp->k->vb_va, (unsigned long long)hp->k->ib_va,
                                hp->k->start_index, hp->k->base_vertex);
                            shown++;
                        }
                        if (outLogs)
                            outLogs->push_back(line);
                        m.matdisc_logged++;
                    }
                }
            }
        }
    }

    // Placement-group transition log (config lod_place=1; no replay/learning side effects).
    // Groups all opaque candidate/proxy draws of one frame by placement world-matrix fingerprint and
    // logs when a placement's draw group drops from a detailed group (idxsum >= 4000) to a much smaller
    // group in the next frame while the placement keeps being drawn (LOD downgrade, not culling).
    if (m.place_enabled)
    {
        struct PGroup
        {
            std::vector<const DrawKey*> keys;
            uint64_t idxsum = 0;
            bool has_detailed = false;
        };
        auto buildGroups = [&](const auto& src, std::unordered_map<uint64_t, PGroup>& out) {
            for (const auto& kv : src)
            {
                if (kv.second.count == 0 || kv.second.nmat == 0)
                    continue;
                for (uint8_t mi = 0; mi < kv.second.nmat; ++mi)
                {
                    uint64_t h = kv.second.mat_hash[mi];
                    PGroup& g = out[h];
                    bool dup = false;
                    for (const DrawKey* kp : g.keys)
                        if (kp == &kv.first) { dup = true; break; }
                    if (dup) continue;
                    g.keys.push_back(&kv.first);
                    g.idxsum += kv.first.idx;
                    if (kv.first.idx >= 1000) g.has_detailed = true;
                }
            }
        };
        std::unordered_map<uint64_t, PGroup> gp, gc;
        buildGroups(m.prev, gp);
        buildGroups(m.cur, gc);
        m.place_groups_seen += gc.size();
        for (const auto& kv : gp)
        {
            const PGroup& p = kv.second;
            auto cit = gc.find(kv.first);
            if (cit == gc.end())
                continue; // placement disappeared (culled), not a downgrade
            const PGroup& c = cit->second;
            if (p.idxsum < 4000 || !p.has_detailed)
                continue;
            bool curSmall = (c.idxsum * 5 <= p.idxsum) && (c.idxsum < p.idxsum);
            bool curTiny = true;
            for (const DrawKey* kp : c.keys)
                if (kp->idx > 24) { curTiny = false; break; }
            if (!curSmall && !curTiny)
                continue;
            // require most detailed keys to be absent from current group (actual swap, not partial add)
            size_t overlap = 0;
            for (const DrawKey* pk : p.keys)
                for (const DrawKey* ck : c.keys)
                    if (*pk == *ck) { overlap++; break; }
            if (overlap * 2 >= p.keys.size())
                continue;
            m.place_transitions++;
            if (m.place_logged < 2000)
            {
                char line[6000];
                int off = std::snprintf(line, sizeof(line),
                    "lod: place #%llu f=%llu m=%016llx prevn=%zu previdx=%llu curn=%zu curidx=%llu ratio=%.3f prev=[",
                    (unsigned long long)(m.place_logged + 1), (unsigned long long)m.frame,
                    (unsigned long long)kv.first, p.keys.size(), (unsigned long long)p.idxsum, c.keys.size(),
                    (unsigned long long)c.idxsum, p.idxsum ? double(c.idxsum) / double(p.idxsum) : 0.0);
                size_t shown = 0;
                for (const DrawKey* pk : p.keys)
                {
                    if (shown >= 24 || off > (int)sizeof(line) - 220)
                        break;
                    off += std::snprintf(line + off, sizeof(line) - off,
                        " %s%016llx/%016llx idx=%u str=%u vb=%llx ib=%llx si=%u bv=%d", shown ? "," : "",
                        (unsigned long long)pk->vs, (unsigned long long)pk->ps, pk->idx, pk->stride,
                        (unsigned long long)pk->vb_va, (unsigned long long)pk->ib_va, pk->start_index, pk->base_vertex);
                    shown++;
                }
                if (shown < p.keys.size() && off < (int)sizeof(line) - 40)
                    off += std::snprintf(line + off, sizeof(line) - off, ",+%zu", p.keys.size() - shown);
                off += std::snprintf(line + off, sizeof(line) - off, "] cur=[");
                shown = 0;
                for (const DrawKey* ck : c.keys)
                {
                    if (shown >= 12 || off > (int)sizeof(line) - 220)
                        break;
                    off += std::snprintf(line + off, sizeof(line) - off,
                        " %s%016llx/%016llx idx=%u str=%u vb=%llx ib=%llx si=%u bv=%d", shown ? "," : "",
                        (unsigned long long)ck->vs, (unsigned long long)ck->ps, ck->idx, ck->stride,
                        (unsigned long long)ck->vb_va, (unsigned long long)ck->ib_va, ck->start_index, ck->base_vertex);
                    shown++;
                }
                if (shown < c.keys.size() && off < (int)sizeof(line) - 40)
                    off += std::snprintf(line + off, sizeof(line) - off, ",+%zu", c.keys.size() - shown);
                std::snprintf(line + off, sizeof(line) - off, "]");
                if (outLogs)
                    outLogs->push_back(line);
                m.place_logged++;
            }
        }
    }

    // Automatic placement-keyed family learning (config lod_auto=1).
    //  - Every clean all-detailed placement group drawn natively is proactively watched, so its draws
    //    are already snapshotted/validated while still visible (no dependence on a detailed LOD ever
    //    coming back after a swap).
    //  - When a placement's full group next swaps to tiny proxy draw(s) (idx<=24) while the placement
    //    keeps being drawn, the detailed snapshots are used to register a family immediately (or after
    //    a later swap if snapshots were not ready yet). Families are keyed by each proxy draw key,
    //    which includes the placement matrix fingerprint.
    if (m.auto_enabled)
    {
        struct AGroup
        {
            std::vector<const DrawKey*> keys;
            uint64_t idxsum = 0;
            uint64_t detidxsum = 0;
            uint32_t det_count = 0;
            uint64_t sig_s1 = 0;
            uint64_t sig_s2 = 0;
            uint64_t det_sig = 0;
            bool has_detailed = false;
            bool all_tiny = true;
            bool preset = false;
        };
        auto buildA = [&](const auto& src, std::unordered_map<uint64_t, AGroup>& out) {
            for (const auto& kv : src)
            {
                if (kv.second.count == 0 || kv.first.mat == 0)
                    continue;
                if (!IsOpaqueCandidateKey(kv.first) && !IsProxyLikeKey(kv.first))
                    continue;
                AGroup& g = out[kv.first.mat];
                g.keys.push_back(&kv.first);
                g.idxsum += kv.first.idx;
                if (kv.first.idx > kMaxProxyIdx)
                {
                    g.has_detailed = true;
                    g.all_tiny = false;
                    g.detidxsum += kv.first.idx;
                    g.det_count++;
                    const uint64_t x = Impl::AutoSigOfKey(kv.first);
                    g.sig_s1 += x;
                    g.sig_s2 += (x << 17) | (x >> 47);
                }
                if (IsPresetTDetailedSigKey(SigOf(kv.first)))
                    g.preset = true;
            }
            for (auto& kv : out)
            {
                AGroup& g = kv.second;
                g.det_sig = Impl::Mix64((g.sig_s1 + 0x9e3779b97f4a7c15ULL * g.sig_s2) ^
                                        (uint64_t(g.det_count) * 0xd6e8feb86659fd93ULL));
            }
        };
        std::unordered_map<uint64_t, AGroup> ap, ac;
        buildA(m.prev, ap);
        buildA(m.cur, ac);

        auto watchDetailed = [&](const AGroup& g) {
            for (const DrawKey* pk : g.keys)
            {
                if (!IsOpaqueCandidateKey(*pk))
                    continue;
                if (m.family_keys.find(*pk) != m.family_keys.end())
                    continue;
                if (m.auto_watch_keys.size() >= 8192)
                    break;
                m.auto_watch_keys.insert(*pk);
            }
        };
        auto eligible = [&](const AGroup& g) {
            return g.has_detailed && !g.preset && g.det_count >= 1 && g.det_count <= kMaxFamilyDetailed &&
                   g.detidxsum >= 3500;
        };

        // Downgrade detection: a placement's detail-bearing group (which may include small persistent
        // draws alongside the detailed draws) is replaced by a tiny proxy group (idx<=24, 1..4 draws)
        // at the same placement while the placement keeps being drawn.
        for (const auto& kv : ap)
        {
            const uint64_t h = kv.first;
            const AGroup& pg = kv.second;
            auto cit = ac.find(h);
            if (cit == ac.end())
                continue; // placement disappeared (culled), not a downgrade
            const AGroup& cg = cit->second;
            if (!eligible(pg) || cg.keys.empty() || cg.keys.size() > 4 || !cg.all_tiny)
                continue;
            if (cg.idxsum * 4 >= pg.detidxsum)
                continue;
            if (m.auto_prone_sigs.insert(pg.det_sig).second)
            {
                if (m.auto_prone_logged < 24 || (m.auto_prone_logged % 64) == 0)
                {
                    uint64_t demoidx = 0;
                    for (const DrawKey* pk : pg.keys)
                        if (IsOpaqueCandidateKey(*pk)) { demoidx = pk->idx; break; }
                    Emit(outLogs, "lod: auto sig add sig=%016llx detn=%u detidxsum=%llu sample=%016llx/%016llx idx=%llu frame=%llu",
                         (unsigned long long)pg.det_sig, pg.det_count, (unsigned long long)pg.detidxsum,
                         (unsigned long long)pg.keys[0]->vs, (unsigned long long)pg.keys[0]->ps,
                         (unsigned long long)demoidx, (unsigned long long)m.frame);
                }
                m.auto_prone_logged++;
            }
            bool skip = false;
            std::vector<DrawKey> detailed;
            detailed.reserve(pg.keys.size());
            for (const DrawKey* pk : pg.keys)
            {
                if (!IsOpaqueCandidateKey(*pk))
                    continue;
                if (m.family_keys.find(*pk) != m.family_keys.end())
                {
                    skip = true;
                    break;
                }
                detailed.push_back(*pk);
            }
            if (skip || detailed.empty() || detailed.size() > kMaxFamilyDetailed)
                continue;
            watchDetailed(pg);
            // if all proxy keys already have families, nothing to do
            bool anyNewProxy = false;
            for (const DrawKey* ck : cg.keys)
                if (m.families.find(*ck) == m.families.end())
                    anyNewProxy = true;
            if (!anyNewProxy)
                continue;

            bool ready = true;
            uint32_t lo = 0xFFFFFFFFu, hi = 0;
            for (const DrawKey& dk : detailed)
            {
                auto sit = m.snaps.find(dk);
                if (sit == m.snaps.end())
                {
                    ready = false;
                    break;
                }
                const Impl::Snapshot& sn = sit->second;
                if (!sn.valid || !sn.cb_ready || !sn.pinned || sn.stable_struct < kMinStableStruct ||
                    sn.last_frame + 1 != m.frame)
                {
                    ready = false;
                    break;
                }
                if (sn.last_ordinal < lo) lo = sn.last_ordinal;
                if (sn.last_ordinal > hi) hi = sn.last_ordinal;
            }
            if (!ready)
            {
                Impl::AutoPending& pend = m.auto_pending[h];
                if (pend.swaps == 0)
                {
                    pend.first_frame = m.frame;
                    m.auto_pending_seen++;
                    if (m.auto_pending_seen <= 24 || (m.auto_pending_seen % 64) == 0)
                        Emit(outLogs, "lod: auto watch placement=%016llx sig=%016llx proxy=%016llx/%016llx idx=%u vb=%llx ib=%llx proxies=%zu prevn=%zu previdx=%llu frame=%llu",
                             (unsigned long long)h, (unsigned long long)pg.det_sig,
                             (unsigned long long)cg.keys[0]->vs, (unsigned long long)cg.keys[0]->ps,
                             cg.keys[0]->idx, (unsigned long long)cg.keys[0]->vb_va,
                             (unsigned long long)cg.keys[0]->ib_va, cg.keys.size(), pg.keys.size(),
                             (unsigned long long)pg.idxsum, (unsigned long long)m.frame);
                }
                pend.proxy = *cg.keys[0];
                pend.detailed = detailed;
                pend.swaps++;
                continue;
            }
            std::sort(detailed.begin(), detailed.end(), [&](const DrawKey& a, const DrawKey& b) {
                return m.snaps[a].last_ordinal < m.snaps[b].last_ordinal;
            });
            Impl::Family fam;
            fam.proxy = *cg.keys[0];
            fam.learned_frame = m.frame;
            fam.idx_sum = static_cast<uint32_t>(pg.detidxsum);
            fam.preset = false;
            fam.placement_mat = h;
            for (const DrawKey& dk : detailed)
            {
                fam.detailed.push_back(dk);
                m.family_keys.insert(dk);
            }
            const size_t detn = fam.detailed.size();
            for (const DrawKey* ck : cg.keys)
                m.families[*ck] = fam;
            m.families_learned++;
            m.auto_families++;
            m.auto_pending.erase(h);
            Emit(outLogs, "lod: learned family auto placement=%016llx sig=%016llx proxy=%016llx/%016llx vb=%llx ib=%llx idx=%u proxies=%zu detailed=%zu idxsum=%llu span=[%u..%u] frame=%llu",
                 (unsigned long long)h, (unsigned long long)pg.det_sig,
                 (unsigned long long)cg.keys[0]->vs, (unsigned long long)cg.keys[0]->ps,
                 (unsigned long long)cg.keys[0]->vb_va, (unsigned long long)cg.keys[0]->ib_va,
                 cg.keys[0]->idx, cg.keys.size(), detn, (unsigned long long)pg.detidxsum, lo, hi,
                 (unsigned long long)m.frame);
        }

        // Proactive watch (after prone-set updates so a newly observed signature starts covering
        // the remaining detailed placements in this same frame): only groups whose detailed
        // signature multiset has been seen downgrading before are snapshotted while still detailed.
        for (const auto& kv : ac)
        {
            const AGroup& g = kv.second;
            if (!eligible(g))
                continue;
            if (m.auto_prone_sigs.find(g.det_sig) == m.auto_prone_sigs.end())
                continue;
            watchDetailed(g);
        }
    }
    m.prev.swap(m.cur);
    m.cur.clear();
    m.frame++;
    m.cur_ordinal = 0;

    if (m.families_learned > 0 && (m.frame % 64) == 0)
        m.RefreshFamilyHeldFlags();
    m.EvictOldSnapshots();

    if ((m.frame % 600) == 0)
    {
        char reasons[512];
        int off = 0;
        for (const auto& kv : m.fb_reasons)
        {
            if (off >= (int)sizeof(reasons) - 48)
                break;
            off += std::snprintf(reasons + off, sizeof(reasons) - off, "%s%s:%llu", off ? "," : "", kv.first.c_str(),
                                 (unsigned long long)kv.second);
        }
        if (!off)
            reasons[0] = 0;
        Emit(outLogs, "lod: summary frames=%llu draws=%llu cand=%llu proxy_like=%llu families=%zu learned=%llu generic=%llu watch=%zu wev=%llu hits=%llu replays=%llu suppressed=%llu fallbacks=%llu snaps=%zu evicted=%llu cb_ready=%llu cb_deferred=%llu fb=[%s]",
             (unsigned long long)m.frame, (unsigned long long)m.draws_seen, (unsigned long long)m.candidates_tracked,
             (unsigned long long)m.proxy_like_seen, m.families.size(), (unsigned long long)m.families_learned,
             (unsigned long long)m.generic_families, m.watch_sigs.size(), (unsigned long long)m.watch_evicted,
             (unsigned long long)m.proxy_hits,
             (unsigned long long)m.replays, (unsigned long long)m.suppressed, (unsigned long long)m.fallbacks,
             m.snaps.size(), (unsigned long long)m.snapshots_evicted, (unsigned long long)m.cb_ready_snaps,
             (unsigned long long)m.cb_deferred, reasons);
        if (m.matdisc_enabled)
            Emit(outLogs, "lod: matsum frames=%llu samples=%llu ok=%llu ev=%llu logged=%llu",
                 (unsigned long long)m.frame, (unsigned long long)m.matdisc_samples, (unsigned long long)m.matdisc_ok,
                 (unsigned long long)m.matdisc_events, (unsigned long long)m.matdisc_logged);
        if (m.place_enabled)
            Emit(outLogs, "lod: placesum frames=%llu groups=%llu ev=%llu logged=%llu",
                 (unsigned long long)m.frame, (unsigned long long)m.place_groups_seen,
                 (unsigned long long)m.place_transitions, (unsigned long long)m.place_logged);
        if (m.auto_enabled)
            Emit(outLogs, "lod: autosum frames=%llu watch=%zu hits=%llu pending=%zu auto=%llu prone=%zu fp_hit=%llu fp_miss=%llu upds=%llu snaps=%zu",
                 (unsigned long long)m.frame, m.auto_watch_keys.size(), (unsigned long long)m.auto_watch_hits,
                 m.auto_pending.size(), (unsigned long long)m.auto_families, m.auto_prone_sigs.size(),
                 (unsigned long long)m.mat_fp_hits, (unsigned long long)m.mat_fp_misses,
                 (unsigned long long)m.snap_full_updates, m.snaps.size());
    }
}

LodManager& Lod()
{
    static LodManager* mgr = new LodManager();
    return *mgr;
}

} // namespace rtwh
