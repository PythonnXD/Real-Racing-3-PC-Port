![RR3 PC Port](port/assets/pcport.png)
 # Real Racing 3 PC Port

[![Release](https://img.shields.io/github/v/release/PythonnXD/Real-Racing-3-PC-Port)](https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases)
[![Downloads](https://img.shields.io/github/downloads/PythonnXD/Real-Racing-3-PC-Port/total)](https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases)
![Stars](https://img.shields.io/github/stars/PythonnXD/Real-Racing-3-PC-Port)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/paithon_xd)

[![License](https://img.shields.io/github/license/PythonnXD/Real-Racing-3-PC-Port)](LICENSE)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C)

Supported Platform: [![Windows](https://custom-icon-badges.demolab.com/badge/Windows-0078D6?logo=windows11&logoColor=white)](#)

A native Windows port of Real Racing 3 **that is not 168 MB executable (not implying on some other port lol)**. It runs offline through Direct3D 11 (via ANGLE) and WASAPI audio, with keyboard, gamepad, and a built-in launcher packed into one executable.

> [!WARNING]
> This repo and its releases do not include any EA or Firemonkeys game files. You need to provide your own Real Racing 3 APK and `com.ea.games.r3_row` data folder.

## Support this project!

Support the project by giving the repo a star to get recognition, also share this project to everyone who's interested in Real Racing 3!

And if you want to improve the project, consider contribute to the project by finding bugs, fixing bugs or adding features. Simply fork the project, once done, make sure to read the `Contributing` section and pull requests.

## What's in it

Opening `rr3_pc.exe` brings up the launcher. Hit **Play** and the game starts right in the same process (or run `rr3_pc.exe --play` to skip the launcher).

Under the hood, Dynarmic translates the game's ARM64 binary into native x86-64 code on the fly, backed by a custom ELF64 loader, Bionic/JNI shims, ANGLE (OpenGL ES over Direct3D 11), DirectWrite text rendering, and WASAPI audio.

From the launcher you can tweak:
- Windowed, Borderless, and Fullscreen modes (`F10` cycles modes, `F11` or `Alt+Enter` toggles fullscreen) with automatic monitor fit
- V-Sync, frame rate cap, and removing the 30 FPS menu cap
- Native RR3 quality presets (`Low`, `Medium`, `High`, `Ultra`), render scale (`75%` to `200%`), and anisotropic filtering (`Off` to `16x`)
- Optional verbose console logs
- Remappable keyboard controls (`W`/`Up` throttle, `S`/`Space` brake, `A`/`D` or Arrows steer, `C` camera, `V` look back, `Esc` pause)
- Plug-and-play Xbox, DualShock 4, DualSense, and Switch Pro controllers (`A`/`RT` throttle, `X`/`LT` brake, `LB`/`Y` camera, `RB`/`B` look back, Left Stick or D-Pad steer)
- Save import and export (`character.2.dat` backups)
- Built-in update notifications and one-click or automatic updates from GitHub Releases

TETO HELLO HELLO TETO HELLOOOOOOOOO
![Kasane Teto](https://cdn.discordapp.com/attachments/822494544494723083/1577297100708782130/FDA46AEA-E6B4-4509-A81D-352FDFE5E7E0.png?ex=6b100be5&is=6b0eba65&hm=e809883a3bc4f9975f20cf14815470db459fc07900730f60e0385fc302c697b9&)

## Installing

> [!CAUTION]
> Don't extract the game into `C:\Program Files`, since Windows can block save writes there. Use a normal folder like `C:\Games\RealRacing3PC`. The launcher backs up your existing `userdata\doc` folder before importing a save, though keeping your own copy is still smart.

1. Grab `RealRacing3-PC-Port.zip` from [Releases](https://github.com/PythonnXD/Real-Racing-3-PC-Port/releases) and extract it somewhere writable like `C:\Games\RealRacing3PC`.
2. Make sure you have your **Real Racing 3 APK** (`arm64-v8a`) and **`com.ea.games.r3_row`** data folder (the one with `files\.depot` inside).
3. Run `rr3_pc.exe` and go to **Files & saves**.
4. Pick your **Real Racing 3 APK** and click **Extract**. This copies `libRealRacing3.so`, `libc++_shared.so`, and `libfmodex.so` into `work_bins`.
5. Pick your `com.ea.games.r3_row` folder (or its `files` subfolder) under **Data folder**. Once both check out, the bottom-left status switches to **Ready to launch**.
6. If you have an existing Android save, click **Import save** and pick your `character.2.dat` or `.zip` backup.
7. Set up Display, Graphics, and Controls however you like, then hit **Play**.

Your original APK and `com.ea.games.r3_row` folder are never modified. Everything the game writes goes into the local `userdata` folder.

## System requirements

> [!IMPORTANT]
> Both 64-bit Windows and a 64-bit (`arm64-v8a`) Android APK and `armeabi-v7a` APKs are required. 32-bit Windows are not supported.

| | Minimum | Recommended |
| --- | --- | --- |
| OS | Windows 7? (64-Bit) and up | Windows 7? (64-Bit) and up |
| CPU | Intel Core i3-6100 / AMD Ryzen 3 1200 | Intel Core i5-10400 / AMD Ryzen 5 3600 |
| RAM | 4 GB | 8 GB |
| Graphics | Intel UHD 620 / NVIDIA GTX 750 / AMD R7 260 | NVIDIA GTX 1050 / AMD RX 560 |
| Storage | 10 GB free space | 10 GB free space |

## FAQ

### Is this an emulator?
No. There's no Android, Linux kernel, or VM running. `rr3_pc.exe` translates ARM64 instructions straight into native x86-64 code with Dynarmic and calls Windows APIs (Direct3D 11 via ANGLE, WASAPI, DirectWrite, SDL2) directly.

### Can you provide the game data?
No. All tracks, cars, audio, UI assets, and game binaries belong to EA and Firemonkeys, so you have to supply your own copy.

### Why does it need the APK?
The `com.ea.games.r3_row` folder only has assets inside `.depot`. The compiled engine libraries (`libRealRacing3.so`, `libc++_shared.so`, and `libfmodex.so`) live inside the APK, so the launcher extracts them once to run the game.

### What version does it work with right now?
Tested perfectly on (Vanilla) Real Racing 3 v14.0.1 (`arm64-v8a`), Project Resurrection (`Online currently doesn't work`), v7.6.0, v3.6.0.
Few versions of RR3 should work but they are not tested so i'm not sure, report it in issues if you encounter any problem with the version you try to launch.

### Can it work with other versions of Real Racing 3?
Untested. Other `arm64-v8a` builds may boot, though some PC patches are locked to the tested binary so unknown builds don't break. 32-bit `armeabi-v7a` APKs won't work.

### Can I play Project Resurrection with this?
Yes, but not a smooth experience. Point **Data folder** at your extracted Project Resurrection `com.ea.games.r3_row` folder and select a matching `arm64-v8a` APK in **Files & saves**. The port detects the pack's texture format and UI assets on startup, though the Project Resurrection's online functionality is still unplayable.

### What GPU file of the game does it need?
Any of them. The port scans your `.depot` folder on startup and works with Adreno (`.atc.dds.z`), Mali (`.etc.dds.z`), Xclipse/Tegra (`.dxt.dds.z`), and PowerVR (`.ptc.pvr.z`) packs. You do not need to match the Android GPU variant to your PC graphics card.

If you have a choice, Adreno is the most tested so far, and DXT packs decode directly on your PC GPU while Adreno, Mali, and PowerVR decode on the CPU as textures load.

### Why do I get stuck on the downloading assets screen?
If you already have the full game data and still get stuck on "Downloading assets", check these:

- Update to the latest release. Older builds only exposed Adreno textures and had stricter UI resolution checks, which caused Mali, Xclipse, PowerVR, and high-resolution phone backups to get stuck looking for missing files.
- Make sure your APK and `com.ea.games.r3_row` backup come from the same game build. If the build ID inside `.depot/asset_list_base.txtCache.txt` does not match the APK, the game treats the local files as outdated and tries to re-download them.
- Keep your APK path set in **Files & saves**. If your backup only copied `.depot` without `files/apk/res/`, the port needs the APK to unpack its internal resource files into `userdata/apk/res/`.
- Double-check that your selected **Data folder** points to `com.ea.games.r3_row` (with `files\.depot` inside) and that the archive finished extracting cleanly.

Turning on **Verbose logs** under **Graphics** prints a `[RR3] Depot profile:` line on startup showing the detected GPU format, UI tier, `apk_res` status, and `cache_build` ID, which helps narrow down what mismatched.

### Is it done?
Not yet, some bugs, compatibility, performance are still worked on, online implementation (Project Resurrection Online Functionality) is coming soon.

### Will you make the port for Linux and macOS?
Windows is the focus right now, though a Linux port is possible later since most of the core runtime (`Dynarmic`, `SDL2`, `zlib`) is already cross-platform and only the Windows-specific layers (Win32 launcher, DirectWrite, ANGLE D3D11, and Win32 memory calls) need Linux equivalents. Community PRs are welcome.

If you're on an Apple Silicon Mac, someone has already put together a macOS port using the stuff on my repo that you can check out [here on Github]([https://www.reddit.com/r/RealRacing3/s/UUhAgimbK8](https://github.com/RegorTheDodger/Real-Racing-3-Mac)).

## Building from source

You'll need Visual Studio 2022 (MSVC x64 C++20), CMake, and Ninja, plus these dependencies under `port/third_party/`:

- `dynarmic` (A64 frontend with bundled externals)
- `boost` (headers for Dynarmic)
- `zlib`
- `SDL2` (VC x64 prebuilt)
- `angle/angle-x64` (`libEGL.dll`, `libGLESv2.dll`, `d3dcompiler_47.dll`, headers, and `.lib`)
- `single_header/rg_etc1.{h,cpp}`

Then build and package:

```bat
port\build.cmd rr3_pc test_input_resize
port\package_dist.cmd
```

## AI usage

AI is used to help write parts of the codebase, including the runtime shims, graphics and audio bridges, and the Win32 launcher. Every build and fix gets compiled and tested on real Windows hardware against the Android version so the visuals, audio, UI, quality presets, and controls match the original game.

## Credits

Built with help from these open-source projects:

- [azahar-emu/dynarmic](https://github.com/azahar-emu/dynarmic) (fork of [merryhime/dynarmic](https://github.com/merryhime/dynarmic)): ARM64-to-x64 JIT
- [azahar-emu/ext-boost](https://github.com/azahar-emu/ext-boost): Boost headers for Dynarmic
- [google/angle](https://github.com/google/angle) (Win64 builds from [mmozeiko/build-angle](https://github.com/mmozeiko/build-angle)): OpenGL ES to Direct3D 11
- [libsdl-org/SDL](https://github.com/libsdl-org/SDL): windowing, WASAPI audio, and keyboard/gamepad input
- [madler/zlib](https://github.com/madler/zlib): ZIP inflation, PNG dumps, and save backups
- [richgel999/rg-etc1](https://github.com/richgel999/rg-etc1): ETC1 texture decoding
- [nothings/stb](https://github.com/nothings/stb): `stb_image.h`
- [Project Resurrection](https://prr3.devel60.net/): A revival project this port uses for online functionality and the recommended distributor to play with the port

## License

The runtime and launcher source code is licensed under the [GNU General Public License v3.0](LICENSE). You can use, modify, and redistribute it under GPL-3.0 terms.

Real Racing 3 and all associated trademarks, binaries, and game assets belong to Electronic Arts Inc. and Firemonkeys.

This project is not affiliate to Electronic Arts Inc. and Firemonkeys. 
