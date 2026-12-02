# SuperWonders — Super Mario Bros. Wonder PC Recompilation

> [!NOTE]
> **Nintendo Switch 2 Edition Port:** A port for the Nintendo Switch 2 version of *Super Mario Bros. Wonder* is currently being developed over at **[wondershot](https://github.com/Kendoismebutmaybenot/wondershot)** — go check it out!
> Please note that **this is not my repository/project**; for any issues, bug reports, or questions regarding it, please open an issue directly on [their repository](https://github.com/Kendoismebutmaybenot/wondershot/issues).

SuperWonders is a Windows and Linux x86-64 static recompilation of *Super Mario Bros. Wonder* (Nintendo Switch, base version 1.0.0 and update 1.2.1) for native execution on PC. Built on the DKB/TOTK recompilation framework with a custom Vulkan NVN backend, it aims for high-FPS, ultrawide, and feature-complete desktop play.

This repository contains source code and project documentation. It does not contain the builder package, the game, game assets, a game dump, firmware, or a compiled game. The separate Windows GUI Builder is distributed through [GitHub Releases](https://github.com/vfjoo888/SuperWonders/releases).

## Features

- **Full 1.0.0 & 1.2.1 support & shader preparation**: Compiles the known shader program catalog before the first frame and saves the Vulkan pipeline cache locally for faster subsequent launches.
- **13-language UI**: The launcher and **F1** in-game menu are translated into English, Italian, German, French, Spanish, Korean, Japanese, Arabic, Russian, Turkish, Dutch, Simplified Chinese, and Traditional Chinese (with bundled Noto fallback fonts), alongside full game-language selection.
- **Video & high-FPS**: Monitor selection, fullscreen/always-on-top, internal resolution presets (including **Native**), **21:9 / 32:9 ultrawide** and **16:10** aspect ratios, **HDR** output, FSR 1, FXAA & SMAA, anisotropic filtering, shadow map scaling, and frame-rate caps up to 240 FPS with high-FPS gameplay fixes (Wonder Seeds, rail interpolation, camera tracking, gravity/trail scaling).
- **Audio & Controls**: Volume/mute, background auto-mute/pause, Xbox/DualSense and Nintendo presets, full keyboard/controller/hotkey remapping, per-stick deadzones, 4x fast-forward, Switch 1/2 Joy-Con & Pro Controller 2 over Bluetooth, DualSense HD rumble & SixAxis gyro, and mouse-shake gyro (see [docs/JOYCONS.md](docs/JOYCONS.md)).
- **System & Save tools**: **F2** PNG screenshots with toast, quick **Open data / screenshots / saves folder** buttons, timestamped **Back up saves** button, emulator save import, configurable memory cleanup threshold, and **Low VRAM** profile.
- **Online & Cheats**: Nextendo Online integration and an in-game **Cheats** tab (99 lives, 999 Flower Coins, Invincibility, Moon Jump, and *Yoshi & Nabbit can take damage* — automatically disabled while Nextendo Online is active).
- **Auto-updater**: Background update checks with a clickable top-right update banner, live update progress card, and a post-update **What's New** dialog.

## Testing and compatibility

I have tested the project on a Windows and Linux PC with an **NVIDIA GeForce RTX 5060 Ti**. A contributor tested on his AMD RX 9070XT on both Windows and Linux. 

**Support on intel graphic cards is still at early stages. It boots, but it may display graphical glitches**. Other systems and GPUs may behave differently. Linux support is available.

The recompilation targets the game's base version **1.0.0** and the **1.2.1** update.

### Community benchmark reports

- **NVIDIA GeForce 930M (2 GB DDR3 VRAM) / Intel Core i7-6600U / 8 GB DDR4-2133 / Kubuntu 26.04 LTS (AppImage)** ([#152](https://github.com/vfjoo888/SuperWonders/issues/152)):
  - **Settings:** 720p, Bilinear upscaling, **Low VRAM profile enabled** (required to avoid crashing on 2 GB VRAM when loading), Anti-Aliasing disabled, default texture filtering.
  - **Result:** Playable (~30 FPS mostly, with occasional drops; ~2 hours for first-run shader compilation; tested through Intro and World 1).

## Minimum hardware (provisional)

I have not established a formally tested minimum yet. The current Windows build expects:

- **CPU:** a 64-bit x86 processor with AVX2 support.
- **GPU:** a graphics card and driver supporting Vulkan 1.3. The minimum amount of video memory has not been verified.
- **System RAM:** 16 GB as a practical baseline. 32 GB is recommended when building the project, especially with a higher worker count; lowering the worker count can reduce build memory use.

These are preliminary requirements inferred from the build and runtime, not a guarantee that every compatible-looking PC will run the game well. Testing is still limited to the hardware and game area described above.

## Future features

Android is substantially more complicated and may be considered later.

## AI assistance

I used AI tools extensively to help write and revise the code, build scripts, and documentation. I directed the work and ran the builds and gameplay checks described above. AI-assisted code can still have bugs; the limited testing coverage is part of the project's current status.

## Contributor credits

Thanks to [devall96](https://github.com/devall96) for the work shared in pull requests #20–#33. I reviewed and incorporated selected ideas and implementations into my local source, including asynchronous pipeline preparation and cache saving, Vulkan validation fixes, Linux support, graphics pipeline library support, graphics and frame-rate options, launcher and release tooling, and performance/replay diagnostics. The published source is my integrated project state; the pull requests themselves were not merged as a batch. Pull request #25's feedback-loop copy change was not included.

## Getting a local build

Download the Windows GUI Builder ZIP from [GitHub Releases](https://github.com/vfjoo888/SuperWonders/releases), extract it to a writable folder, and run `Start WonderBuilder.cmd`.

In the builder, select your own extracted ExeFS folder (containing `main` and `sdk`) and RomFS folder. Choose an output folder and click **Build game**; when it finishes, start `wonder.exe` from that folder.

The builder ZIP includes its portable Windows build tools, but no game files. You must provide your own legally obtained extracted game data. I don't provide instructions for obtaining game files or firmware. Do not share the generated game output, because it contains material from your own game dump.

To update a build, keep the builder folder and output folder, extract the newer builder package over the old builder files, and build again with the same inputs and output path. The builder can reuse unchanged extraction and compilation caches.

## Project layout

- `recomp/` — AArch64 analysis and C++ code-generation tools.
- `runtime/` — native runtime, platform support, audio, input, and graphics implementation.
- `runtime/src/nvn/` — NVN-to-Vulkan graphics implementation.
- `games/wonder/` — Wonder-specific integration code.
- `tools/` — shader, packaging, and development utilities.
- `docs/` — technical notes, findings, and project history.

## Credits and licensing

Project source is licensed under the MIT License in [LICENSE](LICENSE). Third-party components and artwork are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The project's license covers only its own code; it grants no rights to Nintendo's game or trademarks. *Super Mario Bros. Wonder* and *Nintendo Switch* are trademarks of Nintendo. This is an unofficial fan project and is not affiliated with or endorsed by Nintendo.
