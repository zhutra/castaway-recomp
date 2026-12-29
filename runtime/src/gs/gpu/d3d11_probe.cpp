#include "gpu.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>

#include "../pcsx2/include/graphics_cards.h"

namespace ps2::gs::gpu {

namespace {

std::string utf8(const wchar_t *text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

IDXGIAdapter1 *fastest(IDXGIFactory1 *factory) {
    IDXGIAdapter1 *first = nullptr;
    for (const graphics_cards::Card &card : graphics_cards::fastest_first(factory)) {
        if (!first) first = card.adapter;
        else card.adapter->Release();
    }
    if (!first && FAILED(factory->EnumAdapters1(0, &first))) first = nullptr;
    return first;
}

template <typename T> void release(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

}

bool hardware_d3d11(std::string &adapter) {
    adapter.clear();
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
    const auto create_factory = dxgi ? reinterpret_cast<CreateFactory>(reinterpret_cast<void *>(GetProcAddress(dxgi, "CreateDXGIFactory1"))) : nullptr;
    const auto create_device = d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(reinterpret_cast<void *>(GetProcAddress(d3d11, "D3D11CreateDevice"))) : nullptr;
    const bool warp = std::getenv("PS2_D3D11_PROBE") && std::string(std::getenv("PS2_D3D11_PROBE")) == "warp";
    bool hardware = false;
    IDXGIFactory1 *factory = nullptr;
    IDXGIAdapter1 *first = nullptr;
    ID3D11Device *device = nullptr;
    IDXGIDevice *dxgi_device = nullptr;
    IDXGIAdapter *used = nullptr;
    IDXGIAdapter1 *used1 = nullptr;
    if (!create_factory || !create_device) {
        std::fprintf(stderr, "[gpu] Direct3D 11 is not on this PC\n");
    } else if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || (!warp && !(first = fastest(factory)))) {
        std::fprintf(stderr, "[gpu] Direct3D 11: no adapter\n");
    } else {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL level{};
        IDXGIAdapter *on = warp ? nullptr : first;
        const D3D_DRIVER_TYPE type = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN;
        HRESULT hr = create_device(on, type, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &device, &level, nullptr);
        if (hr == E_INVALIDARG)
            hr = create_device(on, type, nullptr, 0, levels + 1, 2, D3D11_SDK_VERSION, &device, &level, nullptr);
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(hr) || !device) {
            std::fprintf(stderr, "[gpu] Direct3D 11: no device (%08lX)\n", static_cast<unsigned long>(hr));
        } else if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_device))) && SUCCEEDED(dxgi_device->GetAdapter(&used)) &&
                   SUCCEEDED(used->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void **>(&used1))) && SUCCEEDED(used1->GetDesc1(&desc))) {
            adapter = utf8(desc.Description);
            hardware = !graphics_cards::software(desc);
            std::fprintf(stderr, "[gpu] Direct3D 11: %s, feature level %u_%u, %s\n", adapter.c_str(), (static_cast<unsigned>(level) >> 12) & 0xFu, (static_cast<unsigned>(level) >> 8) & 0xFu,
                         hardware ? "a real graphics chip" : "a software adapter");
        }
    }
    release(used1);
    release(used);
    release(dxgi_device);
    release(device);
    release(first);
    release(factory);
    return hardware;
}

}

#else

namespace ps2::gs::gpu {
bool hardware_d3d11(std::string &adapter) {
    adapter.clear();
    return false;
}
}

#endif
