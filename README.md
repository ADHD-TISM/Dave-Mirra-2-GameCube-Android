# Dave Mirra Freestyle BMX 2 (GameCube) for Android

A fan-made static recompilation of the GameCube game Dave Mirra Freestyle BMX 2 (USA, GBXE51) for Android
phones. The game's PowerPC code is translated to C and compiled for 64-bit ARM, so it runs natively on the
phone: no emulator, interpreter or JIT.

**No game data is in this repository.** You need your own copy of the game, dumped from your own disc as a
full `.iso` (1,459,978,240 bytes, game ID GBXE51). Everything made from it stays on your PC and your phone.

Not affiliated with or endorsed by the game's publishers or rights holders.

## Playing it

You need a Windows PC, the disc image, and a 64-bit ARM Android phone (Android 8 or newer, OpenGL ES 3.0).

1. Get the release folder and open **Dave Mirra 2 GC Launcher.exe**.
2. **Choose disc image** and pick your `.iso`.
3. **Set up**: the game is built from your disc on your PC, in about a minute.
4. **Make Android game pack**: the game is built for the phone and packed with your disc image (a 1.4 GB zip).
5. **Install on phone (USB)**: with USB debugging turned on, the launcher installs the app and copies the pack;
   the app imports it. Or copy the zip to the phone yourself and press Import in the app.

The game pack holds your game: never share it.

### Downloads the launcher makes (it asks first)

- Set up: the llvm-mingw C compiler and SDL3 from GitHub (about 200 MB).
- The first Android game pack: the Android NDK's compiler from Google (about 730 MB, 2 GB unpacked).
- The first Install on phone: adb (platform-tools) from Google (8 MB).

The NDK and adb come with Google's Android Software Development Kit License Agreement
(developer.android.com/studio/terms); the launcher names it before downloading. Every download is pinned to one
version and checked against its SHA-256.

## Layout

| Folder | What it is |
|---|---|
| `tools/` | The disc reader, PowerPC decoder and recompiler (`recomp_ppc.py`) |
| `runtime/` | The C runtime: memory, GameCube hardware, graphics (GX to OpenGL / GLES), audio, pads |
| `android/` | The Android app (Java) and its native glue |
| `launcher/` | `dm2gclauncher.py` (builds, packs and installs from the command line), the Windows launcher in `pc/` |
| `tests/` | Test scripts |

## Building from source

- Windows launcher: `sh launcher/pc/build.sh` (llvm-mingw with static SDL3).
- Android app: `sh android/build.sh arm64-v8a` (Android SDK and NDK r30).
- Release folder: `python -I launcher/make_release.py OUT python-3.12.8-embed-amd64.zip`.
- Command line: `python -I launcher/dm2gclauncher.py` prints its usage.

## Third-party code

- [Dear ImGui](https://github.com/ocornut/imgui) 1.93.1, MIT licence (`launcher/pc/imgui/LICENSE.txt`); one local
  change in `backends/imgui_impl_sdl3.cpp`, marked `dm2gc patch`.
- Roboto font, Apache License 2.0 (`launcher/pc/LICENSE-Roboto.txt`).
- SDL3, zlib licence: downloaded at set-up, not in this repository.

## Licence

The port's own code is GPL-3.0 (`LICENSE`). Third-party code keeps its own licence, listed above.
