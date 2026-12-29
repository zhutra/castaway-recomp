// Part of ps2-native-recomp, GPL-3.0-or-later.
#pragma once

#include "Config.h"

#include <string>
#include <vector>

namespace VMManager
{
	bool HasValidVM();
	std::string GetDiscSerial();
	u32 GetDiscCRC();
	std::string GetTitle(bool prefer_en);

	namespace Internal
	{
		const std::vector<u32>& GetSoftwareRendererProcessorList();
	}
}
