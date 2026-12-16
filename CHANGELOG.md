# Changelog

Every release of LodeStar, newest first. The release script (`System/Engine/Tools/installer/make_release.py`) uses the
section of a version as its release notes. Each release's source code is the git tag `v<version>`; its files are
listed with their SHA-256 in `SHA256SUMS.txt` on the release page (from 0.1.5 on).

## 0.1.6 - 2026-12-16

Controls
- The game's own button prompts (talk, Arc Phone, +, menus) show the input you use: the key you bound (E, Space,
  Tab, left mouse ...) or your controller's own button (Xbox B for the Switch's A, PlayStation circle, L1 ...),
  your own bindings included. They switch the moment you change between keyboard / mouse and controller.
- Change keys, mouse and controller buttons in the game: F1 > Controls, with controller profiles. New buttons work at
  once.
- A new keyboard layout for one hand on W A S D and one on the mouse: talk E, crouch / back C or Left Ctrl,
  item F, dodge Space, ride G, map Tab, L / R = Q / R, d-pad 1 2 3 4, menu Esc. Right mouse aims, left mouse throws.
- W A S D move smoothly, like a stick: diagonals as fast as straight lines.
- Mouse camera: turns by the mouse's own movement (raw input, no top speed, no Windows pointer acceleration), also
  while aiming a throw.
- Rumble on Xbox controllers, with a strength setting.
- PlayStation controllers: gyro aiming (F1 > Controls > Motion aiming) and rumble. Experimental: not tested on a real
  controller yet.
- Generic controllers use their own button order (800+ known pads, from SDL's controller database).
- When your controller stops answering, the next one takes over, and each controller gets its own profile (also set
  in the launcher: Controls > Controller).
- The game menu's button hints name your controller's buttons (Xbox, PlayStation).

New
- Cheats tab in the game menu: fly, no clipping, moon jump, move speed, gravity, no fall damage, invincible, three
  saved spots, get unstuck. Locked until you confirm twice (cheats can get you stuck or break a save).
- Naming in the game opens a Switch-style keyboard (controller or PC keys), with accents, Japanese, Korean and
  Chinese (pinyin).
- Screenshots are real PNG files in Pictures\LodeStar: F12, the controller's Capture button, or the game menu.
- Save editor: move a save forward to any later story point, a World tab (areas, camps, fast travel, space-time
  distortions, ride Pokemon), all 1,212 flags searchable by name; opens in 0.15 s instead of 2 s.
- New Save starts a completely new game and keeps the save you were using in My saves.
- Launcher: a What's new card, and after an update a window with everything that changed.

Speed
- Out in the wild about 3 % faster (126 -> 130 fps measured).

Fixes
- Opening and quickly closing the game menu could send the game a Plus / Minus press.
- A new game that was not saved yet now shows as the save in use.
- The frame-rate counter's font did not load.

## 0.1.5.1 - 2026-12-05

- Mod browser: GameBanana works without any setup (Legends: Arceus is built in). The setting shows the game's page (gamebanana.com/games/15053), and a
  pasted gamebanana.com/games/... link works too. Checked against the live GameBanana API.
- Frame generation: the FPS counter showed the multiplier twice (90 fps at 2x read 360; now 180, "game 90 + gen 2x").

## 0.1.5 - 2026-12-05

Speed
- The game's own memcpy, memmove, memset, memcmp and strlen run as native code (memcpy was the most-called function).
- Finer command-buffer splitting: the graphics card starts on a frame's work sooner. Jubilife: 118 -> 130 fps,
  village at default settings 187 -> 208 fps (RTX 5070).
- ThinLTO on by default, and speed profiles (PGO) for game versions 1.0.0 and 1.1.1. A profile is remade
  automatically when the translated code changes, and updates now deliver new profiles.
- The emulated CPU cores setting recommends "auto" (16 cores: 180 fps, 8 cores: 157).

Fixes
- A rare crash at start ("guest page ... occupied by host memory").
- The build retries a file once when the compiler crashes, before building it unoptimised.

New
- Game version 1.1.1 alongside 1.0.0; Play checks that the game files match the built game.
- New F3 performance counter (off, number, compact, detailed).

Trust
- SECURITY.md: what LodeStar installs, downloads and sends.
- The setup wizard shows where each build tool comes from before installing it.
- Releases come with SHA256SUMS.txt and are never replaced after publishing.
- GitHub checks: tests and CodeQL on every push, Dependabot for the workflows.

## 0.1.4 - 2026-12-04

- Options: Releases tab to roll back to an older release; a rollback across a game change rebuilds the game.
- Import game files: use them where they are, or copy them into LodeStar.
- Build tools: only the C++ compiler and the Windows SDK are installed, with a real progress bar.

## 0.1.3 - 2026-12-04

- Launcher: Build window and a shared PC check.
- README: help and rules; issue forms.

## 0.1.2 - 2026-11-26

- Fixes after the first releases.

## 0.1.1

- Fixes after the first release.

## 0.1.0

- First release: setup wizard, installer, launcher with Uninstall, third-party notices.
