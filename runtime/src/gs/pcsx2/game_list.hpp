// Part of ps2-native-recomp, GPL-3.0-or-later.
// PCSX2's fixes for single games (the gsHWFixes of its GameIndex.yaml, pcsx2-gs/gs_hw_fixes.inc): finding a game's and setting them.
#pragma once

#include "Config.h"

#include <string>
#include <string_view>

namespace ps2::gs::pcsx2 {

std::string list_serial(std::string_view name);

std::string_view list_entry(std::string_view serial);

struct FixSettings
{
	std::string serial;
	bool list = true;
	int blending = -1;
	std::string own;
};

std::string apply_fixes(Pcsx2Config::GSOptions& gs, const FixSettings& settings);

}
