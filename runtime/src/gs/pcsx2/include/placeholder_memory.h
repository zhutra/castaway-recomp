// Part of ps2-native-recomp, GPL-3.0-or-later.
#pragma once

#ifdef _WIN32

#include "common/RedtapeWindows.h"

namespace ps2::gs::pcsx2 {

struct PlaceholderMemory
{
	decltype(&::VirtualAlloc2) alloc = nullptr;
	decltype(&::MapViewOfFile3) map = nullptr;
	decltype(&::UnmapViewOfFile2) unmap = nullptr;
	explicit operator bool() const { return alloc && map && unmap; }
};

inline const PlaceholderMemory& placeholder_memory()
{
	static const PlaceholderMemory functions = [] {
		PlaceholderMemory f;
		if (const HMODULE base = GetModuleHandleW(L"kernelbase.dll"))
		{
			f.alloc = reinterpret_cast<decltype(f.alloc)>(reinterpret_cast<void*>(GetProcAddress(base, "VirtualAlloc2")));
			f.map = reinterpret_cast<decltype(f.map)>(reinterpret_cast<void*>(GetProcAddress(base, "MapViewOfFile3")));
			f.unmap = reinterpret_cast<decltype(f.unmap)>(reinterpret_cast<void*>(GetProcAddress(base, "UnmapViewOfFile2")));
		}
		return f;
	}();
	return functions;
}

}

#define VirtualAlloc2 ps2::gs::pcsx2::placeholder_memory().alloc
#define MapViewOfFile3 ps2::gs::pcsx2::placeholder_memory().map
#define UnmapViewOfFile2 ps2::gs::pcsx2::placeholder_memory().unmap

#endif
