<p align="center"><img src="docs/screenshots/cerulean-banner.png" alt="Cerulean" width="800"></p>

<p align="center"><b>Pokémon: Let's Go, Pikachu!, rebuilt to run natively on Android, including traditional wild battle and catching mechanics.</b></p>

<p align="center">
  <a href="../../releases">Download</a> ·
  <a href="#traditional-wild-battles-and-catching">Wild battles</a> ·
  <a href="#60-fps">60 fps</a> ·
  <a href="#install">Install</a> ·
  <a href="#where-its-going">Roadmap</a>
</p>

Cerulean takes your own copy of Let's Go and turns its code into native ARM64 on your handheld. No Switch processor is
emulated while you play. The world, battles, catching and menus run at 60 fps, and an option brings back traditional
wild battles and capture mechanics.

> **Status:** early, but playable. Tested on the Retroid Pocket 6 and AYN Thor (Adreno 740), Retroid Pocket Duo (Adreno 722), and Samsung Galaxy Tab A11+ (Mali-G615 MC2) with Pikachu 1.0.0. The game
> hasn't been played from start to finish on it yet. Setup from an extracted folder has been tested on the device;
> setup from an `.xci` / `.nsp` or a PC package has not yet. **Let's Go, Eevee! has had less testing than Pikachu version but should work** on Android, and the options below
> marked "Pikachu" don't work on it.
>
> **Mali GPUs are only preliminarily supported.** Cerulean warns you on a Mali device; it lets you continue, but expect bugs until I can do more testing.

Cerulean contains **no game files**. You need your own legally obtained copy of the game.

## Why Cerulean

- **Native, not emulated.** The game's code is recompiled once, on your device, from your own copy. Graphics are still
  translated, but work is being done to nativize the rendering as much as possible. 
- **60 fps** in the world, battles, catching and menus, at the game's original speed.
- **Traditional wild battles.** Fight what you encounter, and catch it from the battle menu.
- **One app, one setup.** Pick your game, press **Set up**, press **Play**. A Windows PC tool is there if you prefer to save your device the heat.

## Traditional wild battles and catching

<p align="center"><img src="docs/screenshots/cerulean-catch.gif" alt="Traditional Battle + Catching Mechanics" width="600"></p>

Two switches in the sidebar change how wild Pokémon work:

- **Traditional Wild Battle Mode:** touching a wild Pokémon starts a battle with it, with a red version of the battle
  transition. While it's on, no battle has a time limit.
- **Traditional Catching Mode** (requires Traditional Wild Battle Mode enabled): **CATCH** in the battle menu opens the battle's own bag. Pick a ball
  or Berry. There is no aiming: the game's own formula decides the catch, using the Pokémon's HP and status. A ball that
  fails lets the wild Pokémon take its turn. Catch formula up for adjustment or refinement later.

Turn them on or off at any time. If you turn them on while playing, the CATCH button appears after the game restarts.
Pinap Berries haven't been tested.

## 60 fps

Some parts stay at the game's own 30 fps for now, because 60 causes larger bugs there:

- **Cutscenes.** At 60, characters jumped and animations broke. 
- **Conversations and textboxes.** A 60 fps version exists, but its text still types unevenly, so it isn't available yet.
- **The title screen and intro**, up to the first time you control your character.

You can also set the whole game to 30 fps in the sidebar, which uses less power.

## Everything else

- **A sidebar** (press Back in game): 30/60 fps, Docked or Handheld profile, dynamic resolution, a frame rate counter
  (off by default), mods, GPU drivers and the diagnostic log.
- **Mods:** import the Polished Pikachu or Enhanced Eevee ROM hack from the sidebar. It plays with its own save file.
- **Save import and export:** on the game picker, hold a game (or press X / Y), then **Save data**. The file is the
  game's own `savedata.bin`. With a ROM hack on, it is that hack's save.
- **GPU drivers:** import a Turnip driver package. A driver is native code, so only use ones you trust.
- **Local wireless over Wi-Fi** (experimental): Online features don't work;
  **Mystery Gift can stay on "Connecting" until you restart the game.**
- **ROM Hack Support** (experimental): <a href="https://diovento.wordpress.com/lgpplgee/">Polished Pikachu and Enhanced Eevee</a> confirmed; others unlikely to work at the moment.
- **Shader preparation:** setup prepares many of the game's shaders ahead of time. Expect some pop-in and short
  stutters the first time you see something; they shrink from the second launch.

