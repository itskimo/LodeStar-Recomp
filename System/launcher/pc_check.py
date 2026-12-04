"""What this PC needs to build LodeStar, and how winget installs what is missing.

Shared by the setup wizard (setup_wizard.py) and the launcher's Easy Build (launcher.py).  No tkinter here."""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
from pathlib import Path

NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

WINGET = {
    "msvc": ["Microsoft.VisualStudio.BuildTools", "--override",
             "--quiet --wait --norestart --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 "
             "--add Microsoft.VisualStudio.Component.Windows11SDK.26100"],   # the compiler and the Windows SDK only
    "llvm": ["LLVM.LLVM"],
    "dotnet": ["Microsoft.DotNet.Runtime.10"],
    "vulkan": ["KhronosGroup.VulkanSDK"],
}


def has_avx2() -> bool:
    try:
        return bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))   # PF_AVX2_INSTRUCTIONS_AVAILABLE
    except (AttributeError, OSError):
        return True


def check_pc(system_dir: Path) -> list[dict]:
    """[{key, name, ok, detail, fix}] - fix: a winget key, or "" when nothing can be installed for it.
    Takes a few seconds (it asks dotnet): call it off the UI thread."""
    rows = []
    rows.append({"key": "cpu", "name": "Processor with AVX2", "ok": has_avx2(),
                 "detail": "Intel Haswell / AMD Ryzen or newer", "fix": ""})
    vk = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "vulkan-1.dll"
    rows.append({"key": "gpu", "name": "Graphics driver with Vulkan", "ok": vk.is_file(),
                 "detail": "update your graphics driver if this is missing", "fix": ""})
    msvc = False
    try:
        src = str(system_dir / "Engine" / "Source")
        if src not in sys.path:
            sys.path.insert(0, src)
        from swrecomp.pipeline import build as b
        msvc = b.find_toolchain().name == "msvc"
    except Exception:
        msvc = False
    # Microsoft's C++ compiler (packaged as "Visual Studio Build Tools"): command-line tools only, no Visual Studio app
    rows.append({"key": "msvc", "name": "C++ compiler (Microsoft)", "ok": msvc,
                 "detail": "builds the game in the background - no app or editor, a one-time download",
                 "fix": "msvc"})
    llvm = Path(r"C:\Program Files\LLVM\bin\clang-cl.exe").is_file()
    rows.append({"key": "llvm", "name": "LLVM / clang", "ok": llvm, "detail": "makes the game fast", "fix": "llvm"})
    dotnet = False
    try:
        r = subprocess.run(["dotnet", "--list-runtimes"], capture_output=True, text=True, timeout=30,
                           creationflags=NO_WINDOW)
        dotnet = "Microsoft.NETCore.App 10." in r.stdout
    except (OSError, subprocess.SubprocessError):
        dotnet = False
    rows.append({"key": "dotnet", "name": ".NET 10 runtime", "ok": dotnet, "detail": "the shader translator",
                 "fix": "dotnet"})
    vks = os.environ.get("VULKAN_SDK") or ""
    sdk = bool(vks and Path(vks).is_dir()) or any(Path(r"C:\VulkanSDK").glob("*/Lib/vulkan-1.lib"))
    rows.append({"key": "vulkan", "name": "Vulkan SDK", "ok": sdk, "detail": "graphics headers for the build",
                 "fix": "vulkan"})
    return rows


def winget_cmd(key: str) -> list[str]:
    pkg = WINGET[key]
    return ["winget", "install", "-e", "--id", pkg[0], *pkg[1:], "--accept-source-agreements",
            "--accept-package-agreements", "--silent", "--disable-interactivity"]


def refresh_path() -> None:
    """Reload PATH (and VULKAN_SDK) from the registry, so tools winget just installed are found without
    restarting the launcher."""
    try:
        import winreg
    except ImportError:
        return
    parts: list[str] = []
    found: dict[str, str] = {}
    for hive, sub in ((winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Session Manager\Environment"),
                      (winreg.HKEY_CURRENT_USER, "Environment")):
        try:
            with winreg.OpenKey(hive, sub) as k:
                for name in ("Path", "VULKAN_SDK"):
                    try:
                        val = os.path.expandvars(str(winreg.QueryValueEx(k, name)[0]))
                    except OSError:
                        continue
                    if name == "Path":
                        parts += [p for p in val.split(";") if p]
                    else:
                        found[name] = val
        except OSError:
            continue
    if parts:
        old = [p for p in os.environ.get("PATH", "").split(";") if p]
        os.environ["PATH"] = ";".join(dict.fromkeys(parts + old))
    os.environ.update(found)
