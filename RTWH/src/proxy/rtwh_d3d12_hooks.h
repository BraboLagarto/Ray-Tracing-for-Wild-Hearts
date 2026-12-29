#pragma once

// RTWH M1: D3D12 observation hook layer.
// Lazily initializes MinHook and installs a D3D12CreateDevice hook. Called from
// the DXGI factory wrappers before the application can create a device.
void RtwhHooksEnsureInitialized();
