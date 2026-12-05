"""What this PC needs to build LodeStar, and how winget installs what is missing.

Shared by the setup wizard (setup_wizard.py) and the launcher's Easy Build (launcher.py).  No tkinter here."""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
import time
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
# Where each tool comes from, shown before anything is installed (setup wizard, Easy Build) and in SECURITY.md.
# winget downloads the publisher's own installer and checks it against the SHA-256 in Microsoft's winget catalogue.
SOURCE = {
    "msvc": "Microsoft (winget Microsoft.VisualStudio.BuildTools, from Microsoft's download servers)",
    "llvm": "the LLVM project (winget LLVM.LLVM, from github.com/llvm/llvm-project releases)",
    "dotnet": "Microsoft (winget Microsoft.DotNet.Runtime.10, from dotnet.microsoft.com)",
    "vulkan": "LunarG for Khronos (winget KhronosGroup.VulkanSDK, from sdk.lunarg.com)",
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


class VsInstallProgress:
    """How far Microsoft's C++ compiler install is (winget runs it silently, so it prints nothing): read from the
    Visual Studio installer's own log, %TEMP%\\dd_setup_<time>.log.  Its plan lists every package with
    "PlannedAction: Install"; each one is then downloaded ("END: Downloading package") and installed
    ("END: Installing").  The bar is half download, half install; the MB come from the download folder."""

    CACHE = Path(os.environ.get("ProgramData", r"C:\ProgramData")) / "Microsoft" / "VisualStudio" / "Packages"

    def __init__(self, started: float, temp: Path | None = None, cache: Path | None = None):
        self.started = started
        self.temp = Path(temp or os.environ.get("TEMP") or ".")
        self.cache = Path(cache) if cache else self.CACHE
        self.log: Path | None = None
        self.pos = 0
        self.total = 0
        self._dl: set[str] = set()                      # package ids (a package can be logged twice)
        self._inst: set[str] = set()
        # the Windows SDK is one of those packages, but its own installer (winsdksetup, %TEMP%\windowssdk) runs for
        # minutes with dozens of parts: "i201: Planned package: ... execute: Install" and "i319: Applied execute"
        self.has_sdk = self.sdk_started = False
        self.sdk_log: Path | None = None
        self.sdk_pos = 0
        self.sdk_total = self.sdk_done = 0
        self.mb0: float | None = None
        self.mb = 0.0
        self._mb_at = 0.0

    def _newest(self, folder: Path, pattern: str, ok) -> Path | None:
        try:
            logs = [p for p in folder.glob(pattern) if ok(p) and p.stat().st_mtime >= self.started - 5]
        except OSError:
            return None
        return max(logs, key=lambda p: p.stat().st_mtime, default=None)

    def _find_log(self) -> Path | None:
        return self._newest(self.temp, "dd_setup_*.log", lambda p: p.stem[9:].isdigit())

    def _find_sdk_log(self) -> Path | None:
        return self._newest(self.temp / "windowssdk", "dd_setup_*winsdksetup_*.log", lambda p: "_package_" not in p.name)

    @staticmethod
    def _read_new(path: Path, pos: int) -> tuple[list[str], int]:
        """The complete lines a log gained after pos (a half-written last line waits for the next call)."""
        try:
            with open(path, "rb") as f:
                f.seek(pos)
                data = f.read()
        except OSError:
            return [], pos
        end = data.rfind(b"\n") + 1
        return data[:end].decode("utf-8", "replace").splitlines(), pos + end

    def _cache_mb(self) -> float:
        total = 0
        for dirpath, _dirs, files in os.walk(self.cache):
            for f in files:
                try:
                    total += os.path.getsize(os.path.join(dirpath, f))
                except OSError:
                    pass
        return total / 2**20

    def poll(self, now: float | None = None) -> None:
        """Read what the log gained since the last call (cheap: only the new part)."""
        now = time.time() if now is None else now
        if now - self._mb_at > 2:                       # the download folder, every 2 s
            self._mb_at = now
            mb = self._cache_mb()
            if self.mb0 is None:
                self.mb0 = mb                           # what an earlier install left there does not count
            self.mb = max(0.0, mb - self.mb0)
        if self.log is None:
            self.log = self._find_log()
            if self.log is None:
                return
        lines, self.pos = self._read_new(self.log, self.pos)
        for line in lines:
            if "END: Downloading package \"" in line:
                self._dl.add(line.split("END: Downloading package \"", 1)[1].split('"', 1)[0])
            elif "END: Installing \"" in line:
                self._inst.add(line.split("END: Installing \"", 1)[1].split('"', 1)[0])
            elif "PlannedAction: Install." in line and "] Package: " in line:
                self.total += 1
                if "SDK_10." in line:                   # Win11SDK_10.0.x / Win10SDK_10.0.x
                    self.has_sdk = True
            elif "Started: Installing Win1" in line and "SDK" in line:
                self.sdk_started = True
        if self.sdk_started:
            if self.sdk_log is None:
                self.sdk_log = self._find_sdk_log()
            if self.sdk_log is not None:
                lines, self.sdk_pos = self._read_new(self.sdk_log, self.sdk_pos)
                for line in lines:
                    if "i201: Planned package:" in line and "execute: Install" in line:
                        self.sdk_total += 1
                    elif "i319: Applied execute package:" in line:
                        self.sdk_done += 1

    @property
    def downloaded(self) -> int:
        return min(len(self._dl), self.total)

    @property
    def installed(self) -> int:
        return min(len(self._inst), self.total)

    @property
    def fraction(self) -> float:
        """Download 45 %, installing 15 %, the Windows SDK 40 % (without the SDK: half download, half install)."""
        if not self.total:
            return 0.0
        d = self.downloaded / self.total
        i = self.installed / self.total
        if not self.has_sdk:
            return (d + i) / 2
        s = 1.0 if self.installed >= self.total else (min(self.sdk_done, self.sdk_total) / self.sdk_total
                                                      if self.sdk_total else 0.0)
        return min(1.0, 0.45 * d + 0.15 * i + 0.40 * s)

    def describe(self) -> str:
        if self.log is None or not self.total:
            return "Getting Microsoft's installer ready..."
        mb = f"{self.mb:,.0f} MB" if self.mb < 1024 else f"{self.mb / 1024:.1f} GB"
        if self.downloaded < self.total:                # downloading and installing overlap
            return (f"Downloading the compiler: {self.downloaded} of {self.total} parts ({mb})"
                    + (f", {self.installed} installed" if self.installed else ""))
        if self.sdk_started and self.installed < self.total:
            if self.sdk_total:
                return f"Installing the Windows SDK: {self.sdk_done} of {self.sdk_total} parts"
            return "Installing the Windows SDK..."
        if self.installed < self.total:
            return f"Installing the compiler: {self.installed} of {self.total} parts ({mb} downloaded)"
        return "Finishing..."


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
