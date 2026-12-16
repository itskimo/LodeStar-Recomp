<p align="center">
  <img src="System/launcher/assets/launcher.png" width="120" alt="LodeStar">
</p>

<h1 align="center">LodeStar</h1>

<p align="center">
  Pokémon Legends: Arceus (versions 1.0.0 and 1.1.1) as a native Windows program, built from your own game dump.
</p>

---

> **No game files are included, and none can be downloaded here.**
> LodeStar only works with a copy of the game you own, dumped from your own Nintendo Switch.
> This project is not affiliated with, endorsed or sponsored by Nintendo, Game Freak, Creatures or The Pokémon Company.
> All trademarks belong to their owners. Do not open issues asking for game files or keys.

## Screenshots

<p align="center">
  <img src="docs/images/jubilife.jpg" width="100%" alt="Jubilife Village running natively at 159 fps">
  <br><sub>Jubilife Village, native Windows build: 2x render scale, maximum draw distance, 159 fps (counter top left, RTX 5070)</sub>
</p>

<table>
  <tr>
    <td width="50%"><img src="docs/images/fieldlands.jpg" alt="Obsidian Fieldlands base camp"></td>
    <td width="50%"><img src="docs/images/ingame-menu.jpg" alt="In-game options menu"></td>
  </tr>
  <tr>
    <td align="center"><sub>Obsidian Fieldlands, out in the wild</sub></td>
    <td align="center"><sub>In-game menu (F1): display, world, sound, controls, cheats</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/images/launcher.png" alt="LodeStar launcher"></td>
    <td width="50%"><img src="docs/images/controller.png" alt="Controller settings"></td>
  </tr>
  <tr>
    <td align="center"><sub>The launcher: import your dump, Build, Play</sub></td>
    <td align="center"><sub>Any controller: Xbox, PlayStation, Switch Pro, 8BitDo and others</sub></td>
  </tr>
</table>

<details>
<summary>More: launcher options</summary>
<p align="center"><img src="docs/images/options.png" alt="Launcher options" width="480"></p>
</details>

## Getting started

**Download → import your dump → Build → Play.** The installer and the launcher set up everything else for you.

New here? The illustrated walkthrough is in **[docs/TUTORIAL.md](docs/TUTORIAL.md)**.

1. **Install LodeStar**: run `LodeStar-Setup-x.y.z.exe` from [Releases](../../releases).
2. **Dump your game** from your own Switch, as an already-extracted **ExeFS** and **RomFS** (for example with
   nxdumptool: "Dump ExeFS" and "Dump RomFS" of the base game).
3. **Start LodeStar**, click **Import game files** and pick the folder with your `exefs` and `romfs`.
   The launcher checks the files and the game version.
4. Click **Build** once. Any build tools that are missing are downloaded and installed first, then the game is
   translated and compiled on your PC (10-30 minutes depending on the CPU). Then click **Play**.

### Supported game versions

| Version | Status |
|---|---|
| 1.0.0 (base game) | ✅ Supported |
| 1.1.1 (latest update) | ✅ Supported (since LodeStar 0.1.5) |

The launcher recognises the version of your dump and builds the game for it. Each version comes with its own
speed profile, so the build is fully optimised without any extra step.

### Requirements

- Windows 10/11 x64, a graphics card with Vulkan 1.3, a CPU with AVX2 (Intel Haswell / AMD Ryzen or newer).
- About 20 GB free disk space (your dump + the build).
- An internet connection for the first build, if build tools have to be downloaded.

<details>
<summary><b>Build tools</b> (installed automatically: you only need these yourself if you compile by hand)</summary>

The one-time build needs a few free developer tools. **When you use the installer and the launcher you don't need to
do anything:** the installer adds Python, and the launcher installs the rest before the first build (Windows
may ask for permission).

| Tool | Used for |
|---|---|
| Microsoft C++ compiler + Windows SDK (Build Tools only, not the Visual Studio app) | building the game |
| LLVM / clang | compiling the translated game (fast code) |
| .NET 10 runtime | the shader translator |
| Vulkan SDK | graphics headers for the build |
| Python 3 | the recompiler and build scripts |

If you clone the repository and want to build by hand instead, install these yourself and follow
[docs/DEVELOPING.md](docs/DEVELOPING.md).

