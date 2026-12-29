<p align="center">
<img width="80" src="./castaway/icon.png" />
<h1 align="center">TS2 Castaway Recomp</h1>
</p>

Play 💿 `SLUS-21664` (PlayStation 2, USA) natively on Windows, Linux and handheld PCs. This unofficial port statically recompiles the game's original code into C++, so it runs directly on your computer.

> [!IMPORTANT]
> **This project does not include any game assets.** You need a disc image of your own, legally acquired copy of the game.

## What you need

- ≈ 2 GB of free disk space
- A graphics card with Vulkan (Linux) or DirectX (Windows)
- A 64-bit Intel or AMD processor with AVX2 (most since 2015)
- Your own game disc image, in `.iso` format (the USA version, **1.00**)

> Other versions of the game do not work. The CRC32 of the disc image this was made with is `67FF931D`.

## Features

- 📦 **Easy setup**  
- 🖥️ **16:9**, or the original 4:3  
- ⏩ **60 FPS**, or the original 30  
- 🖱️ **Controller, mouse and keyboard** support  
- 🎮 **Optimized for handhelds** in Gaming mode  
- ⚙️ **Settings menu** (press `F1`, or `View` + `Menu`)

## Settings

- **Aspect ratio**: 16:9, 4:3
- **Frame rate**: 60 FPS, 30 FPS
- **Controller style**: auto, PS, Xbox
- **Button layout**: auto, DualShock, Xbox
- **Resolution**: original, 720p, 1080p, 1440p, 4K
- **Display mode**: windowed, borderless, fullscreen

## How to play

[![Get it on RecompLauncher](https://recomplauncher.com/assets/press/launcher/badge-dark.svg)](https://recomplauncher.com/game/castaway-recomp)

Get the **Windows** or **Linux** download from the [**Releases** page](https://github.com/zhutra/castaway-recomp/releases/latest).

1. Unpack the download into a new folder
2. Run the `.exe`, or the `.sh` or `.AppImage` 
3. Choose "**Select disc**" and pick your disc image

> **Windows** 10 or newer (tested through Wine)  
> **Linux** with glibc 2.35 or newer (2022)

## Controls

| Original | Xbox controller | Keyboard and mouse |
|---|---|---|
| **`Settings`** | **`View` + `Menu`** | **`F1`** |
| `Left stick` | `Left stick` | `W` `A` `S` `D`, arrow keys |
| `Right stick` | `Right stick` | `I` `J` `K` `L`, or hold the middle mouse button and move |
| `D-pad` | `D-pad` | `T` `F` `G` `H`, mouse wheel; in menus also `W` `A` `S` `D`, arrow keys |
| `Cross` | `A` | `Space`, `X`, left click; in menus also `Enter` |
| `Circle` | `Y` | `V` |
| `Square` | `X` | `C` |
| `Triangle` | `B` | `Backspace`, `Z`, right click |
| `L1` / `R1` | `LB` / `RB` | `Q` / `E` |
| `L2` / `R2` | `LT` / `RT` | `U` / `O` |
| `L3` / `R3` | Press the sticks | `N` / `M` |
| `Start` | `Menu` | `Enter` |
| `Select` | `View` | `Tab` |
| `Full screen` | | `Alt` + `Enter` |

With the button layout **DualShock**, `Circle` is `B` and `Triangle` is `Y`, as on the original controller. **Auto** uses it for every controller that is not an Xbox one.

## Save files

Saves and settings are in the `play` folder, next to the program. The memory card is in `play/castaway.ps2`.

With [RecompLauncher](https://recomplauncher.com/), it's in `recompdata` inside the game's folder, and updates keep it.

To update, unpack the new version into a **new** folder and copy your old `play` folder into it. Check that your save is there before you delete the old folder.

If you open or install the AppImage, the `play` folder is in `~/.local/share/` instead. To update, just replace the `.AppImage` file.

## Credits

🏗️ **The foundation**
- [ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp) by exoteric33
- [ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) by Samir Nuri
- [PCSX2](https://pcsx2.net) by the PCSX2 Dev Team (graphics)

🧩 **The patches**
- 60 FPS by Gabominated
- 16:9 by Arapapa

📚 **The libraries**
- [SDL2](https://libsdl.org), [wgpu-native](https://github.com/gfx-rs/wgpu-native) and [shaderc](https://github.com/google/shaderc)
- [Karla](third_party/karla/Karla.txt) (font), drawn with [stb_truetype](third_party/stb/stb_truetype.h) by Sean Barrett

🛠️ **The compilers**

- [Python](https://www.python.org) by the Python Software Foundation
- [LLVM, Clang and LLD 21](https://llvm.org) from Ubuntu 26.04 (Linux)
- [llvm-mingw 20260908](https://github.com/mstorsjo/llvm-mingw) with [mingw-w64](https://www.mingw-w64.org) (Windows)

## License

All trademarks belong to their owners. No game code, pictures, sound or other game files are part of this project.
