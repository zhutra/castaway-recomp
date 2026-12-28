#pragma once
#include <SDL.h>

inline bool xbox_pad(SDL_GameController *pad) {
    if (!pad) return false;
    switch (SDL_GameControllerGetType(pad)) {
    case SDL_CONTROLLER_TYPE_XBOX360: case SDL_CONTROLLER_TYPE_XBOXONE: return true;
    case SDL_CONTROLLER_TYPE_UNKNOWN: case SDL_CONTROLLER_TYPE_VIRTUAL: {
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