</details>

## Folders

    LodeStar.exe     start here (the launcher)
    Game/            your own game dump: exefs/ and romfs/
    Mods/            your mods
    Settings/        launcher, controls and in-game settings (stay on your PC)
    System/          everything the launcher needs - recompiler, runtime, tools; the game you build ends up here

## Controls

Default keyboard (one hand on W A S D, the other on the mouse): move = W A S D, camera = mouse, throw = left mouse,
aim / focus = right mouse, talk = E, dodge = Space, crouch / back = C or Left Ctrl, item / Pokémon = F, ride = G,
map = Tab, L / R = Q / R, d-pad = 1 2 3 4 (1 menu, 2 Pokédex), Esc = menu. Everything can be rebound in the launcher
or in the game (F1 → Controls), and new keys work at once.

- **Button prompts follow your input:** the game's own prompts (talk, Arc Phone, menus) show the key you bound, or
  your controller's own button (Xbox B, PlayStation ○ ...), and switch the moment you change between keyboard and
  controller.
- **Controllers:** Xbox, PlayStation, Switch Pro and 800+ generic pads with their own button order. Rumble on Xbox
  controllers; gyro aiming and rumble on PlayStation controllers (experimental: not tested on a real one yet).
  If your controller drops out, the next one takes over, each with its own profile.
- **Mouse camera:** turns by the mouse's own movement (raw input, no top speed), also while aiming a throw.

| Key | In the game window |
|---|---|
| F1, or Minus + Plus together | settings menu (Display, World, Sound, Controls, Game, Cheats, Debug) |
| F2 | mouse camera on / off |
| F3 or F10 | performance counter: off → frame rate → compact → detailed |
| F4 | mods menu |
| F9 | record an input route (for benchmarks) |
| F11 | fullscreen |
| F12, or the controller's Capture button | screenshot (PNG in Pictures\LodeStar) |

## How it works

The game's code (main, sdk, subsdk0, subsdk1) is translated function by function into C, about 225,000 functions
in 3,340 files, then compiled with clang (with profile-guided optimisation) into one Windows program. A C runtime
stands in for the Switch's operating system (memory, threads, kernel calls, services, input, saves, audio), and the
game's NVN graphics calls are translated to Vulkan, its shaders with the Ryujinx shader compiler.

Details, build switches and tools: [docs/DEVELOPING.md](docs/DEVELOPING.md).

## Performance

- Leave **Options → Emulated CPU cores** on **auto** (all of your CPU's threads). Fewer cores are slower: on a
  16-thread CPU, 8 cores gave 157 fps and auto 180 in the same scene.
- **CPU mode: multi** (the default) runs the game's threads in parallel. *single* is only a fallback.
- Measured on an RTX 5070 at a 240 fps limit, with 2x render scale and maximum draw distance: about 180 fps in the
  village, 200+ in the wild, 130 in the busiest spot of Jubilife.

## Security and trust

- What the installer and the launcher install, download and send (no telemetry, no administrator rights for LodeStar
  itself): **[SECURITY.md](SECURITY.md)**. Security problems can be reported privately there.
- Every change per release: **[CHANGELOG.md](CHANGELOG.md)**. Releases come with `SHA256SUMS.txt` and are never
  replaced once published. The source code of a release is its git tag.
- Every push runs the tests, GitHub's CodeQL code scanning and a check that no game file is ever in the repository.

## Help, bugs and ideas

- **Bugs:** open an [issue](../../issues/new/choose) (the form asks for what is needed).
- **Questions, setup help, screenshots, benchmarks:** [Discussions](../../discussions).

## Rules

- LodeStar is free and always will be: no donations, no paid builds, no ads.
- It contains no game code, game data or keys, and it never decrypts anything: you give it a dump you made yourself,
  and the game is built on your own PC. Nothing built from the game is ever shared from here.
- Requests or links for game files, dumps or keys are removed, and the people who post them are blocked.
- Rights holders: if you have a concern about this project, open an issue or contact the owner through GitHub, and it
  will be answered promptly.

## License

LodeStar is MIT licensed (`LICENSE`). It uses code from other open-source projects; their credits and licenses
are in [docs/THIRD_PARTY_NOTICES.md](docs/THIRD_PARTY_NOTICES.md).
