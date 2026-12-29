// RTWH M1 skeleton smoke test: load the built proxy dxgi.dll explicitly,
// call its exported DXGI entry points, and enumerate adapters through the
// forwarded system implementation.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cwchar>

typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_DeclareRemovalSupport)();
typedef int (*PFN_ResolvedCount)();
typedef const char* (*PFN_BuildStage)();

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        std::fwprintf(stderr, L"usage: proxy_smoke <path-to-dxgi.dll>\n");
        return 2;
    }

    HMODULE mod = LoadLibraryW(argv[1]);
    if (!mod)
    {
        std::fwprintf(stderr, L"LoadLibraryW failed: %lu\n", GetLastError());
        return 3;
    }

    auto stage = (PFN_BuildStage)GetProcAddress(mod, "RTWH_ProxyBuildStage");
    auto count = (PFN_ResolvedCount)GetProcAddress(mod, "RTWH_ProxyResolvedExportCount");
    auto create1 = (PFN_CreateDXGIFactory1)GetProcAddress(mod, "CreateDXGIFactory1");
    auto declare = (PFN_DeclareRemovalSupport)GetProcAddress(mod, "DXGIDeclareAdapterRemovalSupport");
    std::printf("stage=%s resolved=%d create1=%p declare=%p\n",
                stage ? stage() : "<missing>", count ? count() : -1,
                (void*)create1, (void*)declare);

    if (!create1)
        return 4;

    IDXGIFactory1* factory = nullptr;
    HRESULT hr = create1(__uuidof(IDXGIFactory1), (void**)&factory);
    std::printf("CreateDXGIFactory1 hr=0x%08X factory=%p\n", (unsigned)hr, (void*)factory);
    if (FAILED(hr) || !factory)
        return 5;

    UINT countAdapters = 0;
    for (UINT i = 0;; ++i)
    {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;
        if (!adapter)
            break;
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        std::wprintf(L"adapter[%u] %ls dedicated=%llu\n", i, desc.Description,
                     (unsigned long long)desc.DedicatedVideoMemory);
        adapter->Release();
        ++countAdapters;
    }
    factory->Release();

    if (declare)
    {
        hr = declare();
        std::printf("DXGIDeclareAdapterRemovalSupport hr=0x%08X\n", (unsigned)hr);
    }

    if (countAdapters == 0)
    {
        std::printf("FAIL: no adapters enumerated through proxy\n");
        return 6;
    }
    std::printf("PASS: proxy forwarded DXGI creation and enumerated %u adapter(s)\n", countAdapters);
    return 0;
}
