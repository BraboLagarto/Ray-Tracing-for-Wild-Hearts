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
// >0 = multiply CGameHardwareDependentGraphicsConfig.fieldObjectLODDistScale (+0x68) by this factor when loaded.
void RtwhEngineProbeSetCfgLodScale(float factor);
// >1 = floor CGameHardwareDependentGraphicsConfig.fieldObjectLODDistScale (+0x68) to this value when loaded.
void RtwhEngineProbeSetCfgLodFloor(float floor);
