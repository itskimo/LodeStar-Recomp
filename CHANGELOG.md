# Changelog

Every release of LodeStar, newest first. The release script (`System/Engine/Tools/installer/make_release.py`) uses the
section of a version as its release notes. Each release's source code is the git tag `v<version>`; its files are
listed with their SHA-256 in `SHA256SUMS.txt` on the release page (from 0.1.5 on).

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
