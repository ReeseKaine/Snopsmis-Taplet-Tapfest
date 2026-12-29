# Snopsmis-Taplet-Tapfest (unofficial)

A PC port of The Simpsons: Tapped Out. Plays The Simpsons: Tapped Out on Windows and Linux, offline, with no server. The port loads the
game code from the player's own Android APK (version 4.69.5, 64-bit ARM) and runs it through
[dynarmic](https://github.com/azahar-emu/dynarmic), an ARM64 to x86-64 translator. The Android side
(Java, OpenGL ES, OpenAL, sockets, files) is replaced by C++, and the game's server is answered
inside the program. Towns are saved on the player's PC.

This repository holds no files from EA. Players need their own APK; the launcher can download the
DLC. Fan project, not made, supported or approved by Electronic Arts or by the makers of The Simpsons.

## Made with A.I.

Much of this project's code was written with the help of A.I. (Claude, by Anthropic),
directed and play-tested by the author.

Players: download a release and read its README.txt.

## Building

Linux (Ubuntu 24.04 or WSL), for both versions:

1. Packages: `sudo apt install build-essential cmake ninja-build mingw-w64`
2. dynarmic into `third_party/dynarmic`:
   `git clone https://github.com/azahar-emu/dynarmic third_party/dynarmic` (tested at commit
   a46601580d5512d324104f985b5f0209dc980ddc), then `git -C third_party/dynarmic submodule update --init`.
3. Boost 1.86 headers (header-only) unpacked as `~/tsto-deps/boost_1_86_0`.
4. SDL 3.4.20:
   - Linux: build SDL3 and put `include/` and `lib/` (libSDL3.so*) in `third_party/sdl3-linux`.
   - Windows: SDL's official `SDL3-devel-3.4.20-mingw` package, its `x86_64-w64-mingw32` folder as
     `third_party/sdl3-win`.
5. `./build.sh` (Linux, output `build/linux`) and `./build_win.sh` (Windows, output `build/win`).
   The first run of each builds dynarmic in `~/tsto-build`. `tools/package_release.sh` builds both
   and makes the release archives in `release/`.

`NOTES-dev.md` explains how the port works and what each part does.

## Licence

The port's own code: MIT (`LICENSE`). Third-party parts keep their own licences (dynarmic 0BSD with
fmt, mcl, xbyak, Zydis, Zycore and robin-map; SDL3 and zlib under the zlib licence; stb_truetype
public domain; DejaVu fonts). Release dates of the updates come from
[The Simpsons Wiki](https://simpsonswiki.com).
