// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

namespace ImGuiManager
{
	bool Initialize();
	void Shutdown(bool);
	inline void WindowResized() {}
	inline void RequestScaleUpdate() {}
	inline void ReloadFonts() {}
	inline void NewFrame() {}
	inline void SkipFrame() {}
	inline void RenderOSD() {}
}
