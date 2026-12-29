#pragma once

// RTWH: in-engine probes (MinHook on the decrypted runtime image of the game).
// All hooks validate the target prologue bytes against the known build image and fail closed
// (no hook / pass-through) when anything differs.
typedef void (*RtwhEngineTraceFn)(const char* fmt, ...);

void RtwhEngineProbeInit(RtwhEngineTraceFn trace, int enabled);
void RtwhEngineProbeLogDraw(uint64_t vs, uint64_t ps, uint32_t idx, uint64_t vb_va, uint64_t ib_va);
// 0 = read-only; 1..4 = force CLevelOfDetailComponent+0x40 to (mode-1) after PreUpdate.
void RtwhEngineProbeSetLodOverride(int mode);
// >1 = distance-LOD threshold scale (500/1000/4500 units * scale): promotes near field objects to lower LOD levels.
void RtwhEngineProbeSetLodScale(float scale);
// 1 = arm a one-shot hardware r/w watchpoint on up to 4 LOD components' +0x40 field to log its consumer's RIP/stack.
void RtwhEngineProbeSetLodWatch(int enabled);
// CGameHardwareDependentGraphicsConfig 0x78-byte row layout (verified from 0x1438cf3c0 stores):
//   +0x24 configPresetID, +0x28 modelQualityID (+0x2c..+0x3c etc. sub-quality IDs),
//   +0x68 RLRSampleScale, +0x6c shadowClipDistScale, +0x70 fieldObjectClipDistScale, +0x74 fieldObjectLODDistScale.
// Run 46-48 sweep: field proxies/LOD collapse at modelQualityID <= 2 and render correctly at modelQualityID == 3
// (High preset); RLRSampleScale and fieldObjectLODDistScale changes had no effect on the bug.
// >0 = floor CGameHardwareDependentGraphicsConfig.modelQualityID (+0x28) to this value when loaded.
void RtwhEngineProbeSetModelQualityFloor(int floor_value);

// Config sweep overrides (run 46/47): applied after each row load; -1 / 0 = leave field unchanged.
enum RtwhCfgSweepInt : int
{
    RTWH_CFG_INT_PRESET = 0,
    RTWH_CFG_INT_MODEL_QUALITY,
    RTWH_CFG_INT_TEXTURE_FILTERING,
    RTWH_CFG_INT_SHADOW_QUALITY,
    RTWH_CFG_INT_REFLECTION_QUALITY,
    RTWH_CFG_INT_GI,
    RTWH_CFG_INT_CLOUD_QUALITY,
    RTWH_CFG_INT_PARTICLES,
    RTWH_CFG_INT_PROCEDURAL_DENSITY,
    RTWH_CFG_INT_HDR,
    RTWH_CFG_INT_DOF,
    RTWH_CFG_INT_MOTION_BLUR,
    RTWH_CFG_INT_AO,
    RTWH_CFG_INT_COUNT
};
enum RtwhCfgSweepFloat : int
{
    RTWH_CFG_FLOAT_RLR_SAMPLE = 0,
    RTWH_CFG_FLOAT_SHADOW_CLIP,
    RTWH_CFG_FLOAT_FIELD_CLIP,
    RTWH_CFG_FLOAT_FIELD_LOD,
    RTWH_CFG_FLOAT_COUNT
};
void RtwhEngineProbeSetCfgSweepInt(int which, int value);
void RtwhEngineProbeSetCfgSweepFloat(int which, float value);
