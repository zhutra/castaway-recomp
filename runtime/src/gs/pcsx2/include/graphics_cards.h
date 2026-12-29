#pragma once
#include <windows.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <vector>

namespace graphics_cards {

struct Card {
    IDXGIAdapter1 *adapter;
    DXGI_ADAPTER_DESC1 desc;
};

inline bool software(const DXGI_ADAPTER_DESC1 &desc) {
    return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c);
}

inline std::vector<Card> fastest_first(IDXGIFactory1 *factory, bool *windows_order = nullptr) {
    std::vector<Card> cards;
    const auto add = [&cards](IDXGIAdapter1 *adapter) {
        Card card{adapter, {}};
        if (SUCCEEDED(adapter->GetDesc1(&card.desc)) && !software(card.desc)) cards.push_back(card);
        else adapter->Release();
    };
    IDXGIAdapter1 *adapter = nullptr;
    IDXGIFactory6 *ranking = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory6), reinterpret_cast<void **>(&ranking))) && ranking) {
        for (UINT i = 0; SUCCEEDED(ranking->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), reinterpret_cast<void **>(&adapter))); ++i)
            add(adapter);
        ranking->Release();
    }
    if (windows_order) *windows_order = !cards.empty();
    if (cards.empty()) {
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) add(adapter);
        std::stable_sort(cards.begin(), cards.end(), [](const Card &a, const Card &b) { return a.desc.DedicatedVideoMemory > b.desc.DedicatedVideoMemory; });
    }
    return cards;
}

}
