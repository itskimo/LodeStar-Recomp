# Security and transparency

What LodeStar installs, downloads, runs and sends, and how to report a security problem.

## Reporting a security problem

Please don't open a public issue. Use **Security > Report a vulnerability** on the
[GitHub repository](https://github.com/itskimo/LodeStar-Recomp/security/advisories/new). That's a private report
only the maintainer sees. You'll get an answer there, and the fix is released before the details are made public.

## What the installer does

- `LodeStar-Setup-<version>.exe` (Inno Setup) copies the launcher into **one folder in your user profile**
  (`%LOCALAPPDATA%\Programs\LodeStar`). It needs **no administrator rights** (`PrivilegesRequired=lowest`). Outside
  that folder it only writes its Start menu entry, its uninstall entry and, if you tick it, a desktop shortcut.
- It contains no game files and nothing from the game. LodeStar builds the game on your PC from your own dump.
- To uninstall, use **Apps > Installed apps > LodeStar**, or the launcher's Uninstall button. The portable zip is
  removed by deleting its folder.

## Build tools it can install (only when you click "Install missing")

The setup wizard and Easy Build list every missing tool, **why it's needed and where it comes from**, before
installing anything. Tools are installed with **winget**, Windows' own package manager. winget downloads the
publisher's own installer and checks it against the SHA-256 recorded in Microsoft's winget catalogue. LodeStar never
downloads programs from any other file host.

| Tool | Why | Source (winget id) |
|---|---|---|
| C++ compiler (Visual Studio Build Tools: the compiler and the Windows SDK only) | builds the game | Microsoft (`Microsoft.VisualStudio.BuildTools`) |
| LLVM / clang | compiles the game's code fast | the LLVM project (`LLVM.LLVM`) |
| .NET 10 runtime | runs the shader translator | Microsoft (`Microsoft.DotNet.Runtime.10`) |
| Vulkan SDK | graphics headers for the build | LunarG for Khronos (`KhronosGroup.VulkanSDK`) |

These installers are system-wide, so **Windows asks for administrator permission (UAC) for them**. That's the only
time anything related to LodeStar asks for it. The launcher, the build and the game run as your normal user.

## What goes over the network

LodeStar has **no telemetry, no analytics and no crash uploads**. It only connects in these cases:

| When | To | What is sent |
|---|---|---|
| Update check (at launcher start; Options can turn it off) | `api.github.com` (this repository's releases) | an ordinary HTTPS request, no personal data |
| You install an update | `github.com` release download | the download is checked against the SHA-256 in the release's `update.json` before anything is replaced |
| You use the mod browser | `gamebanana.com`, `api.nexusmods.com`, `api.github.com`, `raw.githubusercontent.com` | searches and downloads you start. A Nexus API key, if you enter one, is sent only to Nexus and stored in `Settings/modbrowser.json` on your PC |
| Build tools (above) | winget sources | only when you click Install |
| Discord status (off by default) | the Discord app on your PC, over a local pipe | the game's name and your play status. Nothing goes to the internet from LodeStar |

The game itself connects only when you open its in-game mod browser (the same sites as above). The Switch's online services are replaced by local stubs.

## Your data

Your saves, settings, mods and game files stay in the LodeStar folder (`System/build_work/out/save`, `Settings/`,
`Mods/`, `Game/`). Updates never overwrite them.

## Verifying a download

From release 0.1.5 on, every release has a `SHA256SUMS.txt` with the SHA-256 of each file:

```
certutil -hashfile LodeStar-Setup-<version>.exe SHA256
```

Compare the result with the line in `SHA256SUMS.txt`. A published release is **never replaced or changed**. A fix
always comes as a new version. The source code of a release is the git tag `v<version>`, and `CHANGELOG.md` lists
what changed. Build instructions: [docs/DEVELOPING.md](docs/DEVELOPING.md).

The Windows executables aren't code-signed yet, so Windows SmartScreen may warn about them. The checksums above are
how to check that a file is the one that was published.

## Automated checks

Every push runs the tests and GitHub's CodeQL code scanning (`.github/workflows/`). Dependabot keeps the workflows'
actions up to date. GitHub secret scanning watches the repository for accidentally committed keys.
