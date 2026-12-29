// RTWH: single-file dxgi.dll proxy + OptiScaler/ASI plugin entry.
//
// Modes:
//   - dxgi.dll (game folder or OptiScaler\plugins\dxgi.dll): forwards the full system DXGI export
//     surface (20 exports) and lazily initializes the engine/config hook on CreateDXGIFactory*.
//   - RTWH.asi (OptiScaler\plugins or another ASI loader): DllMain skips DXGI forwarding;
//     InitializeASI / the ASI loader trigger RtwhHooksEnsureInitialized().
//   - Default release is "minimal mode": only the in-engine config hook (gfx_cfg) is installed.
//     The heavy D3D12 observer hooks only load when diagnostic keys are explicitly enabled.
//
// Logs: %LOCALAPPDATA%\RTWH\logs\proxy.log and m1_trace.log.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <iterator>

#include "rtwh_d3d12_hooks.h"

namespace {

FARPROC g_missing = nullptr;

HRESULT WINAPI MissingExport()
{
    return E_NOTIMPL;
}

// Factory creators are exported as C++ wrappers so they can lazily arm the
// D3D12 hook layer before the app calls D3D12CreateDevice.
extern "C" FARPROC p_CreateDXGIFactory = nullptr;
extern "C" FARPROC p_CreateDXGIFactory1 = nullptr;
extern "C" FARPROC p_CreateDXGIFactory2 = nullptr;

struct ExportBinding
{
    const char* name;
    FARPROC* slot;
};

// Non-factory exports are plain MASM thunks (dxgi_thunks.asm).
#define RTWH_EXPORT_LIST(X) \
    X(ApplyCompatResolutionQuirking) \
    X(CompatString) \
    X(CompatValue) \
    X(DXGID3D10CreateDevice) \
    X(DXGID3D10CreateLayeredDevice) \
    X(DXGID3D10GetLayeredDeviceSize) \
    X(DXGID3D10RegisterLayers) \
    X(DXGIDeclareAdapterRemovalSupport) \
    X(DXGIDisableVBlankVirtualization) \
    X(DXGIDumpJournal) \
    X(DXGIGetDebugInterface1) \
    X(DXGIReportAdapterConfiguration) \
    X(PIXBeginCapture) \
    X(PIXEndCapture) \
    X(PIXGetCaptureState) \
    X(SetAppCompatStringPointer) \
    X(UpdateHMDEmulationStatus)

#define RTWH_DECLARE_SLOT(name) extern "C" FARPROC p_##name = nullptr;
RTWH_EXPORT_LIST(RTWH_DECLARE_SLOT)
#undef RTWH_DECLARE_SLOT

ExportBinding g_bindings[] = {
#define RTWH_BIND_ENTRY(name) {#name, &p_##name},
    RTWH_EXPORT_LIST(RTWH_BIND_ENTRY)
#undef RTWH_BIND_ENTRY
};

HMODULE g_systemDxgi = nullptr;
int g_resolvedCount = 0;

void LogLine(const wchar_t* text)
{
    wchar_t base[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, (DWORD)std::size(base));
    if (n == 0 || n >= std::size(base) - 32)
        return;

    wchar_t dir[MAX_PATH * 2] = {};
    swprintf_s(dir, L"%s\\RTWH", base);
    CreateDirectoryW(dir, nullptr);

    wchar_t logDir[MAX_PATH * 2] = {};
    swprintf_s(logDir, L"%s\\logs", dir);
    CreateDirectoryW(logDir, nullptr);

    wchar_t path[MAX_PATH * 2] = {};
    swprintf_s(path, L"%s\\proxy.log", logDir);

    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t line[1024] = {};
    int len = swprintf_s(line, L"[%04u-%02u-%02u %02u:%02u:%02u] pid=%lu %s\r\n",
                         st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                         GetCurrentProcessId(), text);
    if (len > 0)
    {
        DWORD written = 0;
        WriteFile(f, line, (DWORD)(len * sizeof(wchar_t)), &written, nullptr);
    }
    CloseHandle(f);
}

bool BindExport(HMODULE systemDxgi, const char* name, FARPROC* slot)
{
    FARPROC p = GetProcAddress(systemDxgi, name);
    if (!p)
    {
        LogLine(L"WARN missing system DXGI export");
        *slot = g_missing;
        return false;
    }
    *slot = p;
    return true;
}

bool InitForwarders()
{
    wchar_t sysDir[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(sysDir, (UINT)std::size(sysDir));
    if (n == 0 || n >= std::size(sysDir) - 16)
        return false;

    wchar_t path[MAX_PATH + 32] = {};
    swprintf_s(path, L"%s\\dxgi.dll", sysDir);

    g_systemDxgi = LoadLibraryW(path);
    if (!g_systemDxgi)
    {
        wchar_t msg[512] = {};
        swprintf_s(msg, L"FAILED to load system dxgi.dll: %s (err=%lu)", path, GetLastError());
        LogLine(msg);
        return false;
    }

    g_missing = (FARPROC)&MissingExport;
    int ok = 0;
    for (auto& b : g_bindings)
    {
        if (BindExport(g_systemDxgi, b.name, b.slot))
            ++ok;
    }
    if (BindExport(g_systemDxgi, "CreateDXGIFactory", &p_CreateDXGIFactory)) ++ok;
    if (BindExport(g_systemDxgi, "CreateDXGIFactory1", &p_CreateDXGIFactory1)) ++ok;
    if (BindExport(g_systemDxgi, "CreateDXGIFactory2", &p_CreateDXGIFactory2)) ++ok;
    g_resolvedCount = ok;

    wchar_t msg[512] = {};
    swprintf_s(msg, L"proxy initialized: system=%s resolved=%d/20", path, ok);
    LogLine(msg);

    HMODULE selfMod = nullptr;
    wchar_t self[MAX_PATH * 2] = {};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&InitForwarders), &selfMod) &&
        selfMod)
    {
        GetModuleFileNameW(selfMod, self, (DWORD)std::size(self));
    }
    wchar_t selfMsg[MAX_PATH * 2 + 64] = {};
    swprintf_s(selfMsg, L"proxy module=%s", self);
    LogLine(selfMsg);
    return true;
}

} // namespace

extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory)
{
    RtwhHooksEnsureInitialized();
    using Fn = HRESULT(WINAPI*)(REFIID, void**);
    if (!p_CreateDXGIFactory)
        return E_FAIL;
    return reinterpret_cast<Fn>(p_CreateDXGIFactory)(riid, ppFactory);
}

extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    RtwhHooksEnsureInitialized();
    using Fn = HRESULT(WINAPI*)(REFIID, void**);
    if (!p_CreateDXGIFactory1)
        return E_FAIL;
    return reinterpret_cast<Fn>(p_CreateDXGIFactory1)(riid, ppFactory);
}

extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory)
{
    RtwhHooksEnsureInitialized();
    using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
    if (!p_CreateDXGIFactory2)
        return E_FAIL;
    return reinterpret_cast<Fn>(p_CreateDXGIFactory2)(flags, riid, ppFactory);
}

bool IsDxgiProxyModule()
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH * 2] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&InitForwarders), &self) ||
        !self)
        return true;
    if (GetModuleFileNameW(self, path, (DWORD)std::size(path)) == 0)
        return true;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"dxgi.dll") == 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);
        // Only act as a DXGI proxy when named dxgi.dll (game folder or OptiScaler\plugins\dxgi.dll).
        // As RTWH.asi (OptiScaler/ASI plugin) the loader calls InitializeASI instead.
        if (IsDxgiProxyModule())
            InitForwarders();
    }
    return TRUE;
}

// OptiScaler ASI loader (and other ASI loaders) call InitializeASI() right after LoadLibrary.
extern "C" __declspec(dllexport) void InitializeASI()
{
    LogLine(L"RTWH plugin mode: InitializeASI -> engine config hook");
    RtwhHooksEnsureInitialized();
}

extern "C" __declspec(dllexport) int RTWH_ProxyResolvedExportCount()
{
    return g_resolvedCount;
}

extern "C" __declspec(dllexport) const char* RTWH_ProxyBuildStage()
{
    return "rtwh-minimal-plus-asi";
}
