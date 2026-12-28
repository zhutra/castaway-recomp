#pragma once
// Is this controller an Xbox one? For the game (host/window.cpp) and the first start (host/first_start.cpp).
#include <SDL.h>

// Only those that are known to be: every other one, of no known kind too, is taken for the game's own, a PlayStation controller. The same
// rule as in s2pets-recomp.
inline bool xbox_pad(SDL_GameController *pad) {
    if (!pad) return false;
    switch (SDL_GameControllerGetType(pad)) {
    case SDL_CONTROLLER_TYPE_XBOX360: case SDL_CONTROLLER_TYPE_XBOXONE: return true;
    case SDL_CONTROLLER_TYPE_UNKNOWN: case SDL_CONTROLLER_TYPE_VIRTUAL: {  // (virtual: the tests' controllers)
        // Steam calls the ROG Ally's controls an unknown controller of its own in Gaming Mode; it names the PlayStation and Nintendo
        // ones. An 'x' in the GUID is Windows' interface for Xbox controllers.
        const Uint16 vendor = SDL_GameControllerGetVendor(pad);
        if (vendor == 0x28de || vendor == 0x0b05 || vendor == 0x045e) return true;
#if SDL_VERSION_ATLEAST(2, 30, 0)
        if (SDL_GameControllerGetSteamHandle(pad) != 0) return true;
#endif
        return SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(pad)).data[14] == 'x';
    }
    default: return false;
    }
}