## Requirements

| | |
| --- | --- |
| **Device** | 64-bit ARM, Android 13 or newer, Vulkan 1.3, a Qualcomm Adreno GPU. Tested on the Retroid Pocket 6. |
| **Minimally tested** | Mali GPUs. |
| **Game** | Let's Go, Pikachu! or Let's Go, Eevee! v1.0.0 (tested), from your own cartridge or eShop copy: `.xci`, `.nsp` or extracted files. |
| **Keys** | For `.xci` / `.nsp`: your own console's `prod.keys` (an `.nsp` may also need `title.keys`). |
| **Storage** | About 8 GB free during setup, in addition to your copy of the game; about 5 GB after. |
| **Memory** | 6 GB of RAM minimum. |

## Install

1. Download the latest APK from the [Releases page](../../releases).
2. Install it. Later versions install over it; **don't uninstall first** or you lose your saves.
3. Open Cerulean, pick Pikachu or Eevee, then choose where your game is: a game file (`.xci` / `.nsp` with
   `prod.keys`), an extracted folder (`exefs` and `romfs` or `romfs.bin`), or a PC package.
4. Press **Set up**. Setup unpacks the game, recompiles its code for your device and prepares shaders. On the Retroid
   Pocket 6 it took about 25 minutes from an extracted folder (not yet timed from an `.xci`). Keep the device
   charging; you can switch apps meanwhile. You can delete your own copy of the game file afterwards.
5. Press **Play**. Settings and mods are in the sidebar: press Back in game.

### Setting up on a PC instead

[`tools/pc_setup`](tools/pc_setup/README.md) builds the same game package on Windows, and can copy it to the device with
adb. A package only works with the app version it was built for.

## Privacy

Cerulean sends no telemetry at this time. The network permission is only for local wireless play and update notices.

## Reporting a bug

Attach a log to every crash or freeze report. In the sidebar, choose **Save diagnostic log**: it saves the log to
`Download/lgpe_logs` on your device. After a crash, Cerulean offers to save the log from that run the next time you open
it. Nothing is uploaded. The log contains app file paths and file names, so read it before you share it.

## Coming with further updates

Finishing 60 fps integration (cutscenes and conversations), further optimization, a 100% crash-free full playthrough, and possible online trading infrastructure. 

## Building

Cerulean is built on Windows with `py -3 tools/dev.py` (`runtime`, then `apk`), the Android SDK and NDK r30, a JDK,
CMake, Ninja and Python 3. Tell [`tools/dev.py`](tools/dev.py) where the tools and SDL3's sources are with environment
variables or `work/dev-paths.json` (its help text lists them); FFmpeg, shaderc and VMA go in `work/android-deps`. The
compiler kit for on-device setup comes from `tools/clang_kit.py`.

## Credits and licenses

Cerulean is Copyright (C) 2026 teton-dev, licensed under the [GNU GPL](LICENSE), version 3 or (at your option) any later version, without warranty. This includes
Cerulean's changes under `letsgo-recomp-main/`. The parts from other projects keep their own licenses.

Cerulean is built on [Let's Go Recomp](https://github.com/raulzrrs/letsgo-recomp) by raulzrrs, which builds on
[LAS Recomp](https://github.com/peiikai/LASRecomp) by Peiikai (both MIT; upstream's
[README](letsgo-recomp-main/README.md) and [license](letsgo-recomp-main/LICENSE)). It uses
[SDL](https://libsdl.org), [FFmpeg](https://ffmpeg.org) (LGPL), [shaderc](https://github.com/google/shaderc),
[libadrenotools](https://github.com/bylaws/libadrenotools), SMAA and Dear ImGui. On-device setup uses
[LLVM/Clang](https://llvm.org) as built by [Termux](https://github.com/termux/termux-packages),
[CPython](https://www.python.org) and [hactool](https://github.com/SciresM/hactool). All notices for what setup ships
are in [`android/THIRD_PARTY_NOTICES.md`](android/THIRD_PARTY_NOTICES.md) and in the app.

Not affiliated with Nintendo, The Pokémon Company, Game Freak or Creatures. Pokémon is a trademark of Nintendo.
