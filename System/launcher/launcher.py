#!/usr/bin/env python3
"""LodeStar launcher.

One window that walks through the pipeline in order and says what to do next:

    1. Game files   Game/exefs (+ romfs) present?
    2. Recompile    ARM64 -> C           (System/build_work/gen, ~10 min)
    3. Build        C -> LodeStar Game.exe (System/build_work/out, incremental)
    4. Play         run the game         (sw_app.exe --real-start)

Every task streams into the log panel and is also saved under
build_work/out/logs/, so a run can be read back after the window is closed.
When the game stops, the reason is pulled out of the output and shown in
plain words, together with the NVN (graphics) summary.  While it runs, the
"Boot progress" chips light up stage by stage (OS init, services, SDK init,
constructors, nnMain, graphics, first frame).  "Update & Play" chains
recompile (only if the translator changed) -> build -> play.
"""
from __future__ import annotations

import json
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
import tkinter as tk
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

sys.path.insert(0, str(Path(__file__).resolve().parent))
import save_tools  # noqa: E402
import controls  # noqa: E402
import controls_ui  # noqa: E402
import mods_cfg  # noqa: E402
import pc_advice  # noqa: E402
import pc_check  # noqa: E402
import build_window  # noqa: E402
import updater  # noqa: E402
import mods_ui  # noqa: E402
import news  # noqa: E402
import shader_prep  # noqa: E402
import ui_kit as ui  # noqa: E402


# ---------------------------------------------------------------------------
# Paths and config (kept compatible with Config/config.json used by swrecomp)
# ---------------------------------------------------------------------------

def _project_root() -> Path:
    """Return the project root: the folder with LodeStar.exe, Game/, Mods/, Settings/ and System/ (this file is
    System/launcher/launcher.py, 2026-11-25 layout)."""
    return Path(__file__).resolve().parents[2]


SYSTEM_DIR = "System"            # everything technical: Engine/, launcher/, build_work/, Build/, tests/
LEGACY_GAME_EXE = "Pokemon" + " Arceus.exe"  # the name builds before 0.1.2 had
GAME_EXE = "LodeStar Game.exe"  # the game (build_work/build.py writes it; its own icon, not the launcher's)


CONFIG_FILE = "Settings/config.json"
SETTINGS_FILE = "Settings/launcher.json"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)   # child processes never open a console window
MODULES = ("main", "sdk", "subsdk0", "subsdk1")


def _load_config() -> dict:
    path = _project_root() / CONFIG_FILE
    if path.is_file():
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            pass
    return {}


def _save_config(cfg: dict) -> None:
    path = _project_root() / CONFIG_FILE
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(cfg, indent=2), encoding="utf-8")


def _resolve_exefs() -> Path:
    cfg = _load_config()
    return (_project_root() / cfg.get("exefs_dir", "Game/exefs")).resolve()


def _resolve_romfs() -> Path | None:
    cfg = _load_config()
    if "romfs_dir" in cfg:
        return (_project_root() / cfg["romfs_dir"]).resolve()
    default = _project_root() / "Game/romfs"
    return default.resolve() if default.is_dir() else None


ROMFS_MARKERS = ("field", "pokemon", "archive")   # folders of bin/ (a dump with only the bin/ contents)


def romfs_check(romfs: Path | None, root: Path) -> tuple[bool, str, Path | None]:
    """Which RomFS dump this is and whether the game can start from it (same rules as sw_romfs.c).
    Accepted: the romfs folder (bin/ + system_resource/), the folder above it (<dir>/romfs), or a dump with only
    the contents of bin/ (some emulator dumps). system_resource/ (74 shader files) is required: the game crashes
    without it. Returns (ok, text, where the missing system_resource/ should go or None)."""
    if not romfs or not romfs.is_dir():
        return False, "missing - use 'Import game files' (Game files card)", None
    if not (romfs / "bin").is_dir() and (romfs / "romfs").is_dir():
        romfs = romfs / "romfs"
    if (romfs / "bin").is_dir():
        if (romfs / "system_resource").is_dir():
            return True, "complete", None
        return False, "system_resource/ (74 shader files) missing", romfs / "system_resource"
    if any((romfs / d).is_dir() for d in ROMFS_MARKERS):
        for p in (romfs / "system_resource", romfs.parent / "system_resource",
                  root / "roms_full" / "romfs" / "system_resource"):
            if p.is_dir():
                return True, f"bin/ contents only; shaders from {p}", None
        return False, ("bin/ contents only, system_resource/ (74 shader files) missing - dump the full RomFS "
                       "again (it holds romfs/system_resource)"), romfs.parent / "system_resource"
    return False, "not a RomFS dump (no bin/, field/, pokemon/ ...)", None


def find_dump(folder: Path) -> dict:
    """exefs/ and romfs/ in an extracted dump (any capitalisation, up to two folders down - nxdumptool and emulators
    nest them differently): {"exefs": Path | None, "romfs": Path | None, "why": text}."""
    out = {"exefs": None, "romfs": None, "why": ""}
    cands = [folder] + [d for d in folder.iterdir() if d.is_dir()] if folder.is_dir() else []
    cands += [e for d in cands[1:] for e in d.iterdir() if e.is_dir()]
    for d in cands:
        n = d.name.lower()
        if out["exefs"] is None and (n == "exefs" or (d / "main.npdm").is_file()) and (d / "main").is_file():
            out["exefs"] = d
        if out["romfs"] is None and n == "romfs" and d.is_dir():
            out["romfs"] = d
    if not out["exefs"]:
        out["why"] = "No ExeFS found (a folder with the files main and main.npdm)."
    elif not out["romfs"]:
        out["why"] = "No RomFS found (a folder named romfs)."
    return out


def exefs_version(exefs: Path) -> str:
    """The game version of a dump's main (its build id), or 'unknown (<build id>)'."""
    known = {"7FCAD279539DE183": "1.0.0", "AEE8F150DDA1B5A8": "1.1.1"}
    try:
        with open(exefs / "main", "rb") as f:
            head = f.read(0x60)
        bid = head[0x40:0x48].hex().upper() if head[:4] == b"NSO0" else ""
    except OSError:
        bid = ""
    return known.get(bid, f"unknown ({bid or 'not an NSO'})")


# ---- importing a dump: use it where it is, or copy it into Game/ (launcher and setup wizard) -------------------------
def use_dump_in_place(found: dict) -> None:
    """Point the config at the dump's own exefs/ and romfs/ (absolute paths): nothing is copied."""
    cfg = _load_config()
    cfg["exefs_dir"], cfg["romfs_dir"] = found["exefs"].resolve().as_posix(), found["romfs"].resolve().as_posix()
    _save_config(cfg)


def copy_dump(found: dict, root: Path, log=None) -> None:
    """Copy the dump's exefs/ and romfs/ into Game/ (~6 GB more on the disk) and point the config there.  An older
    dump in Game/ is moved to Game/_old_<time>, never deleted.  log(text) gets the progress.  Raises OSError."""
    game = Path(root) / "Game"
    stamp = time.strftime("%Y%m%d_%H%M%S")
    game.mkdir(exist_ok=True)
    for name in ("exefs", "romfs"):
        dst, srcp = game / name, found[name]
        if dst.exists() and dst.resolve() == srcp.resolve():
            continue
        if dst.exists():
            old = game / f"_old_{stamp}"
            old.mkdir(exist_ok=True)
            shutil.move(str(dst), str(old / name))
            log and log(f"[import] old {name} moved to {old}")
        log and log(f"[import] copying {name}... (the RomFS is ~6 GB)")
        shutil.copytree(srcp, dst)
    cfg = _load_config()
    cfg["exefs_dir"], cfg["romfs_dir"] = "Game/exefs", "Game/romfs"
    _save_config(cfg)


def game_copies(root: Path, keep: dict | None = None) -> list[Path]:
    """The copies of game files LodeStar made in Game/ (exefs, romfs, _old_*), except a folder of keep (the dump
    in use) or one that holds it."""
    game = Path(root) / "Game"
    if not game.is_dir():
        return []
    keep_paths = [p.resolve() for p in (keep or {}).values() if isinstance(p, Path)]
    out = []
    for p in sorted(game.iterdir()):
        if not p.is_dir() or not (p.name in ("exefs", "romfs") or p.name.startswith("_old_")):
            continue
        r = p.resolve()
        if any(k == r or r in k.parents for k in keep_paths):
            continue
        out.append(p)
    return out


def folder_size(path: Path) -> int:
    total = 0
    for dirpath, _dirs, files in os.walk(path):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(dirpath, f))
            except OSError:
                pass
    return total


def ask_import_mode(parent) -> str | None:
    """The two ways to add a dump: "place" (use it where it is, the default *) or "copy" (into Game/).  None:
    cancelled."""
    T = ui.T
    win = tk.Toplevel(parent)
    win.title("Import game files")
    win.configure(bg=T["canvas"])
    win.transient(parent)
    win.resizable(False, False)
    body = tk.Frame(win, bg=T["canvas"], padx=22, pady=18)
    body.pack(fill="both", expand=True)
    tk.Label(body, text="How should LodeStar use your game files?", bg=T["canvas"], fg=T["ink"],
             font=ui.F(13, 600)).pack(anchor="w")
    choice = tk.StringVar(value="place")
    for value, title, text in (
            ("place", "Use them where they are  *",
             "Nothing is copied: no extra space on the disk. Keep the folder where it is - if you move or delete "
             "it, import it again."),
            ("copy", "Copy them into LodeStar",
             "About 6 GB more on the disk (the files are then there twice). The game keeps working if you move or "
             "delete your folder.")):
        tk.Radiobutton(body, text=title, variable=choice, value=value, bg=T["canvas"], fg=T["ink"],
                       selectcolor=T["canvas"], activebackground=T["canvas"], activeforeground=T["ink"],
                       font=ui.F(11, 600)).pack(anchor="w", pady=(14, 0))
        tk.Label(body, text=text, bg=T["canvas"], fg=T["inkMuted80"], font=ui.F(10), wraplength=400,
                 justify="left").pack(anchor="w", padx=(26, 0))
    tk.Label(body, text="* recommended", bg=T["canvas"], fg=T["inkMuted48"], font=ui.F(9)).pack(anchor="w",
                                                                                               pady=(14, 0))
    result = []
    foot = tk.Frame(body, bg=T["canvas"])
    foot.pack(fill="x", pady=(16, 0))
    ui.PillButton(foot, "Continue", lambda: (result.append(choice.get()), win.destroy()),
                  kind="primary").pack(side="right")
    ui.PillButton(foot, "Cancel", win.destroy).pack(side="right", padx=(0, 8))
    win.bind("<Return>", lambda _e: (result.append(choice.get()), win.destroy()))
    win.bind("<Escape>", lambda _e: win.destroy())
    win.update_idletasks()
    x = parent.winfo_rootx() + (parent.winfo_width() - win.winfo_reqwidth()) // 2
    y = parent.winfo_rooty() + (parent.winfo_height() - win.winfo_reqheight()) // 3
    win.geometry(f"+{max(0, x)}+{max(0, y)}")
    win.grab_set()
    win.wait_window()
    return result[0] if result else None


def offer_delete_copies(parent, root: Path, found: dict) -> None:
    """After choosing "use them where they are": LodeStar's own earlier copies in Game/ are no longer used -
    offer to delete them (the dump in use is never among them)."""
    copies = game_copies(root, found)
    if not copies:
        return
    size = sum(folder_size(p) for p in copies) / 2**30
    names = "\n".join(f"  Game\\{p.name}" for p in copies)
    if messagebox.askyesno("Import game files", "LodeStar still has its own copy of game files that is no longer "
                           f"used ({size:.1f} GB):\n\n{names}\n\nDelete it? Your folder\n  {found['romfs'].parent}\n"
                           "is kept.", parent=parent):
        for p in copies:
            shutil.rmtree(p, ignore_errors=True)


def game_files_check(root: Path) -> tuple[bool, str]:
    """ExeFS (all modules) and RomFS usable?  The Mods tab needs both, as Play does."""
    exefs = _resolve_exefs()
    missing = [m for m in MODULES if not (exefs / m).is_file()]
    problems = []
    if not exefs.is_dir() or missing:
        problems.append(f"ExeFS ({exefs}): " + ("folder missing" if not exefs.is_dir()
                                                   else "missing " + ", ".join(missing)))
    ok, text, _dest = romfs_check(_resolve_romfs(), root)
    if not ok:
        problems.append("RomFS: " + text)
    return (not problems, "\n".join(problems) or "ExeFS and RomFS complete")


def _resolve_work_dir() -> Path:
    cfg = _load_config()
    return (_project_root() / cfg.get("work_dir", "System/Build/Cache")).resolve()


CPU_CORE_CHOICES = ("auto", "3", "4", "6", "8", "12", "16")


FPS_CHOICES = ("30", "60", "90", "120", "240")

# Render resolution = the game's own output size: the Switch's handheld mode draws the picture at 1280x720, docked
# (TV) mode at 1920x1080.  The runtime reports the mode the game asks for (sw_ipc.c SW_OPERATION_MODE /
# SW_DISPLAY_RES); above 1080p the game keeps 1920x1080 (tested 2026-11-12).
RENDER_RES_CHOICES = ("1920x1080 (docked)", "1280x720 (handheld)")


# Render distance (built into the runtime, sw_romfs.c): how far away Pokemon, people and trees are drawn - the game's
# own field config values times the level's factor.  The in-game menu changes it too.
DRAW_DISTANCE_CHOICES = ("Original", "High (2x)", "Very high (3x)", "Ultra (5x)", "Max (10x)")


FRAMEGEN_CHOICES = ("Off",) + tuple(f"{n}x" for n in range(2, 11))


def framegen_env(choice) -> dict:
    """Environment for the frame generation setting (SW_FRAMEGEN 1 = off .. 10)."""
    v = str(choice or "")
    n = FRAMEGEN_CHOICES.index(v) + 1 if v in FRAMEGEN_CHOICES else 1
    return {"SW_FRAMEGEN": str(n)}


def draw_distance_env(choice) -> dict:
    """Environment for the render distance setting (SW_DRAW_DISTANCE level 0..4)."""
    v = str(choice or "")
    level = DRAW_DISTANCE_CHOICES.index(v) if v in DRAW_DISTANCE_CHOICES else 0
    return {"SW_DRAW_DISTANCE": str(level)}


SHADOW_CHOICES = ("Original", "2x", "3x", "4x")
PERF_OVERLAY_CHOICES = ("Off", "FPS", "Compact", "Detailed")   # F3 in the game cycles through them
ANISO_CHOICES = ("Original", "2x", "4x", "8x", "16x")
VSYNC_CHOICES = ("On", "Fast", "Off")
RES_SCALE_CHOICES = ("Original", "2x", "3x", "4x")
UPSCALE_CHOICES = ("Bilinear", "FSR 1")
SHARP_CHOICES = tuple(str(10 * i) for i in range(11))
COLORS_CHOICES = ("Original", "Vivid", "Rich")
# Presets (the in-game menu's Display > Preset): resolution scale, shadows, tree / detail / simulation distance, filtering.
# The higher ones load the graphics card and keep Simulation distance (processor work) low.
PRESETS = {
    "Performance": ("Original", 1, 0, 0, 0, "16x"),
    "Balanced": ("Original", 2, 2, 2, 1, "16x"),
    "Quality": ("2x", 4, 4, 4, 1, "16x"),
    "Ultra (GPU)": ("3x", 4, 4, 4, 2, "16x"),
}


def find_dlss_dll(roots=None):
    """nvngx_dlss.dll the player already has (another game's folder), newest first by modification time; None if none.
    Never shipped with this project: NVIDIA's DLSS model is licensed with the games that bundle it."""
    import os as _os
    from pathlib import Path as _P
    if roots is None:
        pf, pf86 = _os.environ.get("ProgramFiles", r"C:\Program Files"), _os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
        roots = [_P(pf86) / "Steam" / "steamapps" / "common", _P(pf) / "Epic Games", _P("C:/XboxGames"),
                 _P(pf) / "Steam" / "steamapps" / "common", _P("C:/Games"), _P("D:/SteamLibrary/steamapps/common"),
                 _P("D:/Games")]
    found = []
    for root in roots:
        root = _P(root)
        if not root.is_dir():
            continue
        for dirpath, dirnames, filenames in _os.walk(root):
            if _os.path.relpath(dirpath, root).count(_os.sep) >= 5:
                dirnames[:] = []
            for f in filenames:
                if f.lower() == "nvngx_dlss.dll":
                    p = _P(dirpath) / f
                    found.append((_dll_version(p), p))
    return max(found)[1] if found else None


def _dll_version(path) -> tuple:
    """A DLL's file version (major, minor, build, private) on Windows; (0, 0, 0, mtime) elsewhere or without one."""
    try:
        import ctypes
        from ctypes import wintypes
        v = ctypes.windll.version
        n = v.GetFileVersionInfoSizeW(str(path), None)
        buf = ctypes.create_string_buffer(n)
        if n and v.GetFileVersionInfoW(str(path), 0, n, buf):
            ptr, ln = ctypes.c_void_p(), wintypes.UINT()
            if v.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(ln)) and ln.value >= 52:
                ms, ls = ctypes.cast(ptr.value + 8, ctypes.POINTER(wintypes.DWORD * 2)).contents
                return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)
    except (OSError, AttributeError, ValueError):
        pass
    try:
        return (0, 0, 0, int(path.stat().st_mtime))
    except OSError:
        return (0, 0, 0, 0)


def preset_values(name: str) -> dict:
    """The launcher settings a preset sets."""
    res, sh, tree, det, sim, an = PRESETS[name]
    return {"res_scale": res, "shadow_quality": SHADOW_CHOICES[sh - 1], "draw_distance": DRAW_DISTANCE_CHOICES[tree],
            "detail_distance": DRAW_DISTANCE_CHOICES[det], "npc_distance": NPC_DISTANCE_CHOICES[sim], "anisotropy": an}


def picture_env(st: dict) -> dict:
    """Upscaling, sharpness and colours of the final picture (SW_UPSCALE 0/1, SW_SHARP 0..10, SW_COLORS 0..2)."""
    up, sh, co = st.get("upscaler", "FSR 1"), str(st.get("sharpness", "50")), st.get("colors", "Original")
    return {"SW_UPSCALE": "1" if up == "FSR 1" else "0",
            "SW_SHARP": str(SHARP_CHOICES.index(sh) if sh in SHARP_CHOICES else 5),
            "SW_COLORS": str(COLORS_CHOICES.index(co) if co in COLORS_CHOICES else 0)}


def res_scale_env(choice) -> dict:
    """Resolution scale: SW_RES_SCALE 1..4 (the game's screen-sized render targets that many times larger)."""
    v = str(choice or "Original")
    return {"SW_RES_SCALE": str(RES_SCALE_CHOICES.index(v) + 1 if v in RES_SCALE_CHOICES else 1)}


def aniso_env(choice) -> dict:
    """Texture filtering (anisotropic): SW_ANISO game|2|4|8|16 (default 16x)."""
    v = str(choice or "16x")
    return {"SW_ANISO": "game" if v == "Original" else v.rstrip("x") if v in ANISO_CHOICES else "16"}


def vsync_env(choice) -> dict:
    """V-Sync: On = fifo, Fast = mailbox (no tearing, no waiting), Off = immediate (may tear)."""
    v = str(choice or "On")
    return {"SW_VK_PRESENT": {"Fast": "mailbox", "Off": "immediate"}.get(v, "fifo")}


def perf_overlay_level(v) -> int:
    """The performance overlay setting as SW_FPS_OVERLAY's 0 / 1 / 2 / 3 (old settings kept a bool: True = FPS)."""
    if isinstance(v, bool):
        return 1 if v else 0
    v = str(v or "")
    return PERF_OVERLAY_CHOICES.index(v) if v in PERF_OVERLAY_CHOICES else 1


def perf_overlay_choice(v) -> str:
    return PERF_OVERLAY_CHOICES[perf_overlay_level(v)]
NPC_DISTANCE_CHOICES = ("Original (100 m)", "150 m", "200 m", "300 m", "Max (400 m)")


def npc_distance_env(choice) -> dict:
    """Environment for the people & pokemon distance setting (SW_NPC_DISTANCE level 0..4)."""
    v = str(choice or "")
    return {"SW_NPC_DISTANCE": str(NPC_DISTANCE_CHOICES.index(v) if v in NPC_DISTANCE_CHOICES else 0)}


def shadow_env(choice) -> dict:
    """Environment for the shadow quality setting (SW_SHADOW_SCALE 1..4: the sun shadow map size)."""
    v = str(choice or "")
    return {"SW_SHADOW_SCALE": str(SHADOW_CHOICES.index(v) + 1 if v in SHADOW_CHOICES else 1)}


def detail_distance_env(choice) -> dict:
    """Environment for the detail distance setting (SW_DETAIL_DISTANCE level 0..4): rocks, props and other objects."""
    v = str(choice or "")
    level = DRAW_DISTANCE_CHOICES.index(v) if v in DRAW_DISTANCE_CHOICES else 0
    return {"SW_DETAIL_DISTANCE": str(level)}


def adopt_ingame_settings(settings: dict, config_dir) -> bool:
    """A render distance chosen in the in-game menu (the runtime writes Config/ingame_settings.json): taken over into
    the launcher's settings when it is newer than the last one taken.  True when the settings changed."""
    import json
    from pathlib import Path as _P
    try:
        d = json.loads((_P(config_dir) / "ingame_settings.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    at, lv, fg, dl = d.get("changed_at", 0), d.get("draw_distance"), d.get("frame_gen"), d.get("detail_distance")
    sq = d.get("shadow_quality")
    nd = d.get("npc_distance")
    po = d.get("perf_overlay")
    an, pm, rs = d.get("anisotropy"), d.get("present_mode"), d.get("render_scale")
    up, shp, co = d.get("upscaler"), d.get("sharpness"), d.get("colors")
    dl = d.get("dlaa")
    if isinstance(dl, int) and dl in (0, 1):
        settings["dlaa"] = "On" if dl else "Off"
    if isinstance(up, int) and 0 <= up < len(UPSCALE_CHOICES):
        settings["upscaler"] = UPSCALE_CHOICES[up]
    if isinstance(shp, int) and 0 <= shp < len(SHARP_CHOICES):
        settings["sharpness"] = SHARP_CHOICES[shp]
    if isinstance(co, int) and 0 <= co < len(COLORS_CHOICES):
        settings["colors"] = COLORS_CHOICES[co]
    if at <= settings.get("ingame_seen", 0):
        return False
    if isinstance(lv, int) and 0 <= lv < len(DRAW_DISTANCE_CHOICES):
        settings["draw_distance"] = DRAW_DISTANCE_CHOICES[lv]
    if isinstance(fg, int) and 1 <= fg <= len(FRAMEGEN_CHOICES):
        settings["frame_gen"] = FRAMEGEN_CHOICES[fg - 1]
    if isinstance(dl, int) and 0 <= dl < len(DRAW_DISTANCE_CHOICES):
        settings["detail_distance"] = DRAW_DISTANCE_CHOICES[dl]
    if isinstance(nd, int) and 0 <= nd < len(NPC_DISTANCE_CHOICES):
        settings["npc_distance"] = NPC_DISTANCE_CHOICES[nd]
    if isinstance(sq, int) and 1 <= sq <= len(SHADOW_CHOICES):
        settings["shadow_quality"] = SHADOW_CHOICES[sq - 1]
    if isinstance(rs, int) and 1 <= rs <= len(RES_SCALE_CHOICES):
        settings["res_scale"] = RES_SCALE_CHOICES[rs - 1]
    if isinstance(an, int) and 0 <= an < len(ANISO_CHOICES):
        settings["anisotropy"] = ANISO_CHOICES[an]
    if isinstance(pm, int) and 0 <= pm < len(VSYNC_CHOICES):
        settings["vsync"] = VSYNC_CHOICES[pm]
    if isinstance(po, int) and 0 <= po < len(PERF_OVERLAY_CHOICES):
        settings["fps_overlay"] = PERF_OVERLAY_CHOICES[po]
    settings["ingame_seen"] = at
    return True


def render_env(choice) -> dict:
    """Environment for the render resolution setting."""
    v = str(choice or "")
    if v.startswith("1280"):
        return {"SW_OPERATION_MODE": "handheld", "SW_DISPLAY_RES": "1280x720"}
    return {"SW_OPERATION_MODE": "docked", "SW_DISPLAY_RES": "1920x1080"}


def fps_env(fps) -> dict:
    """SW_FPS for the frame-rate setting (30 = the game's own pacing, no hook)."""
    v = str(fps).strip()
    return {"SW_FPS": v} if v in FPS_CHOICES and v != "30" else {}


def cpu_env(mode: str, cores: str, host_cpus: int | None) -> dict:
    """Environment for the game's CPU mode.  multi: every guest thread on its own host
    thread (SW_MULTICORE) with N emulated cores, any core (SW_CORE_PIN=0); single: all
    guest threads take turns on one host core (fallback if multi-core misbehaves)."""
    if mode == "single":
        return {"SW_MULTICORE": "0"}
    n = host_cpus or 4
    if str(cores).isdigit() and int(cores) > 0:
        k = int(cores)
    else:                                     # auto: every logical CPU of the host, 3..16
        k = max(3, min(16, n))
    k = max(1, min(16, k))
    return {"SW_MULTICORE": "1", "SW_CORE_PIN": "0", "SW_CORES": str(k)}


def audio_env(enabled, volume) -> dict:
    """Sound settings -> the runtime's switches: SW_AUDIO_OUT=0 mutes (the silent service stub),
    SW_AUDIO_VOLUME=0..100 (sw_ipc.c, waveOut)."""
    if not enabled:
        return {"SW_AUDIO_OUT": "0"}
    try:
        v = int(float(volume))
    except (TypeError, ValueError):
        v = 100
    return {"SW_AUDIO_VOLUME": str(max(0, min(100, v)))}


MP_MODES = ("Off", "Host", "Join")
MP_PORT = 27630


def mp_env(mode, address, port, name) -> dict:
    """Online play (sw_net.c): SW_MP=host[:port] or join:<address>[:port], SW_MP_NAME. Off, a Join without an
    address or a port out of range: nothing (the in-game Online tab can still host)."""
    try:
        p = int(str(port).strip())
    except ValueError:
        p = MP_PORT
    if not 0 < p < 65536:
        p = MP_PORT
    addr = str(address or "").strip()
    env = {"SW_MP_NAME": name.strip()[:19]} if str(name or "").strip() else {}
    if mode == "Host":
        env["SW_MP"] = f"host:{p}"
    elif mode == "Join" and addr and not any(ch.isspace() for ch in addr):
        env["SW_MP"] = f"join:{addr}:{p}"
    return env if "SW_MP" in env else {}


# main module build ids (first 4 bytes of the NSO module id at 0x40) of the game versions; the runtime's fps /
# camera / water hooks are per build (src/sw_hooks.c)
GAME_BUILDS = {"7fcad279": "1.0.0", "aee8f150": "1.1.1"}
SUPPORTED_VERSIONS = ("1.0.0", "1.1.1")          # sw_hooks.c kMain111 maps 1.0.0's fixes to 1.1.1


def game_version(main_nso: Path) -> tuple[str, str]:
    """(version, build id) of an ExeFS 'main' (NSO): '1.0.0' / '1.1.1', 'unknown' for another build, ''
    when the file is missing or not an NSO."""
    try:
        with open(main_nso, "rb") as f:
            head = f.read(0x60)
    except OSError:
        return "", ""
    if len(head) < 0x48 or head[:4] != b"NSO0":
        return "", ""
    bid = head[0x40:0x44].hex()
    return GAME_BUILDS.get(bid, "unknown"), bid


def built_game_version(gen_dir: Path) -> tuple[str, str]:
    """(version, build id) the generated code (gen/program.json, module 'main') was made from."""
    try:
        prog = json.loads((gen_dir / "program.json").read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return "", ""
    for m in prog.get("modules", []):
        if m.get("name") == "main":
            bid = str(m.get("module_id", ""))[:8]
            return GAME_BUILDS.get(bid, "unknown"), bid
    return "", ""


THEMES = ("Light", "Dark")                     # light / dark, in each colour theme
COLOR_THEMES = ui.COLOR_THEMES
UI_THEMES = ("Classic", "Sidebar", "Hero", "Journal")   # the main window's layout


def _load_settings() -> dict:
    defaults = {"max_dispatch": "0", "watchdog": "0", "debug": False, "trace": False, "profile": False,
                "fast_build": False, "log_filter": "Important", "jobs": "0", "big_jobs": "2",
                # game window
                "window_size": "1280x720", "fullscreen": False, "gpu": "vulkan", "fps_overlay": "FPS",
                "cpu_mode": "multi", "cpu_cores": "auto", "pipe_prewarm": False, "fps": "30",
                "render_res": RENDER_RES_CHOICES[0], "draw_distance": DRAW_DISTANCE_CHOICES[0],
                "detail_distance": DRAW_DISTANCE_CHOICES[0], "shadow_quality": SHADOW_CHOICES[0],
                "npc_distance": NPC_DISTANCE_CHOICES[0], "frame_gen": FRAMEGEN_CHOICES[0],
                # sound
                "audio_on": True, "audio_volume": 100,
                # online play
                "mp_mode": "Off", "mp_address": "", "mp_port": str(MP_PORT), "mp_name": "",
                # look
                "theme": THEMES[0], "color_theme": COLOR_THEMES[0], "ui_theme": UI_THEMES[0],
                # extra diagnostics
                "ipc_log": False, "romfs_log": False, "oq_force": False, "peek": "", "watch": "",
                # launcher behaviour
                "animations": True, "autoscroll": True, "confirm_recompile": True, "check_updates": True,
                "max_log_lines": "20000", "keep_logs": "60"}
    path = _project_root() / SETTINGS_FILE
    try:
        saved = json.loads(path.read_text(encoding="utf-8"))
        defaults.update(saved)
    except (OSError, json.JSONDecodeError):
        saved = {}
    if defaults["theme"] not in THEMES:          # before 0.1.7 the light theme was "Hisui paper"
        defaults["theme"] = THEMES[0]
    if defaults["theme"] == "Dark" and "color_theme" not in saved:   # ... and Dark the blue look: Galaxy
        defaults["color_theme"] = "Galaxy"
    return defaults


def _save_settings(settings: dict) -> None:
    path = _project_root() / SETTINGS_FILE
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(settings, indent=2), encoding="utf-8")
    except OSError:
        pass


# ---------------------------------------------------------------------------
# Pure helpers (unit-tested in tests/test_launcher_logic.py)
# ---------------------------------------------------------------------------

def classify_line(line: str) -> str:
    """Return a log tag for one output line: error, warn, gfx, good, info."""
    low = line.lower()
    if low.startswith(("nvn:", "=== nvn")) or "nvn summary" in low:
        return "gfx"
    if re.search(r"\berror c\d+|^error|traceback|halted|=== execution stopped|fatal|\btrap\b", low):
        return "error"
    if "build success" in low or "nnmain: returned" in low or low.startswith("emitted "):
        return "good"
    if "warning" in low or low.startswith("  slow:") or "unimplemented" in low:
        return "warn"
    return "info"


def is_important(line: str, tag: str) -> bool:
    """Lines shown with the 'Important' filter: everything but per-file noise."""
    if tag != "info":
        return True
    s = line.strip()
    if re.fullmatch(r"sw_\w+\.c", s) or s.startswith(("init[", "  init[", "  RELOC", "DISPATCH:")):
        return False
    return True


@dataclass
class BuildProgress:
    total: int = 0
    done: int = 0
    slow: int = 0
    started: float = field(default_factory=time.time)
    phase: str = "starting"

    def feed(self, line: str) -> bool:
        """Update from one build.py output line; True if anything changed."""
        s = line.strip()
        m = re.match(r"Sources: (\d+) total, (\d+) to compile", s)
        if m:
            self.total, self.done, self.phase = int(m.group(2)), 0, "compiling"
            self.started = time.time()
            return True
        if self.phase == "compiling" and re.fullmatch(r"sw_\w+\.c", s):
            self.done += 1
            return True
        if s.startswith("SLOW:"):
            self.slow += 1
            return True
        if s.startswith("Linking"):
            self.phase = "linking"
            return True
        if s.startswith("BUILD SUCCESS"):
            self.phase = "done"
            return True
        return False

    @property
    def fraction(self) -> float:
        if self.phase in ("linking", "done"):
            return 1.0
        return self.done / self.total if self.total else 0.0

    def eta_seconds(self) -> float | None:
        if self.phase != "compiling" or self.done < 32 or not self.total:
            return None
        rate = self.done / max(1e-6, time.time() - self.started)
        return (self.total - self.done) / rate

    def describe(self) -> str:
        if self.phase == "starting":
            return "Preparing..."
        if self.phase == "linking":
            return "Linking LodeStar Game.exe (a few minutes)..."
        if self.phase == "done":
            return "Build finished"
        text = f"Compiling {self.done:,} / {self.total:,} files"
        eta = self.eta_seconds()
        if eta is not None:
            text += f"  -  about {format_duration(eta)} left"
        if self.slow:
            text += f"  -  {self.slow} slow file(s) built unoptimised"
        return text


def format_duration(seconds: float) -> str:
    seconds = int(seconds)
    if seconds < 60:
        return f"{seconds}s"
    if seconds < 3600:
        return f"{seconds // 60} min"
    return f"{seconds // 3600} h {seconds % 3600 // 60:02d} min"


def summarize_run(lines: list[str], returncode: int | None) -> str:
    """Turn the game's output into a short, readable result."""
    text = "\n".join(lines)
    out = []
    reached = [stage for stage, marker in (
        ("startup", "=== REAL STARTUP ==="),
        ("OS init", "nnosInitialize: returned"),
        ("constructors", "init_array:"),
        ("nninitStartup", "nninitStartup: returned"),
        ("SDK init", "nninitInitializeSdkModule: returned"),
        ("nnMain", "nnMain: calling"),
    ) if marker in text]
    ctors = len(re.findall(r"^  init\[", text, re.M))
    if ctors:
        out.append(f"Constructors run: {ctors}")
    abort = re.search(r"^SDK ABORT: (.+)$", text, re.M)
    if abort:
        out.append("SDK abort: " + abort.group(1).strip())
    if reached:
        out.append("Reached: " + " -> ".join(reached))
    reason = re.search(r"^reason\s*:\s*(.+)$", text, re.M) or \
        re.search(r"HALTED at 0x[0-9a-f]+: (.+)$", text, re.M)
    if reason:
        out.append("Stopped: " + reason.group(1).strip())
    func = re.search(r"^function\s*:\s*(.+)$", text, re.M)
    if func:
        out.append("In function: " + func.group(1).strip())
    nvn = re.search(r"=== NVN summary: (\d+) procs requested, (\d+) called ===", text)
    if nvn:
        out.append(f"Graphics (NVN): {nvn.group(1)} functions requested, {nvn.group(2)} called")
    elif "nvn: nvnBootstrapLoader(" in text:
        out.append("Graphics (NVN): bootstrap reached")
    else:
        out.append("Graphics (NVN): not reached yet")
    tracker = BootTracker()
    for line in lines:
        tracker.feed(line)
    if tracker.services:
        shown = ", ".join(tracker.services[:14]) + (" ..." if len(tracker.services) > 14 else "")
        out.append(f"System services opened ({len(tracker.services)}): {shown}")
    if tracker.calls:
        out.append(f"Function calls before stop: {tracker.calls:,}")
    if returncode is not None:
        out.append(f"Exit code: {returncode}" + ("  (normal exit)" if returncode == 0 else ""))
    return "\n".join(out) if out else "No output."


# Boot stages shown in the launcher, in order, with the runtime output line that
# proves the stage was reached.
BOOT_STAGES = (
    ("Loaded", "=== REAL STARTUP ==="),
    ("OS init", "nnosInitialize: returned"),
    ("Startup", "nninitStartup: returned"),
    ("Services", "[ipc] ConnectToNamedPort"),
    ("SDK init", "nninitInitializeSdkModule: returned"),
    ("Constructors", "  init["),
    ("nnMain", "nnMain: calling"),
    ("Assets", "[romfs] virtual image"),
    ("Graphics", "nvn: nvnBootstrapLoader("),
    ("GPU", "[gfx] vk: using gpu"),
    ("Drawing", "nvn: first ClearColor"),
    ("First frame", "nvn: present #1"),
)

WINDOW_SIZES = ("1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160")


@dataclass
class RecompileProgress:
    """Follows swrecomp output: four modules are analysed, then C is emitted."""
    # rough share of the total time each step takes (main dominates)
    WEIGHTS = (("main", 0.62), ("sdk", 0.08), ("subsdk0", 0.06), ("subsdk1", 0.09), ("emit", 0.15))
    done: list = field(default_factory=list)
    started: float = field(default_factory=time.time)

    def feed(self, line: str) -> bool:
        s = line.strip()
        m = re.match(r"module (\w+): (\d+) functions discovered", s)
        if m and m.group(1) not in self.done:
            self.done.append(m.group(1))
            return True
        if s.startswith("emitted ") and "emit" not in self.done:
            self.done.append("emit")
            return True
        return False

    @property
    def fraction(self) -> float:
        return min(1.0, sum(w for name, w in self.WEIGHTS if name in self.done))

    def describe(self) -> str:
        nxt = next((n for n, _ in self.WEIGHTS if n not in self.done), None)
        if nxt is None:
            return "Recompile finished"
        what = "Writing C files" if nxt == "emit" else f"Analysing module '{nxt}'"
        frac = self.fraction
        text = f"{what}  ({len(self.done)}/{len(self.WEIGHTS)} steps)"
        elapsed = time.time() - self.started
        if frac > 0.05:
            text += f"  -  about {format_duration(elapsed / frac - elapsed)} left"
        return text


def runtime_newer_than(exe: Path, runtime_dir: Path) -> bool:
    """True if a runtime source (.c/.h) changed after the exe was linked."""
    if not exe.is_file():
        return True
    built = exe.stat().st_mtime
    return any(p.stat().st_mtime > built for pat in ("*.c", "*.h") for p in runtime_dir.rglob(pat))


HISTORY_FILE = "Settings/run_history.json"


def make_history_entry(lines: list[str], returncode: int | None, started: float) -> dict:
    """One row of the run history: when, how far, why it stopped."""
    tracker = BootTracker()
    for line in lines:
        tracker.feed(line)
    text = "\n".join(lines[-400:])
    reason = re.search(r"^reason\s*:\s*(.+)$", text, re.M)
    abort = re.search(r"^SDK ABORT: (.+)$", "\n".join(lines), re.M)
    stop = reason.group(1).strip() if reason else (("SDK abort: " + abort.group(1).strip()) if abort else "")
    return {"when": datetime.fromtimestamp(started).strftime("%Y-%m-%d %H:%M"),
            "seconds": int(time.time() - started), "furthest": tracker.furthest,
            "stages": sum(tracker.reached), "calls": tracker.calls,
            "stop": stop, "exit": returncode}


def load_history(root: Path) -> list[dict]:
    try:
        data = json.loads((root / HISTORY_FILE).read_text(encoding="utf-8"))
        return data if isinstance(data, list) else []
    except (OSError, json.JSONDecodeError):
        return []


def save_history(root: Path, entries: list[dict], keep: int = 50) -> None:
    path = root / HISTORY_FILE
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(entries[-keep:], indent=1), encoding="utf-8")
    except OSError:
        pass


def prune_logs(log_dir: Path, keep: int) -> int:
    """Move all but the newest `keep` launcher logs into logs/old/ (never deletes)."""
    if keep <= 0 or not log_dir.is_dir():
        return 0
    logs = sorted((p for p in log_dir.glob("*.log") if p.is_file()), key=lambda p: p.stat().st_mtime)
    old = logs[:-keep] if len(logs) > keep else []
    if old:
        (log_dir / "old").mkdir(exist_ok=True)
    moved = 0
    for p in old:
        try:
            p.replace(log_dir / "old" / p.name)
            moved += 1
        except OSError:
            pass
    return moved


def git_info(root: Path) -> str:
    """'branch @ abc1234' (+ '*' if there are uncommitted changes), '' without git."""
    try:
        br = subprocess.run(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=root, capture_output=True,
                            text=True, timeout=3, creationflags=NO_WINDOW).stdout.strip()
        sha = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=root, capture_output=True,
                             text=True, timeout=3, creationflags=NO_WINDOW).stdout.strip()
        dirty = subprocess.run(["git", "status", "--porcelain", "-uno"], cwd=root, capture_output=True,
                               text=True, timeout=5, creationflags=NO_WINDOW).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""
    return f"{br} @ {sha}{'*' if dirty else ''}" if sha else ""


class BootTracker:
    """Follows a running game's output and remembers how far it got."""

    def __init__(self) -> None:
        self.reached = [False] * len(BOOT_STAGES)
        self.services: list[str] = []
        self.calls = 0

    def feed(self, line: str) -> bool:
        changed = False
        for i, (_name, marker) in enumerate(BOOT_STAGES):
            if not self.reached[i] and marker in line:
                self.reached[i] = True
                changed = True
        m = re.search(r'sm:GetService\("([^"]*)"\)', line)
        if m and m.group(1) not in self.services:
            self.services.append(m.group(1))
            changed = True
        m = re.match(r"dispatch calls\s*:\s*(\d+)", line.strip())
        if m:
            self.calls = int(m.group(1))
            changed = True
        return changed

    @property
    def furthest(self) -> str:
        names = [n for (n, _), r in zip(BOOT_STAGES, self.reached) if r]
        return names[-1] if names else "not started"


def translator_newer_than(gen_marker: Path, source_dir: Path) -> bool:
    """True if any recompiler source changed after the last recompile."""
    if not gen_marker.is_file():
        return True
    built = gen_marker.stat().st_mtime
    return any(p.stat().st_mtime > built for p in source_dir.rglob("*.py"))


EASY_STEP_NAMES = {"recompile": "Translate the game's code (about 10 minutes)",
                   "xlate": "Build the shader translator (about a minute)",
                   "build": "Compile the game (10-20 minutes)",
                   "speed": "Compile the game with a speed profile (30-45 minutes, once per game version)",
                   "shaders": "Prepare the shaders (a minute or more)"}


def easy_build_plan(files_ok: bool, missing_tools: list[str], dump_version: str, built_version: str,
                    xlate_ok: bool, exe_ok: bool, exe_stale: bool, shaders_ready: bool,
                    make_speed_profile: bool = False) -> list[str]:
    """What Easy Build has to do, in order: 'install:<winget key>' for each missing build tool, then
    'recompile' (no generated code, or made from another game version), 'xlate' (shader translator missing),
    'build' (no game, an outdated one, or after a recompile) and 'shaders' (not prepared or outdated, or the
    translator is rebuilt).  Empty when everything is ready, or when there are no game files to build from.
    make_speed_profile (the game version has no speed profile yet, and one can be made): the compile step is
    'speed' instead (Engine/Tools/make_pgo.py: makes the profile, then compiles the optimised game), also when the
    game itself is up to date."""
    if not files_ok:
        return []
    plan = [f"install:{k}" for k in missing_tools]
    if not built_version or (dump_version and dump_version != built_version):
        plan.append("recompile")
    if not xlate_ok:
        plan.append("xlate")
    if "recompile" in plan or not exe_ok or exe_stale or make_speed_profile:
        plan.append("speed" if make_speed_profile else "build")
    if not shaders_ready or "xlate" in plan:
        plan.append("shaders")
    return plan


def free_memory_gb() -> tuple[float, float] | None:
    """(free, total) physical memory in GB, Windows only."""
    if sys.platform != "win32":
        return None
    import ctypes

    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
    st = MEMORYSTATUSEX()
    st.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)):
        return None
    return st.ullAvailPhys / 2**30, st.ullTotalPhys / 2**30


# ---------------------------------------------------------------------------
# Background task runner
# ---------------------------------------------------------------------------

def console_python(arg: str) -> str:
    """pythonw.exe -> python.exe. A pythonw child has no console, so every console tool it runs
    (cl.exe, link.exe, git...) pops up its own window. A console python started with
    CREATE_NO_WINDOW gets one hidden console that all of its children share."""
    p = Path(arg)
    if p.name.lower() == "pythonw.exe":
        alt = p.with_name("python.exe")
        if alt.exists():
            return str(alt)
    return arg


class Task:
    """A subprocess whose stdout/stderr lines are pushed onto a queue."""

    def __init__(self, name: str, cmd: list[str], cwd: Path, env: dict | None,
                 out_queue: "queue.Queue[tuple[str, str]]", log_path: Path):
        self.name, self.cmd, self.cwd, self.env = name, cmd, cwd, env
        self.queue = out_queue
        self.lines: list[str] = []
        self.returncode: int | None = None
        self.stopped = False
        self.started = time.time()
        log_path.parent.mkdir(parents=True, exist_ok=True)
        self.log_file = log_path.open("w", encoding="utf-8", errors="replace")
        self.log_path = log_path
        # no console window for any child (the launcher runs under pythonw; the game opens its own window)
        flags = (subprocess.CREATE_NEW_PROCESS_GROUP | NO_WINDOW) if sys.platform == "win32" else 0
        cmd = [console_python(c) for c in cmd]
        self.proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                                     errors="replace", bufsize=1, creationflags=flags)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self) -> None:
        for raw in iter(self.proc.stdout.readline, ""):
            line = raw.rstrip("\r\n")
            self.lines.append(line)
            self.log_file.write(line + "\n")
            self.queue.put(("line", line))
        self.returncode = self.proc.wait()
        self.log_file.close()
        self.queue.put(("done", self.name))

    def stop(self) -> None:
        self.stopped = True
        if self.proc.poll() is None:
            if sys.platform == "win32":
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(self.proc.pid)],
                               capture_output=True, creationflags=NO_WINDOW)
            else:
                self.proc.kill()


# ---------------------------------------------------------------------------
# UI
# ---------------------------------------------------------------------------

def _colors() -> dict:
    """The theme's tokens (ui_kit.T) under the names the launcher and its dialogs use."""
    return {"bg": ui.T["page"], "card": ui.T["canvas"], "border": ui.T["hairline"], "text": ui.T["ink"],
            "muted": ui.T["inkMuted48"], "accent": ui.T["primary"], "good": ui.T["successText"],
            "warn": ui.T["warningText"], "error": ui.T["dangerText"], "gfx": ui.T["primary"]}


COLORS = _colors()   # refreshed in place when the theme is chosen (LauncherApp.__init__)


class LauncherApp:
    def __init__(self, root: tk.Tk):
        self.root = root
        self.root_dir = _project_root()
        self.work = self.root_dir / SYSTEM_DIR / "build_work"
        self.out_dir = self.work / "out"
        self.exe = self.out_dir / (GAME_EXE if sys.platform == "win32" else "sw_app")
        legacy = self.out_dir / LEGACY_GAME_EXE           # builds before 0.1.2: renamed once, no rebuild needed
        if sys.platform == "win32" and legacy.is_file() and not self.exe.exists():
            try:
                legacy.replace(self.exe)
            except OSError:
                pass
        self.settings = _load_settings()
        self.queue: queue.Queue[tuple[str, str]] = queue.Queue()
        self.task: Task | None = None
        self.progress: BuildProgress | None = None
        self.all_lines: list[tuple[str, str]] = []
        self.pipeline: list = []            # remaining steps of a chain (after an update, shader preparation)
        self.shader_progress = None         # Build Shaders progress (shader_prep.ShaderPrepProgress)
        self.vs_progress = None             # C++ compiler install progress (pc_check.VsInstallProgress)
        self._vs_polled = 0.0
        self.gpu_key = None                 # sw_app.exe --gpu-info, read once in the background
        self._gpu_probe_started = False
        self._last_mem = 0.0
        self.recomp_progress: RecompileProgress | None = None
        self.history = load_history(self.root_dir)
        # Easy Build: the PC check (pc_check.py, in the background) and whether its chain of steps is running
        self.pc_rows: list[dict] | None = None
        self._pc_checking = False
        self._pc_then = None
        self._easy_running = False
        self._easy_kind = ""                # "build" or "install" (the Build window's tools step)
        self._easy_then = None              # called with True / False when the chain ends
        self._importing = False             # Import game files is copying
        self.build_win = None               # the Build window (build_window.py), when open
        # animation state
        self._tick = 0
        self._bar_target = 0.0              # 0..1000, the bar eases towards it
        self._bar_value = 0.0
        self._flash: tuple[float, str] | None = None   # (start time, colour) of the result-card glow
        self._git = git_info(self.root_dir)
        moved = prune_logs(self.out_dir / "logs", int(self.settings.get("keep_logs", "60") or 0))

        self._apply_theme()
        self._logo_img = None
        self._set_icon()
        root.title("LodeStar")
        root.geometry("1120x860")
        root.minsize(960, 760)
        ui.ANIM["on"] = bool(self.settings.get("animations", True))
        root.configure(bg=COLORS["bg"])
        root.report_callback_exception = self._on_tk_error
        root.protocol("WM_DELETE_WINDOW", self.on_close)
        self._styles()
        self._build_ui()
        self.refresh_status()
        if moved:
            self.log(f"[launcher] moved {moved} old log file(s) to logs/old", "system")
        self._bind_keys()
        tab = int(self.settings.get("tab", 0) or 0)
        if tab in (1, 2, 3):
            self.seg.select(tab)
        self._show_window()
        self.root.after(100, self.poll_output)
        self.root.after(33, self._animate)
        self.root.after(800, self._after_update)                 # an update just applied: its rebuild
        self.root.after(1000, self._news_at_start)               # after an update: what's new, once
        self.root.after(1200, self._run_pc_check)                # build tools, for the Easy Build checklist
        if self.settings.get("check_updates", True):
            self.root.after(1500, self._check_update)             # every start, in the background

    # -- animation ---------------------------------------------------------
    @staticmethod
    def _mix(a: str, b: str, t: float) -> str:
        """Blend two #rrggbb colours (t = 0 -> a, 1 -> b)."""
        return ui.mix(a, b, t)

    # -- look: theme, logo, the swipe between themes -------------------------------------------
    def _apply_theme(self) -> None:
        """ui_kit tokens + COLORS for the chosen theme, and the Windows title bar to match."""
        ui.set_theme("dark" if self.settings.get("theme") == "Dark" else "paper", self.settings.get("color_theme"))
        COLORS.update(_colors())
        self._title_bar()

    def _hwnd(self) -> int:
        """The launcher's top-level Windows window (Tk's wrapper around its client window)."""
        import ctypes
        return ctypes.windll.user32.GetParent(self.root.winfo_id()) or self.root.winfo_id()

    def _title_bar(self) -> None:
        if sys.platform != "win32":
            return
        try:   # DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Windows 10 20H1+): dark or light title bar
            import ctypes
            on = ctypes.c_int(1 if self.settings.get("theme") == "Dark" else 0)
            ctypes.windll.dwmapi.DwmSetWindowAttribute(self._hwnd(), 20, ctypes.byref(on), ctypes.sizeof(on))
        except (OSError, AttributeError, tk.TclError):
            pass

    def _show_window(self) -> None:
        """First appearance: laid out at its real size while hidden, then shown (fading in with animations on)."""
        anim = bool(self.settings.get("animations", True))
        try:
            self.root.update_idletasks()
            if anim:
                self.root.attributes("-alpha", 0.0)
            self.root.deiconify()
            ui.win_icon(self.root)
            self._title_bar()
        except tk.TclError:
            return
        if not anim:
            return
        t0 = time.perf_counter()

        def step():
            t = (time.perf_counter() - t0) / 0.22
            try:
                self.root.attributes("-alpha", min(1.0, ui.ease_out(t)))
            except tk.TclError:
                return
            if t < 1:
                self.root.after(ui.FRAME_MS, step)
        self.root.after(ui.FRAME_MS, step)

    def _set_icon(self) -> None:
        """The launcher's emblem (launcher/assets, drawn by Engine/Tools/make_logos.py) on the window and taskbar."""
        assets = Path(__file__).resolve().parent / "assets"
        try:
            if (assets / "launcher.ico").is_file() and sys.platform == "win32":
                self.root.iconbitmap(default=str(assets / "launcher.ico"))
                ui.set_app_icon(str(assets / "launcher.ico"))   # every window: title bar, taskbar, Alt+Tab
            if (assets / "launcher.png").is_file():
                self._logo_img = tk.PhotoImage(file=str(assets / "launcher.png"))
                self.root.iconphoto(True, self._logo_img)
        except tk.TclError:
            self._logo_img = None

    def _logo(self, parent, size: int, bg: str) -> tk.Label | None:
        """The emblem at about size px (the PNG is 512 px: integer subsampling)."""
        if not self._logo_img:
            return None
        k = max(1, round(512 / size))
        img = self._logo_img.subsample(k, k)
        lb = tk.Label(parent, image=img, bg=bg, bd=0)
        lb.image = img
        return lb

    def toggle_theme(self) -> None:
        self.switch_theme(theme="Dark" if self.settings.get("theme") != "Dark" else THEMES[0])

    def switch_theme(self, **look) -> None:
        """Change the theme live with a clean wipe from left to right.  A picture of the window as it was sits in a
        borderless window exactly on top of it; the launcher is rebuilt in the new theme underneath; then the
        picture window's visible area (its window region) is cut from the left, uncovering the real new launcher
        behind one thin gold line.  The picture never moves (moving the window and its picture each frame made the
        old side jitter), and nothing in the launcher repaints.  look: theme (light / dark), color_theme, ui_theme."""
        allowed = {"theme": THEMES, "color_theme": COLOR_THEMES, "ui_theme": UI_THEMES}
        look = {k: v for k, v in look.items() if v in allowed.get(k, ()) and v != self.settings.get(k)}
        if not look or getattr(self, "_swiping", False):
            return
        self._swiping = True
        self.settings.update(look)
        self._store_settings()
        anim = bool(self.settings.get("animations", True))
        shot = ui.snapshot(self.root) if anim else None
        if shot is None:                                   # no picture (or animations off): just switch
            self._rebuild_ui()
            self._swiping = False
            return
        W, H = shot.width(), shot.height()
        rx, ry = self.root.winfo_rootx(), self.root.winfo_rooty()
        ov = tk.Toplevel(self.root)
        ov.withdraw()
        ov.overrideredirect(True)
        ov.transient(self.root)
        try:
            ov.attributes("-topmost", bool(self.root.attributes("-topmost")))   # above the launcher in any case
        except tk.TclError:
            pass
        ov.geometry(f"{W}x{H}+{rx}+{ry}")
        cv = tk.Canvas(ov, width=W, height=H, highlightthickness=0, bd=0, bg=ui.T["page"])
        cv.place(x=0, y=0, width=W, height=H)
        img = cv.create_image(0, 0, image=shot, anchor="nw")
        cv.image = shot
        new = ui.palette(self.settings["color_theme"], self.settings["theme"] == "Dark")
        line = cv.create_rectangle(0, 0, 2, H, fill=new["gold"], width=0)
        ov.deiconify()
        ov.lift()
        ov.update()                                        # the picture is on screen before anything changes
        self._rebuild_ui()
        try:                                               # the new look painted completely under the picture
            self.root.update_idletasks()
            self.root.update()
        except tk.TclError:
            pass
        ov.lift()
        ov_hwnd = 0
        if sys.platform == "win32":
            try:
                import ctypes
                ov_hwnd = ctypes.windll.user32.GetParent(ov.winfo_id()) or ov.winfo_id()
            except (OSError, AttributeError, tk.TclError):
                ov_hwnd = 0
        ms = 480
        t0 = [0.0]
        hires = sys.platform == "win32"
        if hires:   # 1 ms timers while it runs (Tk's after() otherwise waits in 15.6 ms steps: ~32 fps)
            try:
                import ctypes
                ctypes.windll.winmm.timeBeginPeriod(1)
            except (OSError, AttributeError):
                hires = False

        def finish():
            self._swiping = False
            if hires:
                try:
                    import ctypes
                    ctypes.windll.winmm.timeEndPeriod(1)
                except (OSError, AttributeError):
                    pass

        def ease(t: float) -> float:                       # smooth in and out: a calm, even swipe
            t = max(0.0, min(1.0, t))
            return t * t * (3 - 2 * t)

        def step():
            if not t0[0]:
                t0[0] = time.perf_counter()
            t = (time.perf_counter() - t0[0]) * 1000 / ms
            x = round(W * ease(t))
            try:
                if t >= 1 or x >= W - 1:
                    ov.destroy()
                    finish()
                    return
                if ov_hwnd:   # cut the visible part from the left: the picture itself never moves (no jitter)
                    import ctypes
                    rgn = ctypes.windll.gdi32.CreateRectRgn(x, 0, W, H)
                    ctypes.windll.user32.SetWindowRgn(ov_hwnd, rgn, True)   # the system owns rgn from here
                    cv.coords(line, x, 0, x + 2, H)
                else:
                    ov.geometry(f"{W - x}x{H}+{rx + x}+{ry}")
                    cv.coords(img, -x, 0)
                    cv.coords(line, 0, 0, 2, H)
                ov.update_idletasks()
            except tk.TclError:
                finish()
                return
            # the next frame on a fixed 60 Hz clock (not "16 ms after this one": no drift, no uneven steps)
            el = (time.perf_counter() - t0[0]) * 1000
            nxt = (int(el / 16.667) + 1) * 16.667
            self.root.after(max(1, int(nxt - el)), step)

        self.root.after(30, step)

    def _rebuild_ui(self) -> None:
        """Destroy and rebuild the main window's widgets in the current theme; every Tk variable (status, hints,
        options, progress text) and the log come back as they were.  Dialogs stay as they are."""
        self._store_settings()
        keep = {k: v.get() for k, v in vars(self).items() if isinstance(v, tk.Variable)}
        tab = self.seg.index
        nb = self.mods_panel.nb                            # Mods: Installed or Browse
        mods_page = nb.index("current") if nb is not None and nb.winfo_exists() else 0
        bar_mode = str(self.bar.cget("mode"))
        status = (self.status_lbl._text, getattr(self, "_status_colour", "good"))
        for w in self.root.winfo_children():
            if not isinstance(w, tk.Toplevel) and not getattr(w, "_curtain", False):
                w.destroy()
        self._apply_theme()
        self.root.configure(bg=COLORS["bg"])
        self._styles()
        self._build_ui()
        for k, val in keep.items():
            v = getattr(self, k, None)
            if isinstance(v, tk.Variable):
                try:
                    v.set(val)
                except tk.TclError:
                    pass
        self.refresh_status()
        self._refilter()
        self._paint_stages()
        self._describe_options()
        self._set_buttons()
        self.status_lbl.set(status[0], status[1], busy=self.task is not None and status[1] == "accent")
        self.bar.configure(mode=bar_mode)
        if bar_mode == "indeterminate" and self.task is not None:
            self.bar.start()
        self._set_bar(self._bar_target, instant=True)
        if tab:
            self.seg.select(tab, notify=False)
            self._show_panel(tab)
            if tab == 3 and mods_page and self.mods_panel.nb is not None:
                self.mods_panel.nb.select(mods_page)        # its tab-changed event opens the Browse page again

    def _animate(self) -> None:
        """33 ms UI tick: eased progress bar and the breathing 'now' boot chip (the widgets in ui_kit
        animate their own hover / press / slide)."""
        import math
        self._tick += 1
        anim = bool(self.settings.get("animations", True))
        ui.ANIM["on"] = anim
        if str(self.bar.cget("mode")) == "determinate":
            if anim:
                self._bar_value += (self._bar_target - self._bar_value) * 0.18
                if abs(self._bar_target - self._bar_value) < 0.5:
                    self._bar_value = self._bar_target
            else:
                self._bar_value = self._bar_target
            self.bar.configure(value=self._bar_value)
        if self.task is not None and self.task.name == "play" and "now" in self.chips.states:
            self.chips.pulse = (math.sin(self._tick / 5.0) + 1) / 2 if anim else 0.0
            self.chips.draw()
        if self._flash:
            _start, colour = self._flash
            self._flash = None
            self.hero.flash(colour)
            self.boot_card.flash(colour)
        self.root.after(33, self._animate)

    def _set_bar(self, value: float, instant: bool = False) -> None:
        self._bar_target = max(0.0, min(1000.0, value))
        if instant:
            self._bar_value = self._bar_target
            self.bar.configure(value=self._bar_value)

    def _bind_keys(self) -> None:
        self.root.bind("<F5>", lambda _e: self.task is None and self.update_info and self.on_update())
        self.root.bind("<F6>", lambda _e: self.task is None and self.exe.is_file() and self.on_play())
        self.root.bind("<Control-b>", lambda _e: self.task is None and self.on_build())
        self.root.bind("<Escape>", self._on_escape)
        self.root.bind("<F11>", lambda _e: self.toggle_fullscreen())
        self.root.bind("<Control-comma>", lambda _e: self.on_options())
        self.root.bind("<Control-l>", lambda _e: self.on_clear_log())
        for i, key in enumerate(("<Control-Key-1>", "<Control-Key-2>", "<Control-Key-3>", "<Control-Key-4>")):
            self.root.bind(key, lambda _e, i=i: self.seg.select(i))

    def toggle_fullscreen(self) -> None:
        """F11: the launcher fills its monitor (again: back to the window).  On Windows the frame is removed and the
        window stretched over the monitor in place - it is never hidden, so no close / open animation plays (Tk's
        own -fullscreen hides and re-shows the window)."""
        fs = getattr(self, "_fs", None)
        if sys.platform != "win32":
            try:
                self.root.attributes("-fullscreen", fs is None)
                self._fs = None if fs is not None else (0, (0, 0, 0, 0))
            except tk.TclError:
                pass
            return
        import ctypes
        import ctypes.wintypes as wt
        u = ctypes.windll.user32
        u.GetWindowLongW.restype = ctypes.c_long
        GWL_STYLE, WS_CAPTION, WS_THICKFRAME = -16, 0x00C00000, 0x00040000
        SWP = 0x0004 | 0x0200 | 0x0020                     # NOZORDER | NOOWNERZORDER | FRAMECHANGED
        try:
            hwnd = self._hwnd()
            if fs is None:                                  # into fullscreen
                style = u.GetWindowLongW(hwnd, GWL_STYLE)
                r = wt.RECT()
                u.GetWindowRect(hwnd, ctypes.byref(r))
                self._fs = (style, (r.left, r.top, r.right - r.left, r.bottom - r.top))

                class MI(ctypes.Structure):
                    _fields_ = [("cbSize", wt.DWORD), ("rcMonitor", wt.RECT), ("rcWork", wt.RECT),
                                ("dwFlags", wt.DWORD)]
                mi = MI(ctypes.sizeof(MI))
                u.GetMonitorInfoW(u.MonitorFromWindow(hwnd, 2), ctypes.byref(mi))
                m = mi.rcMonitor
                u.SetWindowLongW(hwnd, GWL_STYLE, ctypes.c_long(style & ~(WS_CAPTION | WS_THICKFRAME)))
                u.SetWindowPos(hwnd, 0, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP)
            else:                                           # back to the window it was
                style, (x, y, w, h) = fs
                self._fs = None
                u.SetWindowLongW(hwnd, GWL_STYLE, ctypes.c_long(style))
                u.SetWindowPos(hwnd, 0, x, y, w, h, SWP)
        except (OSError, AttributeError, tk.TclError):
            pass

    def _on_escape(self, _e=None) -> None:
        """Esc leaves fullscreen first; otherwise it stops the running task (as before)."""
        if getattr(self, "_fs", None) is not None:
            self.toggle_fullscreen()
            return
        if self.task is not None:
            self.on_stop()

    # -- styling (ttk parts: dialogs, entries, combo boxes, check boxes, tables) -------------
    def _styles(self) -> None:
        s = ttk.Style()
        s.theme_use("clam")
        c, t = COLORS, ui.T
        base = ui.F(10)
        s.configure(".", background=c["bg"], foreground=c["text"], font=base)
        s.configure("Card.TFrame", background=c["card"])
        s.configure("TFrame", background=c["bg"])
        s.configure("Card.TLabel", background=c["card"], foreground=c["text"], font=base)
        s.configure("Muted.TLabel", background=c["card"], foreground=c["muted"], font=ui.F(9))
        s.configure("Head.TLabel", background=c["card"], foreground=c["text"], font=ui.F(13, 600))
        s.configure("Title.TLabel", background=c["bg"], foreground=c["text"], font=ui.F(22, 700))
        s.configure("Hint.TLabel", background=c["card"], foreground=c["text"], font=ui.F(18, 700))
        # buttons in dialogs: secondary pill-like (flat parchment, blue when pressed / default)
        s.configure("TButton", background=t["parchment"], foreground=c["text"], padding=(14, 6), borderwidth=0,
                    focuscolor=t["parchment"], font=ui.F(10, 600), relief="flat")
        s.map("TButton", background=[("disabled", t["parchment"]), ("pressed", t["track"]), ("active", t["track"])],
              foreground=[("disabled", c["muted"])])
        for name in ("Big.TButton", "Play.TButton"):
            s.configure(name, background=t["primary"], foreground="white", font=ui.F(11, 600), padding=(18, 8),
                        borderwidth=0, focuscolor=t["primary"])
            s.map(name, background=[("disabled", t["parchment"]), ("active", t["primaryHover"])],
                  foreground=[("disabled", c["muted"])])
        s.configure("Stop.TButton", background=t["dangerSoft"], foreground=t["dangerText"], font=ui.F(11, 600),
                    padding=(18, 8), borderwidth=0)
        s.map("Stop.TButton", background=[("disabled", t["parchment"]), ("active", t["dangerHover"])],
              foreground=[("disabled", c["muted"])])
        s.configure("TCheckbutton", background=c["card"], foreground=c["text"], font=base,
                    indicatorbackground=c["card"], indicatorforeground=t["primary"])
        s.map("TCheckbutton", background=[("active", c["card"])],
              indicatorbackground=[("selected", t["primary"]), ("active", t["parchment"])],
              indicatorforeground=[("selected", "white")])
        s.configure("Horizontal.TProgressbar", troughcolor=t["track"], background=t["primary"],
                    borderwidth=0, thickness=6)
        s.configure("TCombobox", fieldbackground=t["parchment"], background=t["parchment"], foreground=c["text"],
                    arrowcolor=t["inkMuted80"], selectbackground=t["parchment"], selectforeground=c["text"],
                    bordercolor=t["hairline"], lightcolor=t["parchment"], darkcolor=t["parchment"], padding=4)
        s.map("TCombobox", fieldbackground=[("readonly", t["parchment"])], foreground=[("readonly", c["text"])],
              background=[("readonly", t["parchment"]), ("active", t["track"])],
              bordercolor=[("focus", t["primary"])])
        self.root.option_add("*TCombobox*Listbox.background", c["card"])
        self.root.option_add("*TCombobox*Listbox.foreground", c["text"])
        self.root.option_add("*TCombobox*Listbox.selectBackground", t["primary"])
        self.root.option_add("*TCombobox*Listbox.font", base)
        for sb in ("TScrollbar", "Vertical.TScrollbar", "Horizontal.TScrollbar"):
            s.configure(sb, background=t["track"], troughcolor=c["card"], arrowcolor=t["inkMuted48"],
                        bordercolor=c["card"], lightcolor=t["track"], darkcolor=t["track"], gripcount=0,
                        borderwidth=0, arrowsize=10)
            s.map(sb, background=[("active", t["hairline"])])
        s.configure("TEntry", fieldbackground=t["parchment"], foreground=c["text"], insertcolor=c["text"],
                    bordercolor=t["hairline"], lightcolor=t["parchment"], darkcolor=t["parchment"], padding=4)
        s.map("TEntry", bordercolor=[("focus", t["primary"])])
        s.configure("TNotebook", background=c["card"], borderwidth=0, tabmargins=(0, 0, 0, 8),
                    bordercolor=t["hairline"], lightcolor=c["card"], darkcolor=c["card"])
        s.configure("TNotebook.Tab", background=c["card"], foreground=c["muted"], padding=(14, 6), borderwidth=0,
                    font=ui.F(10, 600), bordercolor=c["card"], lightcolor=c["card"], darkcolor=c["card"],
                    focuscolor=c["card"])
        s.map("TNotebook.Tab", background=[("selected", t["parchment"]), ("active", t["pearl"])],
              foreground=[("selected", t["primary"]), ("active", c["text"])])
        s.configure("Treeview", background=c["card"], fieldbackground=c["card"], foreground=c["text"],
                    rowheight=26, borderwidth=0, font=base)
        s.configure("Treeview.Heading", background=t["parchment"], foreground=t["inkMuted80"], font=ui.F(9, 600),
                    borderwidth=0, relief="flat")
        s.map("Treeview", background=[("selected", t["primarySoft"])], foreground=[("selected", c["text"])])
        s.map("Treeview.Heading", background=[("active", t["track"])])
        s.configure("Treeview", bordercolor=t["hairline"], lightcolor=c["card"], darkcolor=c["card"])
        s.map("TNotebook.Tab", bordercolor=[("selected", t["hairline"]), ("!selected", c["card"])],
              lightcolor=[("selected", t["parchment"]), ("!selected", c["card"])])
        s.configure("Horizontal.TScale", troughcolor=t["track"], background=t["primary"], bordercolor=c["card"],
                    lightcolor=t["primary"], darkcolor=t["primary"], sliderthickness=14, borderwidth=0)
        s.map("Horizontal.TScale", background=[("active", t["primaryHover"])])

    def _card(self, parent, title: str, subtitle: str = "") -> tk.Frame:
        """A white rounded card in a panel; returns its body frame (ttk children use Card.* styles)."""
        card = ui.Card(parent, bg=COLORS["bg"])
        b = card.body
        tk.Label(b, text=title, font=ui.F(13, 600), bg=COLORS["card"], fg=COLORS["text"]).pack(anchor="w")
        if subtitle:
            tk.Label(b, text=subtitle, font=ui.F(9), bg=COLORS["card"], fg=COLORS["muted"], wraplength=420,
                     justify="left").pack(anchor="w", pady=(2, 8))
        b.card = card
        return b

    def _label(self, parent, var=None, text="", size=10, weight=400, muted=False, wrap=0, bg=None):
        lb = tk.Label(parent, textvariable=var, text=text, font=ui.F(size, weight), bg=bg or COLORS["card"],
                      fg=COLORS["muted"] if muted else COLORS["text"], justify="left", anchor="w",
                      wraplength=wrap)
        return lb

    # -- layout --------------------------------------------------------------
    def _build_ui(self) -> None:
        """The main window in the chosen UI theme (layout).  Every layout makes the widgets the logic uses:
        status_lbl, hero (hint, task, Play / Update / Stop, bar), seg (the four tabs), tab_row, panels."""
        layout = self.settings.get("ui_theme")
        if layout in ("Sidebar", "Journal"):
            self._ui_sidebar(journal=layout == "Journal")
        elif layout == "Hero":
            self._ui_hero()
        else:
            self._ui_classic()

    def _status(self, parent, bg: str, uninstall: bool = True) -> tk.Frame:
        """The status pill, and Uninstall (red) right under it."""
        self.status_var = tk.StringVar(value="Ready")
        col = tk.Frame(parent, bg=bg)
        self.status_lbl = ui.StatusPill(col, bg=bg)
        self.status_lbl.pack(anchor="e")
        if uninstall:
            ui.PillButton(col, "Uninstall", lambda: self.on_uninstall(self.root), kind="dangerFill", size="sm",
                          bg=bg).pack(anchor="e", pady=(ui.SPACE["xs"], 0))
        self.status_lbl.set("Ready", "good")
        return col

    def _look_buttons(self, parent, bg: str) -> None:
        """Right to left after the status: settings (gear), light / dark switch."""
        P = ui.SPACE
        dark = self.settings.get("theme") == "Dark"
        ui.PillButton(parent, "⚙", self.on_options, kind="secondary", size="sm", width=40,
                      bg=bg).pack(side="right", anchor="n", pady=(7, 0), padx=(0, P["sm"]))
        ui.PillButton(parent, "☀  Light" if dark else "☾  Dark", self.toggle_theme, kind="secondary", size="sm",
                      bg=bg).pack(side="right", anchor="n", pady=(7, 0), padx=(0, P["xs"]))

    def _hero_card(self, page, fill: str | None = None, hint_font=None, pad: int | None = None,
                   above=None) -> None:
        """self.hero: what to do next, the big actions, progress.  above(body, bg) adds lines on top."""
        c, P = COLORS, ui.SPACE
        self.hero = ui.Card(page, bg=c["bg"], pad=pad or P["xl"], radius=ui.RADIUS["xl"], fill=fill)
        self.hero.pack(fill="x", pady=(P["lg"], 0))
        h, bg = self.hero.body, fill or c["card"]
        if above:
            above(h, bg)
        row = tk.Frame(h, bg=bg)
        row.pack(fill="x")
        left = tk.Frame(row, bg=bg)
        left.pack(side="left", fill="x", expand=True)
        self.hint_var = tk.StringVar()
        tk.Label(left, textvariable=self.hint_var, font=hint_font or ui.F(18, 700), bg=bg, fg=c["text"],
                 anchor="w").pack(anchor="w")
        self.task_var = tk.StringVar(value="Nothing running")
        self._label(left, self.task_var, size=10, muted=True, bg=bg).pack(anchor="w", pady=(2, 0))
        btns = tk.Frame(row, bg=bg)
        btns.pack(side="right")
        self.btn_play = ui.PillButton(btns, "Play", self.on_play, kind="primary", size="lg", bg=bg)
        self.btn_play.pack(side="left")
        # shown only when GitHub has a newer release (updater.py): "Update launcher" / "Update & rebuild" / ...
        self.btn_update = ui.PillButton(btns, "Update", self.on_update, kind="secondary", size="lg", bg=bg)
        self.update_info: dict | None = None
        self.btn_stop = ui.PillButton(btns, "Stop", self.on_stop, kind="danger", size="lg", bg=bg)
        self.btn_stop.pack(side="left", padx=(P["sm"], 0))
        self.btn_stop.configure(state="disabled")
        self.bar = ui.PillBar(h, maximum=1000, bg=bg)
        self.bar.pack(fill="x", pady=(P["lg"], P["sm"]))
        foot = tk.Frame(h, bg=bg)
        foot.pack(fill="x")
        self.detail_var = tk.StringVar()
        self._label(foot, self.detail_var, size=9, muted=True, bg=bg).pack(side="left")
        self._label(foot, text="F5 Update (when there is one)  ·  F6 Play  ·  Esc Stop  ·  F11 Fullscreen  ·  Ctrl+1…4 tabs",
                    size=9, muted=True, bg=bg).pack(side="right")

    def _panels(self, page, gap: int = 0) -> None:
        """The four tab panels (self.tab_row must exist: the Build tab puts its switch on it) and the footer."""
        c, P = COLORS, ui.SPACE
        holder = tk.Frame(page, bg=c["bg"])
        holder.pack(fill="both", expand=True, pady=(gap, 0))
        self.panels = [tk.Frame(holder, bg=c["bg"]) for _ in range(4)]
        self._build_overview(self.panels[0])
        self._build_build(self.panels[1])
        self._build_log(self.panels[2])
        # Mods tab (launcher/mods_ui.py): built when first shown, only with working ExeFS + RomFS
        self.mods_panel = mods_ui.ModsPanel(self.panels[3], self.root_dir, self.exe, COLORS,
                                            lambda: game_files_check(self.root_dir), exefs=_resolve_exefs)
        self.panels[0].place(x=0, y=0, relwidth=1, relheight=1)
        self.footer_var = tk.StringVar()
        tk.Label(page, textvariable=self.footer_var, font=ui.F(9), bg=c["bg"], fg=c["muted"],
                 anchor="w").pack(fill="x", pady=(P["sm"], 0))

    def _ui_classic(self) -> None:
        """Header, the Play card, a segmented tab switch, the panels."""
        c, P = COLORS, ui.SPACE
        page = tk.Frame(self.root, bg=c["bg"])
        page.pack(fill="both", expand=True, padx=P["xxl"], pady=(P["xl"], P["base"]))
        top = tk.Frame(page, bg=c["bg"])
        top.pack(fill="x")
        mark = self._logo(top, 64, c["bg"])
        if mark:
            mark.pack(side="left", padx=(0, P["md"]))
        titles = tk.Frame(top, bg=c["bg"])
        titles.pack(side="left")
        tk.Label(titles, text="LodeStar", font=ui.F(24, 700), bg=c["bg"], fg=c["text"]).pack(anchor="w")
        tk.Label(titles, text="Native PC build of Pokémon Legends: Arceus  ·  by Kimo", font=ui.F(10), bg=c["bg"],
                 fg=c["muted"]).pack(anchor="w")
        self._status(top, c["bg"]).pack(side="right", anchor="n", pady=(6, 0))
        self._look_buttons(top, c["bg"])
        self._hero_card(page)
        self.tab_row = tk.Frame(page, bg=c["bg"])
        self.tab_row.pack(fill="x", pady=(P["lg"], P["md"]))
        self.seg = ui.Segmented(self.tab_row, ["Overview", "Build", "Log", "Mods"], self._show_panel, bg=c["bg"],
                                width=480)
        self.seg.pack()
        self._panels(page)

    def _ui_hero(self) -> None:
        """A slim top bar, then a big tinted Play banner; the tabs on the right above the panels."""
        c, P = COLORS, ui.SPACE
        page = tk.Frame(self.root, bg=c["bg"])
        page.pack(fill="both", expand=True, padx=P["xxl"], pady=(P["lg"], P["base"]))
        top = tk.Frame(page, bg=c["bg"])
        top.pack(fill="x")
        mark = self._logo(top, 32, c["bg"])
        if mark:
            mark.pack(side="left", padx=(0, P["sm"]), anchor="n", pady=(4, 0))
        tk.Label(top, text="LodeStar", font=ui.F(15, 700), bg=c["bg"], fg=c["text"]).pack(side="left", anchor="n",
                                                                                          pady=(6, 0))
        tk.Label(top, text=f"  {updater.current_version(self.root_dir)}  ·  by Kimo", font=ui.F(10), bg=c["bg"],
                 fg=c["muted"]).pack(side="left", anchor="n", pady=(10, 0))
        self._status(top, c["bg"]).pack(side="right", anchor="n", pady=(6, 0))
        self._look_buttons(top, c["bg"])

        def tagline(h, bg):
            tk.Label(h, text="NATIVE PC BUILD OF POKÉMON LEGENDS: ARCEUS", font=ui.F(9, 700), bg=bg,
                     fg=ui.T["goldText"]).pack(anchor="w", pady=(0, P["xs"]))
        self._hero_card(page, fill=ui.mix(c["card"], c["accent"], 0.10), hint_font=ui.F(30, 700), pad=P["xxl"],
                        above=tagline)
        self.tab_row = tk.Frame(page, bg=c["bg"])
        self.tab_row.pack(fill="x", pady=(P["lg"], P["md"]))
        self.seg = ui.Segmented(self.tab_row, ["Overview", "Build", "Log", "Mods"], self._show_panel, bg=c["bg"],
                                width=400)
        self.seg.pack(side="right")
        self._panels(page)

    def _ui_sidebar(self, journal: bool = False) -> None:
        """Sidebar: the tabs and the quick actions in a column on the left.  Journal: the same column as a field
        journal (serif menu with a gold marker, gold rules)."""
        c, P, t = COLORS, ui.SPACE, ui.T
        card = c["card"]
        side = tk.Frame(self.root, bg=card, width=290 if journal else 240)
        side.pack(side="left", fill="y")
        side.pack_propagate(False)
        tk.Frame(self.root, bg=t["gold"] if journal else c["border"], width=1).pack(side="left", fill="y")
        inner = tk.Frame(side, bg=card)
        inner.pack(fill="both", expand=True, padx=P["lg"], pady=(P["xl"], P["lg"]))
        head = tk.Frame(inner, bg=card)
        head.pack(fill="x")
        mark = self._logo(head, 48 if journal else 40, card)
        if mark:
            mark.pack(side="left", padx=(0, P["md"]))
        titles = tk.Frame(head, bg=card)
        titles.pack(side="left")
        tk.Label(titles, text="LodeStar", font=ui.H(22) if journal else ui.F(18, 700), bg=card,
                 fg=c["text"]).pack(anchor="w")
        tk.Label(titles, text=f"{updater.current_version(self.root_dir)}  ·  by Kimo",
                 font=ui.H(10, False) if journal else ui.F(9), bg=card, fg=c["muted"]).pack(anchor="w")

        def heading(text: str, top: int) -> None:
            if journal:
                tk.Frame(inner, bg=t["gold"], height=1).pack(fill="x", pady=(top, P["sm"]))
            else:
                tk.Label(inner, text=text, font=ui.F(9, 700), bg=card, fg=t["goldText"], anchor="w",
                         padx=P["md"]).pack(fill="x", pady=(top, P["xs"]))
        heading("LAUNCHER", P["xl"])
        self.seg = ui.NavList(inner, ["Overview", "Build", "Log", "Mods"], self._show_panel, bg=card,
                              serif=journal)
        self.seg.pack(fill="x")
        heading("GAME", P["lg"])
        for text, cmd in (("Saves & cheats", self.on_saves), ("Controls", self.on_controls),
                          ("Options", self.on_options), ("History", self.on_history)):
            lb = tk.Label(inner, text=("    " if journal else "") + text, font=ui.H(13, False) if journal else ui.F(11),
                          bg=card, fg=c["text"], anchor="w", padx=P["md"], pady=P["xs"] + 2, cursor="hand2")
            lb.pack(fill="x")
            lb.bind("<ButtonRelease-1>", lambda _e, cmd=cmd: cmd())
        bottom = tk.Frame(inner, bg=card)
        bottom.pack(side="bottom", fill="x")
        dark = self.settings.get("theme") == "Dark"
        ui.PillButton(bottom, "☀  Light" if dark else "☾  Dark", self.toggle_theme, kind="secondary", size="sm",
                      bg=card).pack(side="left")
        ui.PillButton(bottom, "Uninstall", lambda: self.on_uninstall(self.root), kind="dangerFill", size="sm",
                      bg=card).pack(side="right")

        page = tk.Frame(self.root, bg=c["bg"])
        page.pack(side="left", fill="both", expand=True, padx=P["xxl"], pady=(P["xl"], P["base"]))
        self.tab_row = tk.Frame(page, bg=c["bg"])                 # the status; the Build tab's switch on the left
        self.tab_row.pack(fill="x")
        self._status(self.tab_row, c["bg"], uninstall=False).pack(side="right")
        tk.Frame(self.tab_row, bg=c["bg"], height=32).pack(side="left")
        self._hero_card(page, hint_font=ui.H(22) if journal else None)
        self._panels(page, gap=P["md"])

    def _show_panel(self, i: int) -> None:
        for k, p in enumerate(self.panels):
            if k != i:
                p.place_forget()
        self.panels[i].place(x=0, y=14, relwidth=1, relheight=1)
        ui.slide_in(self.panels[i])
        if i == 1:                                     # the Build tab's Easy / Advanced switch, on the tab row
            self.build_seg.place(in_=self.tab_row, x=0, rely=0.5, anchor="w")
        else:
            self.build_seg.place_forget()
        self.settings["tab"] = i
        if i == 3:
            self.mods_panel.show()

    def _build_overview(self, panel: tk.Frame) -> None:
        c, P = COLORS, ui.SPACE
        # quick actions
        tiles = tk.Frame(panel, bg=c["bg"])
        tiles.pack(fill="x")
        for i, (icon, title, sub, cmd) in enumerate((
                ("💾", "Saves & cheats", "Import, export, edit your save", self.on_saves),
                ("🎮", "Controls", "Keyboard, mouse and controller", self.on_controls),
                ("⚙", "Options", "Frame rate, window, CPU, debugging", self.on_options),
                ("🕘", "History", "Earlier runs and how far they got", self.on_history))):
            tile = ui.Tile(tiles, icon, title, sub, cmd)
            tile.grid(row=0, column=i, sticky="nsew", padx=(0 if i == 0 else P["md"], 0))
            tiles.columnconfigure(i, weight=1, uniform="tile")
        # boot progress + last result
        self.boot_card = ui.Card(panel, bg=c["bg"])
        self.boot_card.pack(fill="x", pady=(P["md"], 0))
        b = self.boot_card.body
        head = tk.Frame(b, bg=c["card"])
        head.pack(fill="x")
        tk.Label(head, text="Boot progress", font=ui.F(13, 600), bg=c["card"], fg=c["text"]).pack(side="left")
        self.boot_var = tk.StringVar(value="")
        self._label(head, self.boot_var, size=9, muted=True).pack(side="right")
        self.chips = ui.ChipRow(b, [name for name, _m in BOOT_STAGES], bg=c["card"])
        self.chips.pack(fill="x", pady=(P["md"], P["sm"]))
        self.stage_chips = self.chips.names            # (kept for older callers)
        self.tracker = BootTracker()
        self.result_var = tk.StringVar(value="No run yet.")
        self._label(b, self.result_var, size=10, wrap=900).pack(anchor="w")
        # options summary
        self.var_dispatch = tk.StringVar(value=self.settings["max_dispatch"])
        self.var_watchdog = tk.StringVar(value=self.settings["watchdog"])
        self.var_debug = tk.BooleanVar(value=self.settings["debug"])
        self.var_trace = tk.BooleanVar(value=self.settings["trace"])
        self.var_profile = tk.BooleanVar(value=self.settings["profile"])
        self.var_jobs = tk.StringVar(value=self.settings["jobs"])
        self.var_big_jobs = tk.StringVar(value=self.settings["big_jobs"])
        self.opts_var = tk.StringVar()
        self._label(panel, self.opts_var, size=9, muted=True, bg=c["bg"]).pack(anchor="w", pady=(P["md"], 0))
        self._paint_stages()
        self._describe_options()
        self._build_news_card(panel)                   # last: on a small window it is what gives way

    # -- what's new (news.py: CHANGELOG.md) ------------------------------------
    def _build_news_card(self, panel: tk.Frame) -> None:
        """A short card: the installed version's first change, and "All changes"."""
        c, P = COLORS, ui.SPACE
        secs = news.load(self.root_dir)
        ver = updater.current_version(self.root_dir)
        sec = news.of_version(secs, ver) or (secs[0] if secs else None)
        if not sec:
            return
        card = ui.Card(panel, bg=c["bg"])
        card.pack(fill="x", pady=(P["md"], 0))
        b = card.body
        row = tk.Frame(b, bg=c["card"])
        row.pack(fill="x")
        ui.PillButton(row, "All changes", lambda: self.on_news(), kind="secondary", size="sm",   # first: never squeezed
                      bg=c["card"]).pack(side="right", anchor="n")
        left = tk.Frame(row, bg=c["card"])
        left.pack(side="left", fill="x", expand=True)
        when = f"  ·  {sec['date']}" if sec["date"] else ""
        tk.Label(left, text=f"What's new in {sec['version']}{when}", font=ui.F(13, 600), bg=c["card"],
                 fg=c["text"], anchor="w").pack(anchor="w")
        lines = [news.plain(t) for k, t in news.items(sec["body"]) if k == "item"][:1]
        for t in lines:
            t = t if len(t) <= 130 else t[:127].rstrip() + "…"
            self._label(left, text="•  " + t, size=9, muted=True).pack(anchor="w", pady=(2, 0))

    def _news_at_start(self) -> None:
        """After an update: the news since the version last seen, once.  First start: only remembered."""
        ver = updater.current_version(self.root_dir)
        seen = self.settings.get("news_seen")
        if seen == ver:
            return
        new = news.unseen(news.load(self.root_dir), ver, seen)
        self.settings["news_seen"] = ver
        _save_settings(self.settings)
        if new:
            self.on_news(new, title=f"LodeStar {ver} is here")

    def on_news(self, secs: list[dict] | None = None, title: str = "What's new") -> None:
        """A window with the changes: secs (default: every release in CHANGELOG.md), newest first."""
        c, P = COLORS, ui.SPACE
        secs = secs if secs is not None else news.load(self.root_dir)
        win = tk.Toplevel(self.root)
        win.title(title)
        win.configure(bg=c["card"])
        win.transient(self.root)
        win.geometry("760x620")
        win.minsize(520, 360)
        outer = tk.Frame(win, bg=c["card"], padx=18, pady=14)
        outer.pack(fill="both", expand=True)
        tk.Label(outer, text=title, font=ui.F(18, 700), bg=c["card"], fg=c["text"], anchor="w").pack(anchor="w")
        foot = tk.Frame(outer, bg=c["card"])
        foot.pack(side="bottom", fill="x", pady=(P["md"], 0))
        if len(secs) < len(news.load(self.root_dir)):
            ui.PillButton(foot, "Every release", lambda: (win.destroy(), self.on_news()), kind="secondary",
                          size="sm", bg=c["card"]).pack(side="left")
        ui.PillButton(foot, "Close", win.destroy, kind="primary", size="sm", bg=c["card"]).pack(side="right")
        box = tk.Frame(outer, bg=c["card"])
        box.pack(fill="both", expand=True, pady=(P["sm"], 0))
        txt = tk.Text(box, wrap="word", bd=0, highlightthickness=0, bg=c["card"], fg=c["text"], font=ui.F(10),
                      padx=4, pady=4, cursor="arrow", spacing1=2, spacing3=2)
        sb = ttk.Scrollbar(box, orient="vertical", command=txt.yview)
        txt.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        txt.pack(side="left", fill="both", expand=True)
        txt.tag_configure("ver", font=ui.F(14, 700), spacing1=14, spacing3=4)
        txt.tag_configure("date", font=ui.F(9), foreground=c["muted"])
        txt.tag_configure("head", font=ui.F(10, 700), spacing1=8)
        txt.tag_configure("item", lmargin1=8, lmargin2=26)
        txt.tag_configure("text", foreground=c["muted"])
        txt.tag_configure("first", spacing1=2)
        for i, sec in enumerate(secs):
            txt.insert("end", sec["version"], ("ver", "first") if i == 0 else "ver")
            if sec["date"]:
                txt.insert("end", "   " + sec["date"], ("ver", "date"))
            txt.insert("end", "\n")
            for kind, t in news.items(sec["body"]):
                t = news.plain(t)
                if kind == "item":
                    txt.insert("end", "•   " + t + "\n", "item")
                else:
                    txt.insert("end", t + "\n", kind)
        if not secs:
            txt.insert("end", "CHANGELOG.md was not found.", "text")
        txt.configure(state="disabled")
        txt.bind("<MouseWheel>", lambda e: (txt.yview_scroll(int(-e.delta / 120), "units"), "break")[1])
        win.bind("<Escape>", lambda e: win.destroy())
        win.focus_set()

    def _build_build(self, panel: tk.Frame) -> None:
        """The Build tab: Easy (one button that does whatever is missing) and Advanced (every step by hand)."""
        c, P = COLORS, ui.SPACE
        self.build_seg = ui.Segmented(self.tab_row, ["Quick build", "Advanced"], self._show_build_view,
                                      bg=c["bg"], width=250, height=30)            # placed on the tab row by _show_panel
        holder = tk.Frame(panel, bg=c["bg"])
        holder.pack(fill="both", expand=True)
        self.build_views = [tk.Frame(holder, bg=c["bg"]) for _ in range(2)]
        self._build_easy(self.build_views[0])
        self._build_advanced(self.build_views[1])
        view = 1 if self.settings.get("build_view") == "advanced" else 0
        self.build_seg.select(view, notify=False)
        self._show_build_view(view, slide=False)

    def _show_build_view(self, i: int, slide: bool = True) -> None:
        for k, v in enumerate(self.build_views):
            if k != i:
                v.place_forget()
        self.build_views[i].place(x=0, y=14 if slide else 0, relwidth=1, relheight=1)
        if slide:
            ui.slide_in(self.build_views[i])
        self.settings["build_view"] = "advanced" if i == 1 else "easy"

    def _build_easy(self, panel: tk.Frame) -> None:
        """Quick build: the Build icon, one line saying what is left, one button (it opens build_window.py)."""
        c, P = COLORS, ui.SPACE
        card = ui.Card(panel, bg=c["bg"], pad=P["xxl"], radius=ui.RADIUS["xl"])
        card.pack(fill="x")
        b = card.body
        theme = "dark" if self.settings.get("theme") == "Dark" else "paper"
        try:
            self._build_icon = tk.PhotoImage(file=str(Path(__file__).resolve().parent / "assets" / "icons" /
                                                      f"build_{theme}.png"))
            tk.Label(b, image=self._build_icon, bg=c["card"]).pack(pady=(P["sm"], P["lg"]))
        except tk.TclError:
            self._build_icon = None
        self.easy_note_var = tk.StringVar(value="")
        tk.Label(b, textvariable=self.easy_note_var, font=ui.F(12), bg=c["card"], fg=c["muted"]).pack()
        self.btn_easy = ui.PillButton(b, "Build", self.on_easy_build, kind="primary", size="lg", width=260)
        self.btn_easy.pack(pady=(P["lg"], P["sm"]))

    def _build_advanced(self, panel: tk.Frame) -> None:
        c, P = COLORS, ui.SPACE
        grid = tk.Frame(panel, bg=c["bg"])
        grid.pack(fill="both", expand=True)
        for k in (0, 1):
            grid.columnconfigure(k, weight=1, uniform="col")

        def place(body, r, col):
            body.card.grid(row=r, column=col, sticky="new", padx=(0 if col == 0 else P["md"], 0),
                           pady=(0 if r == 0 else P["md"], 0))

        def btn_row(body):
            f = tk.Frame(body, bg=c["card"])
            f.pack(anchor="w", pady=(P["md"], 0))
            return f

        b = self._card(grid, "Game files", "Your extracted ExeFS (code) and RomFS (assets).")
        place(b, 0, 0)
        self.files_var = tk.StringVar()
        self._label(b, self.files_var, size=10).pack(anchor="w")
        f = btn_row(b)
        ui.PillButton(f, "Change ExeFS…", self.on_select_exefs, kind="secondary", size="sm").pack(side="left")
        ui.PillButton(f, "Change RomFS…", self.on_select_romfs, kind="secondary", size="sm").pack(side="left", padx=6)
        ui.PillButton(f, "Import game files…", self.on_import_dump, kind="primary", size="sm").pack(side="left", padx=6)

        b = self._card(grid, "Recompile", "Translate the game's ARM code to C. Only needed after recompiler "
                       "changes (about 10 minutes).")
        place(b, 0, 1)
        self.gen_var = tk.StringVar()
        self._label(b, self.gen_var, size=10).pack(anchor="w")
        f = btn_row(b)
        self.btn_recompile = ui.PillButton(f, "Recompile", self.on_recompile, kind="secondary", size="sm")
        self.btn_recompile.pack(side="left")
        # developer tools, on the same row so the Advanced view still fits the window
        tk.Label(f, text="Developer", font=ui.F(9, 600), bg=c["card"], fg=c["muted"]).pack(side="left",
                                                                                           padx=(P["xl"], 0))
        ui.PillButton(f, "Run tests", self.on_tests, kind="ghost", size="sm").pack(side="left", padx=6)
        ui.PillButton(f, "Test frame", self.on_test_frame, kind="ghost", size="sm").pack(side="left")

        b = self._card(grid, "Build", "Compile the C code into the game (LodeStar Game.exe). Only changed files are rebuilt.")
        place(b, 1, 0)
        self.exe_var = tk.StringVar()
        self._label(b, self.exe_var, size=10).pack(anchor="w")
        self.xlate_var = tk.StringVar()
        self._label(b, self.xlate_var, size=9, muted=True, wrap=420).pack(anchor="w", pady=(4, 0))
        f = btn_row(b)
        self.btn_build = ui.PillButton(f, "Build", self.on_build, kind="primary", size="sm")
        self.btn_build.pack(side="left")
        self.btn_clean = ui.PillButton(f, "Clean rebuild", self.on_clean_build, kind="secondary", size="sm")
        self.btn_clean.pack(side="left", padx=6)
        self.btn_xlate = ui.PillButton(f, "Shader translator", self.on_build_xlate, kind="ghost", size="sm")
        self.btn_xlate.pack(side="left")
        self.btn_speed = ui.PillButton(f, "Speed profile", self.on_speed_profile, kind="ghost", size="sm")
        self.btn_speed.pack(side="left", padx=(6, 0))
        self.var_fast = tk.BooleanVar(value=self.settings["fast_build"])
        ttk.Checkbutton(b, text="Fast build (unoptimised, the game runs slower)", variable=self.var_fast,
                        command=self._store_settings).pack(anchor="w", pady=(P["sm"], 0))

        b = self._card(grid, "Shaders", "Prepare the game's shaders before playing, so they do not stutter the "
                       "first time they appear. Stop cancels safely.")
        place(b, 1, 1)
        self.shader_var = tk.StringVar()
        self._label(b, self.shader_var, size=10, wrap=420).pack(anchor="w")
        f = btn_row(b)
        self.btn_shaders = ui.PillButton(f, "Build Shaders", self.on_shaders, kind="secondary", size="sm",
                                         width=150)
        self.btn_shaders.pack(side="left")
        self.var_prewarm = tk.BooleanVar(value=bool(self.settings.get("pipe_prewarm", False)))
        ttk.Checkbutton(b, text="Prewarm recorded pipelines at game start (experimental)",
                        variable=self.var_prewarm, command=self._store_prewarm).pack(anchor="w", pady=(P["sm"], 0))



    def _build_log(self, panel: tk.Frame) -> None:
        c, t, P = COLORS, ui.T, ui.SPACE
        card = ui.Card(panel, bg=c["bg"], pad=P["base"])
        card.pack(fill="both", expand=True)
        card.unbind("<Configure>")
        card.body.unbind("<Configure>")
        card._auto = False                          # this one fills the panel instead

        def relayout(_e=None):                      # fill the panel (not the body's natural height)
            w, h = card.winfo_width(), card.winfo_height()
            card.itemconfigure(card._win, width=max(1, w - 2 * card._pad), height=max(1, h - 2 * card._pad))
            card._layout()
        card.bind("<Configure>", relayout)
        b = card.body
        head = tk.Frame(b, bg=c["card"])
        head.pack(fill="x")
        tk.Label(head, text="Log", font=ui.F(13, 600), bg=c["card"], fg=c["text"]).pack(side="left")
        self.var_filter = tk.StringVar(value=self.settings["log_filter"])
        flt = ttk.Combobox(head, textvariable=self.var_filter, state="readonly", width=12,
                           values=("Important", "Errors", "Graphics", "Everything"))
        flt.pack(side="left", padx=P["md"])
        flt.bind("<<ComboboxSelected>>", lambda _e: self._refilter())
        for text, cmd in (("Open build folder", self.on_open_build), ("Open log file", self.on_open_log),
                          ("Copy errors", self.on_copy_errors), ("Clear", self.on_clear_log)):
            ui.PillButton(head, text, cmd, kind="ghost", size="sm").pack(side="right", padx=(4, 0))
        holder = tk.Frame(b, bg=c["card"])
        holder.pack(fill="both", expand=True, pady=(P["sm"], 0))
        self.log_box = tk.Text(holder, bg=t["pearl"], fg=c["text"], insertbackground=c["text"],
                               font=("Consolas", 9), relief="flat", wrap="none", state="disabled",
                               borderwidth=0, padx=10, pady=8, highlightthickness=1,
                               highlightbackground=t["dividerSoft"], selectbackground=t["primarySoft"],
                               selectforeground=c["text"])
        ysb = ttk.Scrollbar(holder, orient="vertical", command=self.log_box.yview)
        xsb = ttk.Scrollbar(holder, orient="horizontal", command=self.log_box.xview)
        self.log_box.configure(yscrollcommand=ysb.set, xscrollcommand=xsb.set)
        ysb.pack(side="right", fill="y")
        xsb.pack(side="bottom", fill="x")
        self.log_box.pack(side="left", fill="both", expand=True)
        for tag in ("error", "warn", "gfx", "good"):
            self.log_box.tag_config(tag, foreground=c[tag])
        self.log_box.tag_config("info", foreground=c["text"])
        self.log_box.tag_config("system", foreground=c["muted"])

    def _paint_stages(self) -> None:
        running = self.task is not None and self.task.name == "play"
        nxt = next((i for i, r in enumerate(self.tracker.reached) if not r), None)
        last = max((i for i, r in enumerate(self.tracker.reached) if r), default=-1)
        states = []
        for i in range(len(self.chips.names)):
            if self.tracker.reached[i]:
                states.append("done")
            elif running and i == last + 1:
                states.append("now")
            elif not running and nxt is not None and i == last + 1 and last >= 0:
                states.append("stopped")
            else:
                states.append("idle")
        if states != self.chips.states:
            self.chips.states = states
            self.chips.draw()
        extra = []
        if self.tracker.services:
            extra.append(f"{len(self.tracker.services)} services")
        if self.tracker.calls:
            extra.append(f"{self.tracker.calls:,} calls")
        self.boot_var.set(("Furthest: " + self.tracker.furthest) +
                          ("  ·  " + ", ".join(extra) if extra else ""))

    def _describe_options(self) -> None:
        parts = []
        d = self.var_dispatch.get().strip()
        if d not in ("", "0"):
            parts.append(f"stops after {d} calls")
        w = self.var_watchdog.get().strip()
        if w not in ("", "0"):
            parts.append(f"watchdog {w}s")
        for flag, name in ((self.var_debug, "debug log"), (self.var_trace, "call trace"),
                           (self.var_profile, "profiling")):
            if flag.get():
                parts.append(name)
        st = self.settings
        win = "fullscreen" if st.get("fullscreen") else st.get("window_size", "1280x720")
        for key, name in (("ipc_log", "IPC log"), ("romfs_log", "file log")):
            if st.get(key):
                parts.append(name)
        if st.get("peek"):
            parts.append("peek")
        if st.get("watch"):
            parts.append("watch")
        self.opts_var.set(f"Window: {win}   ·   Options: " +
                          (", ".join(parts) if parts else "default (runs until closed)"))

    def on_options(self) -> None:
        """Tabbed settings: Game, Debugging, Build, Launcher, Releases."""
        c = COLORS
        win = tk.Toplevel(self.root)
        win.title("Options")
        ui.window_icon(win, "options")
        win.configure(bg=c["card"])
        win.transient(self.root)
        win.resizable(False, False)
        outer = ttk.Frame(win, style="Card.TFrame", padding=14)
        outer.pack(fill="both", expand=True)
        ttk.Label(outer, text="Options", style="Head.TLabel").pack(anchor="w", pady=(0, 8))
        nb = ttk.Notebook(outer)
        nb.pack(fill="both", expand=True)
        st = self.settings
        local = {
            "window_size": tk.StringVar(value=st.get("window_size", "1280x720")),
            "fullscreen": tk.BooleanVar(value=bool(st.get("fullscreen"))),
            "fps_overlay": tk.StringVar(value=perf_overlay_choice(st.get("fps_overlay", "FPS"))),
            "gpu": tk.StringVar(value=st.get("gpu", "vulkan")),
            "cpu_mode": tk.StringVar(value=st.get("cpu_mode", "multi")),
            "fps": tk.StringVar(value=str(st.get("fps", "30"))),
            "render_res": tk.StringVar(value=str(st.get("render_res", RENDER_RES_CHOICES[0]))),
            "draw_distance": tk.StringVar(value=str(st.get("draw_distance", DRAW_DISTANCE_CHOICES[0]))),
            "detail_distance": tk.StringVar(value=str(st.get("detail_distance", DRAW_DISTANCE_CHOICES[0]))),
            "shadow_quality": tk.StringVar(value=str(st.get("shadow_quality", SHADOW_CHOICES[0]))),
            "anisotropy": tk.StringVar(value=str(st.get("anisotropy", "16x"))),
            "res_scale": tk.StringVar(value=str(st.get("res_scale", "Original"))),
            "upscaler": tk.StringVar(value=str(st.get("upscaler", "FSR 1"))),
            "dlaa": tk.StringVar(value=str(st.get("dlaa", "Off"))),
            "sharpness": tk.StringVar(value=str(st.get("sharpness", "50"))),
            "colors": tk.StringVar(value=str(st.get("colors", "Original"))),
            "vsync": tk.StringVar(value=str(st.get("vsync", "On"))),
            "npc_distance": tk.StringVar(value=str(st.get("npc_distance", NPC_DISTANCE_CHOICES[0]))),
            "frame_gen": tk.StringVar(value=str(st.get("frame_gen", FRAMEGEN_CHOICES[0]))),
            "cpu_cores": tk.StringVar(value=str(st.get("cpu_cores", "auto"))),
            "ipc_log": tk.BooleanVar(value=bool(st.get("ipc_log"))),
            "romfs_log": tk.BooleanVar(value=bool(st.get("romfs_log"))),
            "oq_force": tk.BooleanVar(value=bool(st.get("oq_force"))),
            "peek": tk.StringVar(value=st.get("peek", "")),
            "watch": tk.StringVar(value=st.get("watch", "")),
            "audio_on": tk.BooleanVar(value=bool(st.get("audio_on", True))),
            "audio_volume": tk.IntVar(value=int(float(st.get("audio_volume", 100) or 0))),
            "mp_mode": tk.StringVar(value=str(st.get("mp_mode", "Off"))),
            "mp_address": tk.StringVar(value=str(st.get("mp_address", ""))),
            "mp_port": tk.StringVar(value=str(st.get("mp_port", MP_PORT))),
            "mp_name": tk.StringVar(value=str(st.get("mp_name", ""))),
            "theme": tk.StringVar(value=str(st.get("theme", THEMES[0]))),
            "color_theme": tk.StringVar(value=str(st.get("color_theme", COLOR_THEMES[0]))),
            "ui_theme": tk.StringVar(value=str(st.get("ui_theme", UI_THEMES[0]))),
            "animations": tk.BooleanVar(value=bool(st.get("animations", True))),
            "autoscroll": tk.BooleanVar(value=bool(st.get("autoscroll", True))),
            "confirm_recompile": tk.BooleanVar(value=bool(st.get("confirm_recompile", True))),
            "check_updates": tk.BooleanVar(value=bool(st.get("check_updates", True))),
            "max_log_lines": tk.StringVar(value=str(st.get("max_log_lines", "20000"))),
            "keep_logs": tk.StringVar(value=str(st.get("keep_logs", "60"))),
        }

        look_keys = ("theme", "color_theme", "ui_theme")
        old_look = {k: st.get(k) for k in look_keys}

        def tab(title: str) -> ttk.Frame:
            """A tab whose content scrolls (scrollbar and mouse wheel) once it is taller than MAX_H."""
            MAX_H = 560
            holder = ttk.Frame(nb, style="Card.TFrame")
            nb.add(holder, text=f"  {title}  ")
            cv = tk.Canvas(holder, highlightthickness=0, bd=0, bg=c["card"])
            sb = ttk.Scrollbar(holder, orient="vertical", command=cv.yview)
            f = ttk.Frame(cv, style="Card.TFrame", padding=14)
            cv.create_window((0, 0), window=f, anchor="nw")
            cv.configure(yscrollcommand=sb.set)
            cv.pack(side="left", fill="both", expand=True)

            def fit(_e=None) -> None:
                cv.configure(scrollregion=cv.bbox("all"), width=f.winfo_reqwidth(),
                             height=min(f.winfo_reqheight(), MAX_H))
                if f.winfo_reqheight() > MAX_H:
                    if not sb.winfo_ismapped():
                        sb.pack(side="right", fill="y")
                elif sb.winfo_ismapped():
                    sb.pack_forget()

            f.bind("<Configure>", fit)

            def wheel(e) -> None:
                if f.winfo_reqheight() > MAX_H:
                    cv.yview_scroll(int(-e.delta / 120) or (-1 if e.delta > 0 else 1), "units")

            holder.bind("<Enter>", lambda _e: cv.bind_all("<MouseWheel>", wheel))
            holder.bind("<Leave>", lambda _e: cv.unbind_all("<MouseWheel>"))
            return f

        def row(parent, label: str, widget_factory, help_text: str = "") -> None:
            r = ttk.Frame(parent, style="Card.TFrame")
            r.pack(fill="x", pady=(8, 0))
            ttk.Label(r, text=label, style="Card.TLabel").pack(side="left")
            widget_factory(r).pack(side="left", padx=6)
            if help_text:
                ttk.Label(parent, text=help_text, style="Muted.TLabel", wraplength=420,
                          justify="left").pack(anchor="w")

        def check(parent, text: str, var, help_text: str = "") -> None:
            ttk.Checkbutton(parent, text=text, variable=var).pack(anchor="w", pady=(8, 0))
            if help_text:
                ttk.Label(parent, text=help_text, style="Muted.TLabel", wraplength=420,
                          justify="left").pack(anchor="w", padx=(22, 0))

        # --- Game -----------------------------------------------------------
        g = tab("Game")
        row(g, "Window size:", lambda p: ttk.Combobox(p, textvariable=local["window_size"],
                                                       values=WINDOW_SIZES, width=12),
            "Size of the game window (any WIDTHxHEIGHT works). The game's picture (Render resolution "
            "below) is scaled to it.")
        preset_var = tk.StringVar(value="Custom")

        def apply_preset(*_):
            name = preset_var.get()
            if name in PRESETS:
                for k, v in preset_values(name).items():
                    if k in local:
                        local[k].set(v)
        preset_var.trace_add("write", apply_preset)
        row(g, "Preset:", lambda p: ttk.Combobox(p, textvariable=preset_var, values=tuple(PRESETS),
                                                  state="readonly", width=14),
            "Fills in Resolution scale, Shadow quality, Tree / Detail / Simulation distance and Texture filtering. "
            "The higher presets put the extra work on the graphics card and keep Simulation distance (processor "
            "work) low. Change single options below afterwards if you like.")
        # --- recommended for this PC + where the extra work goes (pc_advice.py) ---
        try:
            hw = pc_advice.detect()
        except Exception:   # never let a hardware query break the Options window
            hw = None
        work_var = tk.StringVar(value="Custom")

        def apply_workload(*_):
            if hw and work_var.get() in pc_advice.WORKLOADS:
                for k, v in pc_advice.settings_for(hw, work_var.get()).items():
                    if k in local:
                        local[k].set(v)
        work_var.trace_add("write", apply_workload)
        if hw:
            box = ttk.Frame(g, style="Card.TFrame")
            box.pack(fill="x", pady=(12, 0))
            ttk.Label(box, text="Your PC", style="Card.TLabel").pack(anchor="w")
            ttk.Label(box, text=pc_advice.summary(hw), style="Muted.TLabel", justify="left").pack(anchor="w")
            ttk.Label(box, text=pc_advice.advice_text(hw), style="Muted.TLabel", wraplength=420,
                      justify="left").pack(anchor="w", pady=(4, 0))
            ttk.Button(box, text="Use recommended",
                       command=lambda: work_var.set(pc_advice.recommend_workload(hw))).pack(anchor="w", pady=(6, 0))
            row(g, "Extra work on:", lambda p: ttk.Combobox(p, textvariable=work_var, values=pc_advice.WORKLOADS,
                                                            state="readonly", width=14),
                "Where the extra quality goes, sized for this PC. The game's own work (people, Pokemon, its "
                "threads) always runs on the processor and cannot move. Graphics card: sharper picture "
                "(resolution scale, DLAA, shadows, far detail), Simulation distance stays at the Switch's 100 m - "
                "best when the processor is the limit, as on most PCs. Processor: people and Pokemon loaded "
                "further away, light graphics options - for a weak graphics card. Balanced: some of both. Also "
                "sets a frame rate this processor holds steadily.")
        row(g, "Render resolution:", lambda p: ttk.Combobox(p, textvariable=local["render_res"],
                                                             values=RENDER_RES_CHOICES, state="readonly", width=20),
            "The resolution the game draws its picture at. 1920x1080 is the Switch's TV (docked) mode, "
            "1280x720 its handheld mode (lighter on the GPU). The game does not go above 1920x1080 by itself. "
            "Applies at the next start.")
        row(g, "Resolution scale:", lambda p: ttk.Combobox(p, textvariable=local["res_scale"],
                                                            values=RES_SCALE_CHOICES, state="readonly", width=10),
            "Draws the 3D world and the interface at 2x to 4x the render resolution above (2x of 1920x1080 = "
            "3840x2160), shown at the window's size: much sharper edges and distant detail, like 4K. Costs GPU time "
            "(2x: about 4 times the pixels). The in-game menu (Graphics) changes it while you play.")
        row(g, "Anti-aliasing (DLAA):", lambda p: ttk.Combobox(p, textvariable=local["dlaa"], values=("Off", "On"),
                                                                state="readonly", width=6),
            "NVIDIA DLAA (DLSS at the game's own resolution): smooth edges without shimmer, using an RTX card's AI "
            "cores. Needs nvngx_dlss.dll next to the game: the launcher copies one you already have from another "
            "game's folder (Steam, Xbox, Epic) when you play. It is never shipped with this project.")
        row(g, "Upscaling:", lambda p: ttk.Combobox(p, textvariable=local["upscaler"], values=UPSCALE_CHOICES,
                                                     state="readonly", width=10),
            "How the picture is scaled up when the window is larger than it: FSR 1 (AMD FidelityFX Super "
            "Resolution) keeps edges sharp, Bilinear is softer.")
        row(g, "Sharpness:", lambda p: ttk.Combobox(p, textvariable=local["sharpness"], values=SHARP_CHOICES,
                                                     state="readonly", width=6),
            "Sharpening after FSR upscaling, 0 = none.")
        row(g, "Colors:", lambda p: ttk.Combobox(p, textvariable=local["colors"], values=COLORS_CHOICES,
                                                  state="readonly", width=10),
            "Original, or a more vivid / rich picture (saturation and contrast of the final image).")
        row(g, "Texture filtering:", lambda p: ttk.Combobox(p, textvariable=local["anisotropy"],
                                                             values=ANISO_CHOICES, state="readonly", width=10),
            "Anisotropic filtering: ground and walls seen at a shallow angle stay sharp into the distance. 16x "
            "costs almost nothing on a PC GPU. The in-game menu (Graphics) changes it while you play.")
        row(g, "V-Sync:", lambda p: ttk.Combobox(p, textvariable=local["vsync"],
                                                  values=VSYNC_CHOICES, state="readonly", width=8),
            "On: no tearing, the picture waits for the screen. Fast: no tearing and no waiting (the newest "
            "picture is shown). Off: the lowest input delay, the picture may tear. Changes in the game at once.")
        row(g, "Frame generation:", lambda p: ttk.Combobox(p, textvariable=local["frame_gen"],
                                                            values=FRAMEGEN_CHOICES, state="readonly", width=8),
            "Shows 2x to 10x the game's frame rate on screen: pictures made in between the game's own from their "
            "motion. Limited by the monitor's refresh rate (60 fps on 144 Hz: 2x; 30 fps on 144 Hz: 4x). Adds a "
            "little input delay. The in-game menu (Graphics) changes it while you play.")
        row(g, "Tree distance:", lambda p: ttk.Combobox(p, textvariable=local["draw_distance"],
                                                         values=DRAW_DISTANCE_CHOICES, state="readonly", width=16),
            "How far away trees are drawn in full. Original is "
            "the Switch's distance; Max is 10x (like the draw distance mod). Higher costs performance. The "
            "in-game menu (Graphics) changes it while you play.")
        row(g, "Simulation distance:", lambda p: ttk.Combobox(p, textvariable=local["npc_distance"],
                                                               values=NPC_DISTANCE_CHOICES, state="readonly", width=16),
            "How far away people, Pokemon and the world around them are loaded and kept running: the Switch loads "
            "100 m around you, so a guard or camp further away is simply not there. Also keeps them during events "
            "(like the 'De-Spawn Radius' mod) and widens Jubilife Village's crowd. This is CPU work: higher lowers "
            "the frame rate on most PCs. The in-game menu (Graphics) changes it while you play.")
        row(g, "Shadow quality:", lambda p: ttk.Combobox(p, textvariable=local["shadow_quality"],
                                                          values=SHADOW_CHOICES, state="readonly", width=10),
            "Sharper sun shadows: the shadow map 2x to 4x larger on each side (Original is the Switch's 1024x1024). "
            "Costs some GPU memory, little speed. Applies at the next start.")
        row(g, "Detail distance:", lambda p: ttk.Combobox(p, textvariable=local["detail_distance"],
                                                           values=DRAW_DISTANCE_CHOICES, state="readonly", width=16),
            "How far away rocks, props and other objects keep their full detail, and thin far objects stay "
            "visible (the Switch drops them to their simplest look past 200 m). Higher costs performance. The "
            "in-game menu (Graphics) changes it while you play.")
        row(g, "Graphics:", lambda p: ttk.Combobox(p, textvariable=local["gpu"], values=("vulkan", "null"),
                                                    state="readonly", width=10),
            "vulkan: real rendering on your GPU (Vulkan, own window). null: no GPU work, the old "
            "debug window only shows the clear colour.")
        check(g, "Fullscreen (borderless)", local["fullscreen"],
              "Covers the whole primary monitor. Close it with Alt+F4 or Stop.")
        row(g, "Performance overlay:", lambda p: ttk.Combobox(p, textvariable=local["fps_overlay"],
                                                              values=PERF_OVERLAY_CHOICES, state="readonly", width=10),
            "F3 in the game switches between them. FPS: just the frame rate in the top-left corner. Compact: frame "
            "rate, frame time and the worst frame. Detailed: 1% / 0.1% lows, a "
            "frame-time graph, CPU and GPU load, the busiest thread, memory, new shaders and what limits the frame "
            "rate (F10 in the game cycles Off, FPS, Detailed).")
        row(g, "Frame rate:", lambda p: ttk.Combobox(p, textvariable=local["fps"], values=FPS_CHOICES,
                                                      state="readonly", width=6),
            "Frame rate at start (the in-game menu, Minus+Plus or F1, changes it live). 30 is the original. "
            "60/90/120/240: the game speed follows the real clock. Above 60 needs a display faster than 60 Hz.")
        row(g, "CPU mode:", lambda p: ttk.Combobox(p, textvariable=local["cpu_mode"], values=("multi", "single"),
                                                    state="readonly", width=10),
            "multi: the game's threads run in parallel on your CPU cores (much faster). "
            "single: all of them take turns on one core (slower; use it if multi-core crashes).")
        row(g, "Emulated CPU cores:", lambda p: ttk.Combobox(p, textvariable=local["cpu_cores"],
                                                             values=CPU_CORE_CHOICES, state="readonly", width=6),
            "How many guest threads may run at the same time (multi mode). The Switch has 3. "
            "auto (recommended): all of your CPU's threads (3 to 16). Fewer is slower: on a 16-thread CPU "
            "8 cores gave 157 fps, auto 180.")

        dump, _bid = game_version(_resolve_exefs() / "main")
        built, _bbid = built_game_version(self.work / "gen")
        ver = (f"Game version: your dump {dump or 'not found'}, current build {built or 'none'}" +
               ("  -  recompile to switch" if dump and built and dump != built else ""))
        ttk.Label(g, text=ver, style="Muted.TLabel").pack(anchor="w", pady=(12, 0))

        def smooth_motion():
            """NVIDIA Smooth Motion (driver frame generation, RTX 50, Vulkan): 60 fps as the base, the game's path
            on the clipboard, the NVIDIA App opened, and the steps to switch it on for this game."""
            local["fps"].set("60")
            exe = str(self.exe.resolve())
            win.clipboard_clear()
            win.clipboard_append(exe)
            app = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "NVIDIA Corporation" / "NVIDIA App" / \
                "CEF" / "NVIDIA App.exe"
            opened = False
            if app.is_file():
                try:
                    subprocess.Popen([str(app)], creationflags=NO_WINDOW)
                    opened = True
                except OSError:
                    pass
            messagebox.showinfo("Frame generation (NVIDIA Smooth Motion)",
                                ("The NVIDIA App is opening.\n\n" if opened else
                                 "Open the NVIDIA App (not found in its usual place).\n\n") +
                                "1. Graphics > Program settings > Add a program\n"
                                "2. Paste the game's path (it is on the clipboard):\n   " + exe + "\n"
                                "3. Turn on Smooth Motion and apply.\n\n"
                                "The frame rate is set to 60 here: Smooth Motion doubles it to about 120 on a "
                                "120 Hz or faster display. Needs an RTX 50 graphics card and a current driver.",
                                parent=win)
        r = ttk.Frame(g, style="Card.TFrame")
        r.pack(fill="x", pady=(12, 0))
        ttk.Button(r, text="Set up Smooth Motion...", command=smooth_motion).pack(side="left")
        ttk.Label(g, text="Frame generation by the NVIDIA driver (RTX 50 cards): about twice the frames on screen "
                  "from a 60 fps game, a little more input lag.", style="Muted.TLabel", wraplength=420,
                  justify="left").pack(anchor="w")

        # --- Audio ------------------------------------------------------------
        a = tab("Audio")
        check(a, "Sound", local["audio_on"], "Off: the game runs silent.")
        vol_txt = tk.StringVar(value=f"{local['audio_volume'].get()}%")
        row(a, "Volume:", lambda p: ttk.Scale(p, from_=0, to=100, orient="horizontal", length=260,
                                              variable=local["audio_volume"],
                                              command=lambda v: (local["audio_volume"].set(int(float(v))),
                                                                 vol_txt.set(f"{int(float(v))}%"))))
        ttk.Label(a, textvariable=vol_txt, style="Card.TLabel").pack(anchor="w")
        opus = (self.out_dir / "libopus-0.dll").is_file() or (self.out_dir / "opus.dll").is_file()
        ttk.Label(a, text="Music and voices decoder (libopus-0.dll): " + ("found" if opus else
                  "missing - a build copies it next to the game"), style="Muted.TLabel").pack(anchor="w",
                                                                                         pady=(12, 0))

        # --- Online -----------------------------------------------------------
        o = tab("Online")
        ttk.Label(o, text="Play with a friend: one of you hosts, the other joins with the host's address. You see "
                  "each other as a marker with name and distance, and can warp to each other in the same area "
                  "(in-game menu > Online). Both need the same LodeStar version and game version 1.0.0.",
                  style="Muted.TLabel", wraplength=420, justify="left").pack(anchor="w")
        row(o, "Mode:", lambda p: ttk.Combobox(p, textvariable=local["mp_mode"], values=MP_MODES, width=8,
                                               state="readonly"),
            "Host: your game waits for a friend. Join: connect to a friend who hosts. Off: play alone.")
        row(o, "Your name:", lambda p: ttk.Entry(p, textvariable=local["mp_name"], width=20),
            "What your friend sees above you (up to 19 letters).")
        row(o, "Host address:", lambda p: ttk.Entry(p, textvariable=local["mp_address"], width=28),
            "Join only: the host's IP address (same network: their local address, e.g. 192.168.1.20; over the "
            "internet: their public address, or a VPN such as Tailscale / ZeroTier / Radmin).")
        row(o, "Port:", lambda p: ttk.Entry(p, textvariable=local["mp_port"], width=8),
            f"UDP, default {MP_PORT}. Over the internet the host forwards this UDP port in their router "
            "(not needed on the same network or with a VPN).")

        # --- Debugging --------------------------------------------------------
        d = tab("Debugging")
        row(d, "Stop after N calls (0 = never):", lambda p: ttk.Entry(p, textvariable=self.var_dispatch, width=12),
            "Useful to stop a game that hangs in a loop.")
        row(d, "Stop if stuck for N seconds (0 = never):",
            lambda p: ttk.Entry(p, textvariable=self.var_watchdog, width=8),
            "Reports where the game is spinning (SW_WATCHDOG).")
        check(d, "Debug messages", self.var_debug, "Extra runtime logging (SW_DEBUG=1).")
        check(d, "Trace every call", self.var_trace, "Logs every function call (SW_TRACE_DISPATCH). Very slow.")
        check(d, "Profiling", self.var_profile, "Timing statistics (SW_PROFILE=1).")
        check(d, "Log every service request", local["ipc_log"], "Each IPC message the game sends (SW_IPC_LOG=1).")
        check(d, "Log game file reads", local["romfs_log"], "Every RomFS read (SW_ROMFS_LOG=1).")
        check(d, "Test: everything counts as visible", local["oq_force"],
              "Occlusion tests always report 'visible' (SW_OQ_FORCE=1). For testing the NPC Talk prompt flicker.")
        row(d, "Peek addresses:", lambda p: ttk.Entry(p, textvariable=local["peek"], width=28),
            "Comma-separated guest addresses printed at load and at the stop (SW_PEEK).")
        row(d, "Watch range:", lambda p: ttk.Entry(p, textvariable=local["watch"], width=28),
            "ADDR[:LEN] - report every store into it (--watch).")
        ttk.Button(d, text="Relocation audit",
                   command=lambda: (close(), self.on_reloc_audit())).pack(anchor="w", pady=(12, 0))

        # --- Build ------------------------------------------------------------
        b = tab("Build")
        row(b, "Parallel compile jobs (0 = all CPU cores):",
            lambda p: ttk.Entry(p, textvariable=self.var_jobs, width=6))
        row(b, "Giant files compiled at once:", lambda p: ttk.Entry(p, textvariable=self.var_big_jobs, width=6),
            "Each giant C file can need ~7 GB of RAM while optimising. Lower this if the PC "
            "runs out of memory during a build.")
        check(b, "Fast build (unoptimised, game runs slower)", self.var_fast)

        # --- Launcher ---------------------------------------------------------
        l = tab("Launcher")
        row(l, "Color theme:", lambda p: ttk.Combobox(p, textvariable=local["color_theme"], values=COLOR_THEMES,
                                                       state="readonly", width=14),
            "Hisui (paper and gold), Galaxy (blue), Fieldlands (green), Mirelands (crimson), Alabaster (teal).")
        row(l, "Light / dark:", lambda p: ttk.Combobox(p, textvariable=local["theme"], values=THEMES,
                                                        state="readonly", width=14),
            "Each color theme has both.  Also the button in the header.")
        row(l, "UI theme:", lambda p: ttk.Combobox(p, textvariable=local["ui_theme"], values=UI_THEMES,
                                                    state="readonly", width=14),
            "The main window's layout: Classic (tabs), Sidebar, Hero (big Play banner) or Journal (a menu list).")
        check(l, "Animations", local["animations"], "Eased progress bar, pulsing boot stage, header shimmer.")
        check(l, "Auto-scroll the log", local["autoscroll"])
        check(l, "Ask before a full recompile", local["confirm_recompile"])
        check(l, "Check for updates at start", local["check_updates"],
              "Asks GitHub for a newer LodeStar release each time the launcher starts (nothing is sent but the request).")
        row(l, "Log lines kept on screen:", lambda p: ttk.Entry(p, textvariable=local["max_log_lines"], width=8))
        row(l, "Log files kept (older ones move to logs/old):",
            lambda p: ttk.Entry(p, textvariable=local["keep_logs"], width=6))
        r = ttk.Frame(l, style="Card.TFrame")
        r.pack(fill="x", pady=(12, 0))
        ttk.Button(r, text="Open logs folder",
                   command=lambda: self._open((self.out_dir / "logs").resolve())).pack(side="left")
        ttk.Button(r, text="Reset to defaults", command=lambda: reset()).pack(side="left", padx=6)
        ttk.Label(l, text="Uninstall removes LodeStar's whole folder: the launcher, the game you built, your game files, "
                          "mods and settings. It asks first whether to keep a copy of your saves (Documents\\LodeStar "
                          "saves).", style="Muted.TLabel", wraplength=420, justify="left").pack(anchor="w", pady=(18, 0))
        ttk.Button(l, text="Uninstall LodeStar...", command=lambda: self.on_uninstall(win)).pack(anchor="w", pady=(6, 0))

        # --- Releases: every LodeStar release on GitHub; install an older one to roll back (updater.py) ----------
        rf = tab("Releases")
        cur_ver = updater.current_version(self.root_dir)
        dev = updater.is_dev_checkout(self.root_dir)
        ttk.Label(rf, text=f"Installed: LodeStar {cur_ver}", style="Card.TLabel").pack(anchor="w")
        ttk.Label(rf, text="Every LodeStar release. Pick one and install it to roll back to an older version (or "
                           "forward again). Your game files, mods, settings, saves and built game are kept.",
                  style="Muted.TLabel", wraplength=420, justify="left").pack(anchor="w", pady=(4, 0))
        rel_tv = ttk.Treeview(rf, columns=("version", "date", "needs"), show="headings", height=6, selectmode="browse")
        for col, title, width in (("version", "Version", 120), ("date", "Released", 100),
                                  ("needs", "Installing it needs", 200)):
            rel_tv.heading(col, text=title)
            rel_tv.column(col, width=width, anchor="w")
        rel_tv.pack(fill="x", pady=(10, 0))
        rel_info = ttk.Label(rf, text="", style="Muted.TLabel", wraplength=420, justify="left")
        rel_info.pack(anchor="w", pady=(8, 0))
        rr = ttk.Frame(rf, style="Card.TFrame")
        rr.pack(fill="x", pady=(10, 0))
        btn_install = ttk.Button(rr, text="Install this version", state="disabled", command=lambda: rel_install())
        btn_install.pack(side="left")
        ttk.Button(rr, text="Refresh", command=lambda: rel_load()).pack(side="left", padx=6)
        rels: list[dict] = []
        needs_text = {"launcher": "Nothing to build", "rebuild": "A game rebuild (minutes)",
                      "recompile": "A full recompile (10-30 min)"}

        def rel_selected() -> dict | None:
            sel = rel_tv.selection()
            return next((r for r in rels if r["version"] == sel[0]), None) if sel else None

        def rel_pick(_e=None) -> None:
            r = rel_selected()
            if not r:
                return
            rel_info.configure(text=r["error"] or (r["notes"] or "No release notes.").strip()[:600]
                               + ("\n\nDeveloper copy (a git checkout): switch versions with git here." if dev else ""))
            same = updater.vtuple(r["version"]) == updater.vtuple(cur_ver)
            verb = "Reinstall" if same else "Roll back to" if updater.newer(cur_ver, r["version"]) else "Update to"
            ok = not (r["error"] or dev or self.task)
            btn_install.configure(text=f"{verb} {r['version']}", state="normal" if ok else "disabled")

        def rel_show(got: list[dict], err: str) -> None:
            try:
                if not rf.winfo_exists():
                    return
            except tk.TclError:
                return
            rels[:] = got
            for r in got:
                same = updater.vtuple(r["version"]) == updater.vtuple(cur_ver)
                kind = updater.switch_kind(r["version"], cur_ver, got)
                needs = needs_text[kind]
                if kind != "launcher" and updater.newer(cur_ver, r["version"]):
                    needs = "Game deleted, " + needs[0].lower() + needs[1:]     # a rollback across a game change
                rel_tv.insert("", "end", iid=r["version"], values=(
                    r["version"] + ("  (installed)" if same else ""), r["date"], "-" if same else needs))
            rel_info.configure(text=f"GitHub could not be reached: {err}" if err else
                               "No releases yet." if not got else
                               "This is the developer copy (a git checkout): switch versions with git here - "
                               "installing a release would overwrite the source." if dev else
                               "Pick a release to see what changed in it.")

        def rel_load() -> None:
            rel_tv.delete(*rel_tv.get_children())
            btn_install.configure(text="Install this version", state="disabled")
            rel_info.configure(text="Loading the releases from GitHub...")

            def work():
                try:
                    got, err = updater.releases(), ""
                except (OSError, ValueError) as e:
                    got, err = [], str(e)
                self.root.after(0, lambda: rel_show(got, err))
            threading.Thread(target=work, daemon=True).start()

        def rel_install() -> None:
            r = rel_selected()
            if not r or dev or self.task:
                return
            info = updater.switch_info(r, rels, self.root_dir)
            what = {"launcher": "Only the launcher changes: nothing is rebuilt.",
                    "rebuild": "The game runtime differs: afterwards the game is rebuilt (a few minutes).",
                    "recompile": "The recompiler differs: afterwards the game's code is translated again and "
                                 "rebuilt (10-30 minutes)."}[info["kind"]]
            game_changed = info["rollback"] and info["kind"] != "launcher"
            if game_changed:                                 # updater.remove_built_game
                what = ("The game changed between these versions, so your built game (LodeStar Game.exe and its "
                        "compiled files" + (", and the translated code" if info["kind"] == "recompile" else "")
                        + ") is deleted and built again with the older version"
                        + (" (10-30 minutes)." if info["kind"] == "recompile" else " (a few minutes)."))
            kept = ("Your game files, mods, settings and saves are kept." if game_changed else
                    "Your game files, mods, settings, saves and built game are kept.")
            verb = "Roll back" if info["rollback"] else "Install"
            back = ("\n\nThe older launcher will offer the newest version again at start; just ignore it, or turn "
                    "off 'Check for updates at start' (Launcher tab)." if info["rollback"] else "")
            if not messagebox.askyesno(f"{verb}: LodeStar {r['version']}",
                                       f"LodeStar {info['current']} -> {r['version']}\n\n{what}\n\n{kept} The "
                                       "launcher closes and starts again." + back, parent=win):
                return
            close()
            self._download_and_apply(info)

        rel_tv.bind("<<TreeviewSelect>>", rel_pick)
        rel_holder = str(rf.master.master)                 # the tab: rf sits in a canvas in the tab's frame

        def rel_first_open(_e=None) -> None:               # asks GitHub only once the tab is opened
            if str(nb.select()) == rel_holder and not rels and "Loading" not in str(rel_info.cget("text")):
                rel_load()
        nb.bind("<<NotebookTabChanged>>", rel_first_open, add="+")

        def reset():
            if not messagebox.askyesno("Reset", "Reset every option to its default?", parent=win):
                return
            path = self.root_dir / SETTINGS_FILE        # kept as launcher.json.bak
            try:
                path.replace(path.with_suffix(".json.bak"))
            except OSError:
                pass
            self.settings = _load_settings()
            for key, var in local.items():
                var.set(self.settings[key])
            for var, key in ((self.var_dispatch, "max_dispatch"), (self.var_watchdog, "watchdog"),
                             (self.var_debug, "debug"), (self.var_trace, "trace"),
                             (self.var_profile, "profile"), (self.var_jobs, "jobs"),
                             (self.var_big_jobs, "big_jobs"), (self.var_fast, "fast_build")):
                var.set(self.settings[key])

        def close():
            for key, var in local.items():
                val = var.get()
                self.settings[key] = val.strip() if isinstance(val, str) else val
            look = {k: self.settings.get(k) for k in look_keys}
            self.settings.update(old_look)          # switch_theme compares with the current look
            self._store_settings()
            self._describe_options()
            win.destroy()
            if look != old_look:
                self.root.after(80, lambda: self.switch_theme(**look))

        foot = ttk.Frame(outer, style="Card.TFrame")           # always visible, whatever tab is open
        foot.pack(fill="x", pady=(12, 0))
        ttk.Button(foot, text="Done", style="Big.TButton", command=close).pack(side="right")
        ttk.Button(foot, text="Uninstall LodeStar...", command=lambda: self.on_uninstall(win)).pack(side="left")
        win.protocol("WM_DELETE_WINDOW", close)
        win.bind("<Escape>", lambda _e: close())
        win.update_idletasks()
        x = self.root.winfo_rootx() + (self.root.winfo_width() - win.winfo_reqwidth()) // 2
        y = self.root.winfo_rooty() + (self.root.winfo_height() - win.winfo_reqheight()) // 3
        win.geometry(f"+{max(0, x)}+{max(0, y)}")
        win.grab_set()

    def on_history(self) -> None:
        """Recent runs: how far each got and why it stopped."""
        c = COLORS
        win = tk.Toplevel(self.root)
        win.title("Run history")
        ui.window_icon(win, "history")
        win.configure(bg=c["card"])
        win.transient(self.root)
        win.geometry("900x420")
        frame = ttk.Frame(win, style="Card.TFrame", padding=12)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text="Run history (newest first)", style="Head.TLabel").pack(anchor="w")
        cols = ("when", "furthest", "calls", "secs", "stop")
        tree = ttk.Treeview(frame, columns=cols, show="headings", height=14)
        for col, title, width in (("when", "When", 130), ("furthest", "Furthest stage", 120),
                                  ("calls", "Calls", 90), ("secs", "Time", 60), ("stop", "Stopped because", 480)):
            tree.heading(col, text=title)
            tree.column(col, width=width, anchor="w")
        for e in reversed(self.history):
            tree.insert("", "end", values=(e.get("when", ""), e.get("furthest", ""),
                                           f"{e.get('calls', 0):,}", format_duration(e.get("seconds", 0)),
                                           e.get("stop", "") or f"exit {e.get('exit')}"))
        tree.pack(fill="both", expand=True, pady=(8, 0))
        best = max(self.history, key=lambda e: (e.get("stages", 0), e.get("calls", 0)), default=None)
        if best:
            ttk.Label(frame, text=f"Best so far: {best['furthest']} ({best.get('calls', 0):,} calls) on {best['when']}",
                      style="Muted.TLabel").pack(anchor="w", pady=(6, 0))
        ttk.Button(frame, text="Close", command=win.destroy).pack(anchor="e", pady=(8, 0))

    @property
    def controls_path(self) -> Path:
        return self.root_dir / "Settings" / "controls.json"

    def on_controls(self) -> None:
        """Controls window: Keyboard / Mouse and Controller tabs (launcher/controls_ui.py)."""
        controls_ui.ControlsWindow(self.root, self.root_dir / "Settings", COLORS)

    def on_saves(self) -> None:
        """Save manager: a library of named saves (select one like a Pokémon in the editor), plus import /
        export of the game's save and the cheat editor."""
        c, P = COLORS, ui.SPACE
        win = tk.Toplevel(self.root)
        win.title("Saves")
        ui.window_icon(win, "saves")
        win.configure(bg=c["card"])
        win.transient(self.root)
        win.geometry("820x780")
        win.minsize(680, 660)
        frame = tk.Frame(win, bg=c["card"], padx=P["xl"], pady=P["lg"])
        frame.pack(fill="both", expand=True)

        def label(parent, text="", var=None, size=10, weight=400, muted=False, wrap=0):
            return tk.Label(parent, text=text, textvariable=var, font=ui.F(size, weight), bg=c["card"],
                            fg=c["muted"] if muted else c["text"], justify="left", anchor="w", wraplength=wrap)

        label(frame, "Saves", size=18, weight=700).pack(anchor="w")
        cur_var = tk.StringVar()
        label(frame, var=cur_var, size=9, muted=True, wrap=700).pack(anchor="w", pady=(2, P["md"]))

        # every save on this PC, in groups: the game's save, the library, emulator saves, backups / test saves.
        # ● = the save the game is using now.  rows[iid] = {"kind": game|lib|emu|bak, "name", "path", "id"?}
        cols = (("name", "Save", 330, "w"), ("updated", "Last saved", 150, "w"), ("size", "Size", 80, "e"))
        holder = tk.Frame(frame, bg=c["card"])
        holder.pack(fill="both", expand=True)
        tv = ttk.Treeview(holder, columns=[x[0] for x in cols[1:]], show="tree headings", height=11,
                          selectmode="browse")
        tv.heading("#0", text="Save", anchor="w")
        tv.column("#0", width=cols[0][2], stretch=True)
        for col, title, width, anchor in cols[1:]:
            tv.heading(col, text=title, anchor=anchor)
            tv.column(col, width=width, anchor=anchor, stretch=False)
        sb = ttk.Scrollbar(holder, orient="vertical", command=tv.yview)
        tv.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        tv.pack(side="left", fill="both", expand=True)
        tv.tag_configure("active", foreground=ui.T["primary"])
        tv.tag_configure("group", foreground=c["muted"], font=ui.F(9, 600))
        rows: dict[str, dict] = {}
        open_groups = {"game": True, "lib": True, "emu": True, "bak": False}

        def busy() -> bool:
            if self.task and self.task.name == "play":
                messagebox.showinfo("Game running", "Stop the game first - it may be writing its save.", parent=win)
                return True
            return False

        def selected() -> dict | None:
            sel = tv.selection()
            return rows.get(sel[0]) if sel else None

        def need_selection() -> dict | None:
            s = selected()
            if s is None:
                messagebox.showinfo("Saves", "Select a save in the list first.", parent=win)
            return s

        def fmt(t: float) -> str:
            return datetime.fromtimestamp(t).strftime("%d %b %Y  %H:%M") if t else "-"

        def refresh(select: str | None = None) -> None:
            game_dir = save_tools.save_dir(self.work)
            act = save_tools.active_slot(self.work)
            slots = save_tools.list_slots(self.work)
            act_name = next((s["name"] for s in slots if s["id"] == act), None)
            g_t, g_size = save_tools.save_info(game_dir)
            if g_size:
                cur_var.set(f"The game's save: last written {fmt(g_t).replace('  ', ' ')}"
                            + (f"  ·  loaded from “{act_name}”" if act_name else
                               "  ·  not in My saves yet (Save Current or New Save keeps it there)"))
            elif act_name:
                cur_var.set(f"In use: “{act_name}” - a new game, not saved yet. Play starts the game from the "
                            "beginning; it is kept here once the game has saved.")
            else:
                cur_var.set("The game has no save yet. Pick one below and press Use this save, or play until "
                            "the first autosave.")
            keep = select if select is not None else (tv.selection()[0] if tv.selection() else None)
            for g in tv.get_children():
                if g in ("g_game", "g_lib", "g_emu", "g_bak"):
                    open_groups[g[2:]] = bool(tv.item(g, "open"))
            tv.delete(*tv.get_children())
            rows.clear()

            def group(key: str, title: str, n: int) -> str:
                gid = f"g_{key}"
                tv.insert("", "end", iid=gid, text=f"{title}  ({n})", open=open_groups[key], tags=("group",))
                return gid

            def add(gid: str, iid: str, info: dict, t: float, size: int, active: bool = False) -> None:
                rows[iid] = info
                tv.insert(gid, "end", iid=iid, text=("●  " if active else "    ") + info["name"],
                          values=(fmt(t), f"{size / 1024:,.0f} KB" if size else "-"),
                          tags=("active",) if active else ())

            gid = group("game", "Game save (in use)", 1 if g_size or act_name else 0)
            if g_size or act_name:                  # a new game not saved yet: its name, nothing written
                add(gid, "game", {"kind": "game", "name": (act_name or "Current game save")
                                  + ("" if g_size else "  (new game, not saved yet)"), "path": game_dir},
                    g_t, g_size, active=True)
            gid = group("lib", "My saves", len(slots))
            for s in slots:
                add(gid, f"lib:{s['id']}", {"kind": "lib", "id": s["id"], "name": s["name"]
                                            + ("" if s["size"] else "  (new game, not saved yet)"),
                                            "path": s["path"] / "data"},
                    s["updated"], s["size"], active=s["active"])
            emus = save_tools.emulator_save_candidates()
            gid = group("emu", "Emulator saves", len(emus))
            for i, p in enumerate(emus):
                t, size = save_tools.save_info(p)
                emu = next((part for part in p.parts if part.lower() in
                            ("ryujinx", "yuzu", "suyu", "sudachi", "citron", "eden")), "emulator")
                add(gid, f"emu:{i}", {"kind": "emu", "name": f"{emu}  ·  {p.parent.name}/{p.name}", "path": p},
                    t, size)
            baks = [(p, *save_tools.save_info(p)) for p in save_tools.list_backups(self.work)]
            baks.sort(key=lambda b: b[1], reverse=True)                 # newest save first
            gid = group("bak", "Backups & test saves", len(baks))
            for p, t, size in baks:
                add(gid, f"bak:{p.name}", {"kind": "bak", "name": p.name + ("" if size else "  (empty)"),
                                          "path": p, "empty": not size}, t, size)
            pick = keep if keep in rows else next((k for k, v in rows.items() if v["kind"] == "lib"
                                                   and str(v.get("id")) == str(act)), None) or \
                ("game" if "game" in rows else None)
            if pick:
                parent = tv.parent(pick)
                if parent:
                    tv.item(parent, open=True)
                tv.selection_set(pick)
                tv.see(pick)
            update_buttons()

        def update_buttons(_e=None) -> None:
            s = selected()
            kind = s["kind"] if s else None
            game = save_tools.has_save(save_tools.save_dir(self.work))
            empty = bool(s and s.get("empty"))
            b_use.configure(state="normal" if kind in ("lib", "emu", "bak") and not empty else "disabled")
            b_current.configure(state="normal" if kind == "lib" and game else "disabled")
            b_new.configure(state="disabled" if kind in ("emu", "bak") and empty else "normal")
            b_rename.configure(state="normal" if kind == "lib" else "disabled")
            b_delete.configure(state="normal" if kind == "lib" else "disabled")
            hint_var.set({
                "game": "The save the game uses now. New Save keeps it in My saves and starts a completely new game.",
                "lib": "Use: load it into the game (the save in use is kept in My saves) · Save Current: update it "
                       "with the game's latest save · New Save: a completely new game · Rename (double-click) · Delete.",
                "emu": "An emulator's save (read only here). Use: load it into the game · New Save: copy it "
                       "into My saves.",
                "bak": "A backup or test save (read only here). Use: load it into the game · New Save: copy it "
                       "into My saves.",
            }.get(kind, "Select a save."))

        def do_use() -> None:
            s = need_selection()
            if not s or s["kind"] == "game" or busy():
                return
            if not messagebox.askyesno("Use this save", f"Load “{s['name']}” into the game?\n\n"
                                       "The game's current save is backed up first.", parent=win):
                return
            try:
                if s["kind"] == "lib":
                    save_tools.load_slot(self.work, s["id"])
                else:
                    save_tools.use_folder(self.work, s["path"])
            except (ValueError, OSError) as e:
                messagebox.showerror("Use this save", str(e), parent=win)
                return
            self.log(f"[launcher] save “{s['name']}” loaded into the game", "good")
            refresh("game" if s["kind"] != "lib" else f"lib:{s['id']}")

        def do_save_current() -> None:
            s = need_selection()
            if not s or s["kind"] != "lib" or busy():
                return
            if not messagebox.askyesno("Save Current", f"Update “{s['name']}” with the game's latest save?\n\n"
                                       "Its previous copy is kept in save_backups.", parent=win):
                return
            try:
                old = save_tools.save_current(self.work, s["id"])
            except (ValueError, OSError) as e:
                messagebox.showerror("Save Current", str(e), parent=win)
                return
            self.log(f"[launcher] “{s['name']}” updated from the game's save"
                     + (f" (previous copy: {old.name})" if old else ""), "good")
            refresh(f"lib:{s['id']}")

        def do_new() -> None:
            s = selected()
            if busy():
                return
            if s and s["kind"] in ("emu", "bak"):        # an emulator save / backup: copied into My saves
                try:
                    new = save_tools.new_slot(self.work, src=s["path"])
                except (ValueError, OSError) as e:
                    messagebox.showerror("New Save", str(e), parent=win)
                    return
                self.log(f"[launcher] new save “{new['name']}” created from {s['name']}", "good")
                refresh(f"lib:{new['id']}")
                return
            # a completely new game: the save in use is kept in My saves, the game starts from the beginning
            from tkinter import simpledialog
            name = simpledialog.askstring(
                "New Save", "A completely new game: your current save is kept in My saves, and the next Play "
                "starts the game from the beginning.\n\nName of the new save:",
                initialvalue=save_tools._next_name(self.work), parent=win)
            if name is None:
                return
            try:
                kept, new = save_tools.new_game(self.work, name)
            except (ValueError, OSError) as e:
                messagebox.showerror("New Save", str(e), parent=win)
                return
            self.log(f"[launcher] new save “{new['name']}”: a new game"
                     + (f" (the previous save is kept as “{kept['name']}”)" if kept else ""), "good")
            refresh(f"lib:{new['id']}")

        def do_rename() -> None:
            s = need_selection()
            if not s or s["kind"] != "lib":
                return
            from tkinter import simpledialog
            name = simpledialog.askstring("Rename", "New name:", initialvalue=s["name"], parent=win)
            if name is None:
                return
            try:
                save_tools.rename_slot(self.work, s["id"], name)
            except (ValueError, OSError) as e:
                messagebox.showerror("Rename", str(e), parent=win)
                return
            refresh(f"lib:{s['id']}")

        def do_delete() -> None:
            s = need_selection()
            if not s or s["kind"] != "lib":
                return
            if not messagebox.askyesno("Delete save", f"Delete “{s['name']}” from My saves?\n\n"
                                       "The game's current save is not touched. The deleted save is moved to "
                                       "save_backups (it can still be recovered from there).",
                                       icon="warning", parent=win):
                return
            try:
                dst = save_tools.delete_slot(self.work, s["id"])
            except (ValueError, OSError) as e:
                messagebox.showerror("Delete save", str(e), parent=win)
                return
            self.log(f"[launcher] save “{s['name']}” deleted (moved to {dst.name})", "system")
            refresh()

        row = tk.Frame(frame, bg=c["card"])
        row.pack(fill="x", pady=(P["md"], 0))
        b_use = ui.PillButton(row, "Use this save", do_use, kind="primary", size="md")
        b_use.pack(side="left")
        b_current = ui.PillButton(row, "Save Current", do_save_current, kind="secondary", size="md")
        b_current.pack(side="left", padx=(P["sm"], 0))
        b_new = ui.PillButton(row, "New Save", do_new, kind="secondary", size="md")
        b_new.pack(side="left", padx=(P["sm"], 0))
        b_rename = ui.PillButton(row, "Rename", do_rename, kind="ghost", size="md")
        b_rename.pack(side="left", padx=(P["sm"], 0))
        b_delete = ui.PillButton(row, "Delete", do_delete, kind="danger", size="md")
        b_delete.pack(side="right")
        hint_var = tk.StringVar()
        label(frame, var=hint_var, size=9, muted=True, wrap=700).pack(anchor="w", pady=(P["sm"], 0))
        tv.bind("<<TreeviewSelect>>", update_buttons)
        tv.bind("<Double-1>", lambda _e: (selected() or {}).get("kind") == "lib" and do_rename())
        tv.bind("<Delete>", lambda _e: do_delete())

        def do_import(folder: Path | None = None) -> None:
            if busy():
                return
            if folder is None:
                d = filedialog.askdirectory(parent=win, title="Folder with the save files (JKSV dump or emulator save folder)")
                if not d:
                    return
                folder = Path(d)
            try:
                save_tools.import_save(self.work, folder)
            except (ValueError, OSError) as e:
                messagebox.showerror("Import", str(e), parent=win)
                return
            save_tools.set_active(self.work, None)       # the game's save no longer comes from a library entry
            messagebox.showinfo("Import", "Save imported. Use New Save to keep it in the library.", parent=win)
            refresh()

        def do_import_emu() -> None:
            """Pick a save from emulator folders or browse manually."""
            if busy():
                return
            keys = None
            try:
                import pla_save
                keys = pla_save.keys_from_game(_resolve_exefs(),
                                               self.root_dir / SYSTEM_DIR / "Build" / "Cache" / "modules",
                                               sample=save_tools.save_dir(self.work) / "main")
            except Exception:
                pass
            dlg = tk.Toplevel(win)
            dlg.title("Choose save to import")
            ui.window_icon(dlg, "saves")
            dlg.configure(bg=c["card"])
            dlg.transient(win)
            dlg.geometry("720x360")
            fr = ttk.Frame(dlg, style="Card.TFrame", padding=12)
            fr.pack(fill="both", expand=True)
            ttk.Label(fr, text="Pick the save to import (your current save is backed up first)", style="Head.TLabel").pack(anchor="w")
            ttk.Label(fr, text="Emulator saves found automatically - choose one, or use Browse.", style="Muted.TLabel", justify="left").pack(anchor="w", pady=(2, 8))
            cols = (("path", "Save folder", 500), ("date", "Modified", 130), ("check", "Check", 80))
            tv = ttk.Treeview(fr, columns=[x[0] for x in cols], show="headings", height=7)
            for col, title, width in cols:
                tv.heading(col, text=title)
                tv.column(col, width=width, anchor="w")
            tv.pack(fill="both", expand=True)
            ok_paths: dict[str, bool] = {}

            def add(path: Path, select: bool = False) -> None:
                src = save_tools.import_source(path)
                if str(src) in ok_paths:
                    tv.selection_set(str(src))
                    return
                ok, text = save_tools.check_save(src, keys)
                main = src / "main"
                when = (f"{datetime.fromtimestamp(main.stat().st_mtime):%Y-%m-%d %H:%M}"
                        if main.is_file() else "-")
                ok_paths[str(src)] = ok
                tv.insert("", "end", iid=str(src), values=(str(src), when, ("✓" if ok else "✗") + " " + text))
                if select:
                    tv.selection_set(str(src))
                    tv.see(str(src))

            for p in save_tools.emulator_save_candidates():
                add(p)

            def browse_folder() -> None:
                d = filedialog.askdirectory(parent=dlg, title="Save folder (holds the file 'main')")
                if d:
                    add(Path(d), select=True)

            def browse_file() -> None:
                f = filedialog.askopenfilename(parent=dlg, title="The save's 'main' file")
                if f:
                    add(Path(f), select=True)

            def do_it() -> None:
                sel = tv.selection()
                if not sel:
                    messagebox.showinfo("Import", "Select a save in the list first (or Browse).", parent=dlg)
                    return
                if not ok_paths.get(sel[0]) and not messagebox.askyesno(
                        "Import", "This does not look like a Legends: Arceus save. Import anyway?", parent=dlg):
                    return
                if not messagebox.askyesno("Import", f"Import this save?\n{sel[0]}\n\n(Current save is backed up first.)", parent=dlg):
                    return
                dlg.destroy()
                do_import(Path(sel[0]))

            row2 = ttk.Frame(fr, style="Card.TFrame")
            row2.pack(fill="x", pady=(8, 0))
            ttk.Button(row2, text="Browse folder...", command=browse_folder).pack(side="left")
            ttk.Button(row2, text="Browse 'main' file...", command=browse_file).pack(side="left", padx=6)
            ttk.Button(row2, text="Cancel", command=dlg.destroy).pack(side="right")
            ttk.Button(row2, text="Import selected", command=do_it).pack(side="right", padx=6)
            if not ok_paths:
                ttk.Label(fr, text="No emulator saves found automatically - use Browse.", style="Muted.TLabel").pack(anchor="w", pady=(6, 0))

        def do_export() -> None:
            d = filedialog.askdirectory(parent=win, title="Export the save to...")
            if not d:
                return
            try:
                p = save_tools.export_save(self.work, Path(d))
            except (ValueError, OSError) as e:
                messagebox.showerror("Export", str(e), parent=win)
                return
            messagebox.showinfo("Export", f"Saved to {p}", parent=win)

        tk.Frame(frame, bg=ui.T["hairline"], height=1).pack(fill="x", pady=(P["lg"], P["md"]))
        more = tk.Frame(frame, bg=c["card"])
        more.pack(fill="x")
        label(more, "Import / export", size=12, weight=600).pack(anchor="w")
        row2 = tk.Frame(more, bg=c["card"])
        row2.pack(anchor="w", pady=(P["sm"], 0))
        ui.PillButton(row2, "Import from folder…", do_import, kind="secondary", size="sm").pack(side="left")
        ui.PillButton(row2, "Import from emulator…", do_import_emu, kind="secondary", size="sm").pack(
            side="left", padx=6)
        ui.PillButton(row2, "Export…", do_export, kind="secondary", size="sm").pack(side="left")

        def open_editor() -> None:
            import save_editor
            save_editor.SaveEditor(win, COLORS, self.root_dir, busy)

        label(more, "Cheats", size=12, weight=600).pack(anchor="w", pady=(P["md"], 0))
        label(more, "Move the story forward to any point, open areas, camps and rides, money, merit points, "
              "satchel, ranks, team editor (level, shiny, alpha, nature, perfect IVs), items x999 and every "
              "flag of the game by name. Edits the game's save; Save Current keeps it in the library.", size=9, muted=True, wrap=700).pack(anchor="w", pady=(2, 4))
        bottom = tk.Frame(frame, bg=c["card"])
        bottom.pack(fill="x", pady=(P["sm"], 0))
        ui.PillButton(bottom, "Save editor & cheats…", open_editor, kind="ghost", size="sm").pack(side="left")
        ui.PillButton(bottom, "Close", win.destroy, kind="secondary", size="md").pack(side="right")
        save_tools.save_dir(self.work).mkdir(parents=True, exist_ok=True)
        win.bind("<FocusIn>", lambda e: e.widget is win and refresh())   # after the editor changed the save
        refresh()

    # -- status ----------------------------------------------------------------
    def refresh_status(self) -> None:
        exefs = _resolve_exefs()
        romfs = _resolve_romfs()
        missing = [m for m in MODULES if not (exefs / m).is_file()]
        files_ok = exefs.is_dir() and not missing
        lines = [("✔ " if files_ok else "✘ ") + f"ExeFS: {self._short(exefs)}"]
        if missing:
            lines.append("   missing: " + ", ".join(missing))
        ok, text, _ = romfs_check(romfs, self.root_dir)
        if romfs:
            text = self._short(romfs) + " - " + text
        lines.append(("✔ " if ok else "✘ ") + "RomFS (game assets): " + text)
        self.files_var.set("\n".join(lines))

        gen = self.work / "gen" / "program.json"
        gen_ok = gen.is_file()
        if gen_ok:
            chunks = len(list((self.work / "gen").glob("sw_chunk_*.c")))
            self.gen_var.set(f"✔ {chunks:,} C files  -  {self._age(gen)}")
        else:
            self.gen_var.set("✘ Not recompiled yet")

        exe_ok = self.exe.is_file()
        stale = exe_ok and gen_ok and gen.stat().st_mtime > self.exe.stat().st_mtime
        rt_stale = exe_ok and runtime_newer_than(self.exe, self.root_dir / SYSTEM_DIR / "Engine" / "Runtime")
        stale = stale or rt_stale
        if exe_ok:
            size = self.exe.stat().st_size / 1e6
            why = "runtime" if rt_stale else "C code"
            self.exe_var.set((f"⚠ Older than the {why} - rebuild\n" if stale else "✔ ")
                             + f"{GAME_EXE}  {size:,.0f} MB  -  {self._age(self.exe)}")
        else:
            self.exe_var.set("✘ Not built yet")

        if self.xlate_dll.is_file():
            self.xlate_var.set(f"✔ Shader translator ready ({self._age(self.xlate_dll)})")
        else:
            self.xlate_var.set("✘ Shader translator not built: the game draws nothing without it")
        if not (files_ok and ok):
            hint = "Import your game files (Build tab)."
        elif not gen_ok or not exe_ok or stale:
            hint = "Press Build (Build tab)."
        else:
            hint = "Ready to play."
        self.hint_var.set(hint)
        self._refresh_shader_status()
        self._refresh_easy(files_ok and ok)
        self._set_buttons()

    def _easy_plan(self) -> list[str]:
        """easy_build_plan() for the current state (build tools: the last PC check)."""
        files_ok = game_files_check(self.root_dir)[0]
        dump, _ = game_version(_resolve_exefs() / "main")
        built, _ = built_game_version(self.work / "gen")
        gen = self.work / "gen" / "program.json"
        exe_ok = self.exe.is_file()
        stale = exe_ok and ((gen.is_file() and gen.stat().st_mtime > self.exe.stat().st_mtime) or
                            runtime_newer_than(self.exe, self.root_dir / SYSTEM_DIR / "Engine" / "Runtime"))
        missing = [r["fix"] for r in (self.pc_rows or []) if not r["ok"] and r["fix"]]
        shaders = shader_prep.cache_status(self._shader_dir(), shader_prep.translator_id(self.xlate_dll),
                                           self.gpu_key)["state"] == "ready"
        target = dump if dump in SUPPORTED_VERSIONS else built
        prof = self._speed_profile(target)
        if exe_ok and prof.is_file() and prof.stat().st_mtime > self.exe.stat().st_mtime:
            stale = True                                  # a new speed profile (an update): compile with it
        return easy_build_plan(files_ok, missing, dump, built, self.xlate_dll.is_file(), exe_ok, stale, shaders,
                               make_speed_profile=bool(target) and self._profile_outdated(prof, target, built)
                               and self._can_make_profile())

    def _profile_outdated(self, prof: Path, target: str, built: str) -> bool:
        """No speed profile for the version, or (for the code that is translated now) its stamp says it was made
        from other generated code (a recompiler update): make it again."""
        if not prof.is_file():
            return True
        if target != built:
            return False                                  # judged after the recompile
        stamp = prof.parent / prof.name.replace(".profdata.gz", ".stamp")
        try:
            want = stamp.read_text(encoding="utf-8").strip()
        except OSError:
            return False                                  # a profile without a stamp is kept
        import hashlib
        try:
            have = hashlib.sha256((self.work / "gen" / "program.json").read_bytes()).hexdigest()[:16]
        except OSError:
            return False
        return want != have

    def _speed_profile(self, version: str) -> Path:
        """The speed profile (PGO) of a game version: Engine/pgo/arceus_<version>.profdata (build.py uses it)."""
        return self.root_dir / SYSTEM_DIR / "Engine" / "pgo" / f"arceus_{version or 'unknown'}.profdata.gz"

    def _can_make_profile(self) -> bool:
        """A speed profile can be made here: LLVM is installed and there is a save in the game world."""
        llvm = Path(r"C:\Program Files\LLVM\bin")
        return ((llvm / "clang-cl.exe").is_file() and (llvm / "llvm-profdata.exe").is_file() and
                (self.out_dir / "save" / "main").is_file())

    def on_speed_profile(self) -> None:
        """Advanced: make the speed profile for the game version that is built, then compile with it."""
        if not (self.work / "gen" / "program.json").is_file():
            messagebox.showinfo("Speed profile", "Translate the game first (Recompile).")
            return
        if not self._can_make_profile():
            messagebox.showinfo("Speed profile", "A speed profile needs LLVM (Build tools) and a save in the game "
                                "world: play until you can save, then try again.")
            return
        self._start_speed_profile()

    def _start_speed_profile(self) -> None:
        romfs = _resolve_romfs()
        self._start("pgo", [sys.executable, "-u", str(self.root_dir / SYSTEM_DIR / "Engine" / "Tools" / "make_pgo.py")],
                    env_extra={"SW_ROMFS": str(romfs)} if romfs else {},
                    title="Making the speed profile and compiling the game")

    def _refresh_easy(self, files_ok: bool) -> None:
        """Quick build: one line saying what is left (the Build window shows the steps)."""
        if not hasattr(self, "btn_easy") or self._easy_running:
            return
        rows = self.pc_rows
        if not files_ok:
            note = "Start here: add your game files."
        elif rows is None:
            note = "Checking what is needed..."
        elif any(not r["ok"] and not r["fix"] for r in rows):
            note = "This PC cannot run LodeStar. Press Build to see why."
        else:
            plan = self._easy_plan()
            n = len(plan)
            note = "✔  Ready to play" if not plan else f"{n} step{'s' if n > 1 else ''} left" + (
                "  ·  about 10-30 minutes" if "build" in plan or "recompile" in plan else "")
        self.btn_easy.configure(text="Build")
        self.easy_note_var.set(note)

    def _short(self, path: Path) -> str:
        try:
            return str(path.relative_to(self.root_dir)).replace("\\", "/")
        except ValueError:
            return str(path)

    @staticmethod
    def _age(path: Path) -> str:
        t = datetime.fromtimestamp(path.stat().st_mtime)
        return t.strftime("built %d %b %H:%M")

    def set_status(self, text: str, color: str | None = None) -> None:
        self._status_colour = color or ""
        self.status_var.set(text)
        self.status_lbl.set(text, color or "", busy=self.task is not None and color == "accent")

    def _set_buttons(self) -> None:
        busy = self.task is not None
        state = "disabled" if busy else "normal"
        for b in (self.btn_recompile, self.btn_build, self.btn_clean, self.btn_xlate, self.btn_speed):
            b.configure(state=state)
        # the Build window can always be opened, also to watch a running build; not while another job runs
        self.btn_easy.configure(state="disabled" if busy and not self._easy_running else "normal")
        self.btn_shaders.configure(state="disabled" if busy or not self.exe.is_file() else "normal")
        self.btn_play.configure(state="disabled" if busy or not self.exe.is_file() else "normal")
        self.btn_update.configure(state=state)
        self.btn_stop.configure(state="normal" if busy else "disabled")

    def _store_settings(self) -> None:
        self.settings.update(max_dispatch=self.var_dispatch.get().strip() or "0",
                             watchdog=self.var_watchdog.get().strip() or "0",
                             debug=self.var_debug.get(), trace=self.var_trace.get(),
                             profile=self.var_profile.get(), fast_build=self.var_fast.get(),
                             log_filter=self.var_filter.get(),
                             jobs=self.var_jobs.get().strip() or "0",
                             big_jobs=self.var_big_jobs.get().strip() or "2")
        _save_settings(self.settings)

    # -- logging -----------------------------------------------------------------
    def log(self, text: str, tag: str | None = None) -> None:
        tag = tag or classify_line(text)
        self.all_lines.append((text, tag))
        if self._visible(text, tag):
            self._append(text, tag)

    def _visible(self, text: str, tag: str) -> bool:
        f = self.var_filter.get()
        if tag == "system" or f == "Everything":
            return True
        if f == "Errors":
            return tag == "error"
        if f == "Graphics":
            return tag == "gfx"
        return is_important(text, tag)

    def _append(self, text: str, tag: str) -> None:
        box = self.log_box
        at_end = box.yview()[1] > 0.999 and bool(self.settings.get("autoscroll", True))
        box.configure(state="normal")
        box.insert("end", text + "\n", tag)
        try:
            cap = max(1000, int(self.settings.get("max_log_lines", 20000)))
        except (TypeError, ValueError):
            cap = 20000
        if int(box.index("end-1c").split(".")[0]) > cap:
            box.delete("1.0", f"{cap // 10}.0")
        box.configure(state="disabled")
        if at_end:
            box.see("end")

    def _refilter(self) -> None:
        self._store_settings()
        self.log_box.configure(state="normal")
        self.log_box.delete("1.0", "end")
        self.log_box.configure(state="disabled")
        for text, tag in self.all_lines[-20000:]:
            if self._visible(text, tag):
                self._append(text, tag)

    # -- tasks ---------------------------------------------------------------------
    def _start(self, name: str, cmd: list[str], cwd: Path | None = None,
               env_extra: dict | None = None, title: str = "") -> None:
        if self.task:
            messagebox.showinfo("Busy", f"'{self.task.name}' is still running.")
            return
        env = dict(os.environ, PYTHONUNBUFFERED="1", PYTHONIOENCODING="utf-8")
        env.update(env_extra or {})
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        log_path = self.out_dir / "logs" / f"{stamp}_{name}.log"
        try:
            self.task = Task(name, cmd, cwd or self.root_dir, env, self.queue, log_path)
        except OSError as e:
            self.log(f"[launcher] could not start {name}: {e}", "error")
            return
        self.progress = BuildProgress() if name == "build" else None
        self.recomp_progress = RecompileProgress() if name == "recompile" else None
        # the C++ compiler's installer prints nothing: its own logs tell how far it is (pc_check.VsInstallProgress)
        self.vs_progress = pc_check.VsInstallProgress(time.time()) if name == "install-msvc" else None
        if not name.startswith("shaders"):
            self.shader_progress = None
        self.log(f"[launcher] {title or name} started  ({' '.join(cmd)})", "system")
        self.task_var.set(title or name)
        self.detail_var.set("Starting...")
        determinate = name in ("build", "recompile", "install-msvc") or name.startswith("shaders")
        self.bar.configure(mode="determinate" if determinate else "indeterminate")
        self._set_bar(0, instant=True)
        if not determinate:
            self.bar.start(15)
        self.set_status(title or name, "accent")
        self._set_buttons()

    def _finished(self) -> None:
        task, self.task = self.task, None
        if task is None:
            return
        self.bar.stop()
        self.bar.configure(mode="determinate")
        self._set_bar(1000 if task.returncode == 0 else 0, instant=task.returncode != 0)
        self.recomp_progress = None
        self.vs_progress = None
        took = format_duration(time.time() - task.started)
        if task.stopped:
            verdict, color = "stopped", "warn"
        elif task.returncode == 0:
            verdict, color = "finished", "good"
        else:
            verdict, color = f"failed (code {task.returncode})", "error"
        self.task_var.set(f"{task.name.capitalize()} {verdict}  -  {took}")
        self.detail_var.set(f"Full log: {task.log_path}")
        self.log(f"[launcher] {task.name} {verdict} after {took}", "system")
        self.set_status(f"{task.name.capitalize()} {verdict}", color)
        if task.stopped:
            glow = COLORS["warn"]
        else:
            glow = COLORS["good"] if task.returncode == 0 else COLORS["error"]
        self._flash = (time.time(), glow)
        if task.name.startswith("shaders") and self.shader_progress:
            sp = self.shader_progress
            if task.stopped:
                self.log("[launcher] shader preparation cancelled: the existing cache is unchanged and still "
                         "valid; Build Shaders continues where it stopped", "warn")
            elif task.returncode == 0 and task.name != "shaders-scan":
                self.log(f"[launcher] shaders: {sp.describe()}", "good")
                self.detail_var.set(sp.describe())
            elif task.returncode not in (0, None):
                why = sp.summary or next((l for l in reversed(task.lines) if "[prep]" in l or "[census]" in l), "")
                self.log(f"[launcher] shader preparation failed: {why or 'see the log'}; the existing cache was "
                         "not touched", "error")
        if task.name == "shoot":
            shot = next((l.split("screenshot: ", 1)[1].strip() for l in task.lines if l.startswith("screenshot: ")), "")
            if shot and shot != "none" and Path(shot).is_file():
                self.log(f"[launcher] frame captured: {shot}", "good")
                self._open(Path(shot))
            else:
                self.log("[launcher] no frame was presented before the game stopped", "warn")
        if task.name == "play":
            self.result_var.set(summarize_run(task.lines, task.returncode))
            self._paint_stages()
            entry = make_history_entry(task.lines, task.returncode, task.started)
            prev_best = max((e.get("stages", 0) for e in self.history), default=0)
            self.history.append(entry)
            save_history(self.root_dir, self.history)
            if entry["stages"] > prev_best:
                self.log(f"[launcher] new best: reached '{entry['furthest']}'", "good")
                self._flash = (time.time(), COLORS["gfx"])
        elif task.returncode not in (0, None) and not task.stopped:
            errs = [l for l in task.lines if classify_line(l) == "error"]
            if errs:
                self.detail_var.set("First error: " + errs[0][:160])
        self.refresh_status()
        # a chain of steps (after an update, shader preparation, Easy Build): the next one only after a clean
        # finish.  A failed install (winget) does not stop Easy Build: it often means "already installed", and a
        # tool that is really missing makes the next step fail with a clearer error.
        ok = task.returncode == 0 and not task.stopped
        if task.name.startswith("install-") and not task.stopped and task.returncode != 0:
            self.log(f"[build] winget ended with code {task.returncode}; continuing", "warn")
            ok = True
        continuing = False
        if self.pipeline:
            if ok:
                step = self.pipeline.pop(0)
                self.root.after(300, step)
                continuing = True
            else:
                self.log("[launcher] the remaining steps stopped (the previous one did not succeed)", "system")
                self.pipeline.clear()
        if self._easy_running and not continuing:
            self._easy_finished(ok)

    def poll_output(self) -> None:
        try:
            for _ in range(400):  # bounded so the UI never freezes
                kind, payload = self.queue.get_nowait()
                if kind == "done":
                    self._finished()
                    continue
                if self.progress and self.progress.feed(payload):
                    self._set_bar(self.progress.fraction * 1000)
                    self.detail_var.set(self.progress.describe())
                if self.shader_progress and self.shader_progress.feed(payload):
                    self._set_bar(self.shader_progress.fraction * 1000)
                    self.detail_var.set(self.shader_progress.describe())
                if self.recomp_progress and self.recomp_progress.feed(payload):
                    self._set_bar(self.recomp_progress.fraction * 1000)
                    self.detail_var.set(self.recomp_progress.describe())
                if self.task and self.task.name == "play" and self.tracker.feed(payload):
                    self._paint_stages()
                if self.task and self.task.name == "play" and "prewarm: " in payload:
                    self._show_prewarm(payload)
                self.log(payload)
        except queue.Empty:
            pass
        if self.task and self.vs_progress:
            if time.time() - self._vs_polled >= 1:                         # its logs, once a second
                self._vs_polled = time.time()
                vp = self.vs_progress
                vp.poll()
                self._set_bar(vp.fraction * 1000)
                el = time.time() - self.task.started
                self.detail_var.set(f"{vp.describe()}   ·   {int(el // 60)}:{int(el % 60):02d}")
        elif self.task and self.recomp_progress:
            if self._tick % 30 == 0:
                self.detail_var.set(self.recomp_progress.describe())
        elif self.task and not self.progress and not self.shader_progress and not getattr(self, "_prewarm_shown", False):
            self.detail_var.set(f"Running for {format_duration(time.time() - self.task.started)}")
        now = time.time()
        if now - self._last_mem > 2:
            self._last_mem = now
            mem = free_memory_gb()
            ram = f"   ·   RAM free: {mem[0]:.1f} / {mem[1]:.0f} GB" if mem else ""
            git = f"   ·   {self._git}" if self._git else ""
            self.footer_var.set(f"Project: {self.root_dir}{git}{ram}")
        self.root.after(100, self.poll_output)

    _PREWARM_RE = re.compile(r"\[gfx\] (gfx_shader|vk_pipeline): prewarm: (\d+) of (\d+) (shaders|pipelines)")

    def _show_prewarm(self, line: str) -> None:
        """Boot prewarm (Pipeline prewarm option): its progress on the bar and in the status, until the game draws."""
        m = self._PREWARM_RE.search(line)
        if m:
            done, total = int(m.group(2)), int(m.group(3))
            what = "Preparing shaders" if m.group(4) == "shaders" else "Building pipelines"
            if str(self.bar.cget("mode")) != "determinate":
                self.bar.stop()
                self.bar.configure(mode="determinate")
            frac = done / total if total else 1.0
            self._set_bar(frac * 1000)
            text = f"{what}: {done:,} of {total:,} ({frac:.0%})"
            self.detail_var.set(text)
            self.set_status(text, "accent")
            self._prewarm_shown = True
        elif "pipeline prewarm took" in line or "vk_pipeline: prewarm: no pipeline keys" in line:
            if getattr(self, "_prewarm_shown", False):
                self._prewarm_shown = False
                self._set_bar(1000)
                self.set_status("Starting the game", "accent")
                self.log("[launcher] shader prewarm done", "good")

    # -- button handlers -------------------------------------------------------------
    def on_recompile(self) -> None:
        if self.settings.get("confirm_recompile", True) and not messagebox.askyesno(
                "Recompile", "Recompiling takes about 10 minutes and replaces System/build_work/gen. Continue?"):
            return
        self._recompile_now()

    def _recompile_now(self) -> None:
        cmd = [sys.executable, "-u", str(self.root_dir / SYSTEM_DIR / "Engine" / "swrecomp.py"), "recompile",
               str(_resolve_exefs())]
        for m in MODULES:
            cmd += ["--module", m]
        cmd += ["--max-functions", "10000000", "--out", str(self.work)]
        self._start("recompile", cmd, title="Recompiling (ARM -> C)")

    # -- Easy Build: check the PC, then run only the steps that are missing, one after another ----------------------
    def _run_pc_check(self, then=None) -> None:
        """pc_check.check_pc() in the background (it asks dotnet, a few seconds); then() runs on the UI thread after."""
        if then:
            self._pc_then = then
        if self._pc_checking:
            return
        self._pc_checking = True
        self._set_buttons()
        system = self.root_dir / SYSTEM_DIR

        def work():
            try:
                pc_check.refresh_path()                   # tools winget installed meanwhile
                rows = pc_check.check_pc(system)
            except Exception as e:                        # never leave the button stuck on "checking"
                rows = []
                self.root.after(0, lambda e=e: self.log(f"[build] PC check failed: {e}", "warn"))
            try:
                self.root.after(0, lambda: self._pc_checked(rows))
            except (RuntimeError, tk.TclError):
                pass                                      # the launcher was closed meanwhile
        threading.Thread(target=work, daemon=True).start()

    def _pc_checked(self, rows: list[dict]) -> None:
        self.pc_rows, self._pc_checking = rows, False
        self.refresh_status()
        then, self._pc_then = self._pc_then, None
        if then:
            then()

    def on_easy_build(self) -> None:
        """Build tab > Quick build > Build: the step-by-step Build window (build_window.py)."""
        if self.build_win is not None and self.build_win.alive():
            self.build_win.lift()
            return
        self.build_win = build_window.BuildWindow(self)

    def _files_ok(self) -> bool:
        return game_files_check(self.root_dir)[0]

    def _dump_version(self) -> str:
        return game_version(_resolve_exefs() / "main")[0]

    def _step_name(self, key: str) -> str:
        if key.startswith("install:"):
            names = {r["fix"]: r["name"] for r in self.pc_rows or [] if r["fix"]}
            return "Install " + names.get(key[8:], key[8:])
        return EASY_STEP_NAMES[key]

    def _easy_start(self, plan: list[str], kind: str = "build", then=None) -> None:
        """Run the steps of plan one after another (the pipeline); then(ok) when the chain ends."""
        if self.task or self._easy_running or not plan:
            return
        names = {r["fix"]: r["name"] for r in self.pc_rows or [] if r["fix"]}
        steps = [self._easy_step(k, names) for k in plan]
        self._easy_running, self._easy_kind, self._easy_then = True, kind, then
        self._easy_total = len(steps)
        self.pipeline = list(steps[1:])
        self.log(f"[build] {len(steps)} step(s): " + ", ".join(plan), "system")
        steps[0]()

    def _easy_step(self, key: str, names: dict):
        """A callable that starts one step of the plan (the pipeline runs it after the previous one succeeded)."""
        def mark():
            n = self._easy_total - len(self.pipeline)
            self.easy_note_var.set(f"Step {n} of {self._easy_total}: " + (
                f"installing {names.get(key[8:], key[8:])}" if key.startswith("install:") else
                EASY_STEP_NAMES[key][0].lower() + EASY_STEP_NAMES[key][1:]))
            self.btn_easy.configure(text="Building…")

        def run():
            mark()
            pc_check.refresh_path()                       # a tool installed by an earlier step is found
            if key.startswith("install:"):
                tool = key[8:]
                self._start(f"install-{tool}", pc_check.winget_cmd(tool),
                            title=f"Installing {names.get(tool, tool)} (Windows may ask for permission)")
            elif key == "recompile":
                self._recompile_now()
            elif key == "xlate":
                self.on_build_xlate()
            elif key == "build":
                self._build(fast=False)                   # Easy Build always makes the fast-running game
            elif key == "speed":
                self._start_speed_profile()
            elif key == "shaders":
                self.on_shaders()
            if self.task is None and self._easy_running:  # the step could not start (its error is in the log)
                self.pipeline.clear()
                self._easy_finished(False)
        run._easy_key = key                               # (the Build window counts the steps still waiting)
        return run

    def _easy_finished(self, ok: bool) -> None:
        self._easy_running = False
        then, self._easy_then = self._easy_then, None
        if self._easy_kind == "install":
            self.log("[build] build tools installed" if ok else "[build] installing stopped", "good" if ok else "warn")
        elif ok:
            self.log("[build] done: ready to play", "good")
            self.set_status("Build finished", "good")
        else:
            self.log("[build] stopped before the end; press Build again to continue from there", "warn")
        self.refresh_status()
        if then:
            then(ok)
        if self._easy_kind == "build":
            self._run_pc_check()                          # refreshes the checklist

    def on_build(self) -> None:
        self._build(self.var_fast.get())

    def _build(self, fast: bool) -> None:
        env = {"SW_OPT": "/Od"} if fast else {}
        jobs, big = self.var_jobs.get().strip(), self.var_big_jobs.get().strip()
        if jobs.isdigit() and int(jobs) > 0:
            env["SW_JOBS"] = jobs
        if big.isdigit() and int(big) > 0:
            env["SW_BIG_JOBS"] = big
        self._start("build", [sys.executable, "-u", str(self.work / "build.py")], env_extra=env,
                    title="Building the game")

    # -- updates (updater.py: GitHub releases of LodeStar) ---------------------------------------------------------
    def _check_update(self) -> None:
        def work():
            info = updater.check()
            self.root.after(0, lambda: self._show_update(info))
        threading.Thread(target=work, daemon=True).start()

    def _show_update(self, info: dict) -> None:
        if not info.get("available"):
            if info.get("error"):
                self.log(f"[update] no update check: {info['error']}", "system")
            return
        self.update_info = info
        self.btn_update.configure(text=updater.BUTTON[info["kind"]])
        self.btn_update.pack(side="left", padx=(ui.SPACE["sm"], 0), before=self.btn_stop)
        what = {"launcher": "only the launcher changed - no rebuild",
                "rebuild": "the game runtime changed - the game is rebuilt (a few minutes)",
                "recompile": "the recompiler changed - the game's code is translated again and rebuilt"}[info["kind"]]
        self.log(f"[update] LodeStar {info['version']} is available ({what})", "system")
        self.status_lbl.set(f"Update {info['version']}", "accent")

    def on_update(self) -> None:
        info = self.update_info
        if not info or self.task:
            return
        what = {"launcher": "Only the launcher changes: nothing is rebuilt.",
                "rebuild": "The game runtime changed: after the update the game is rebuilt (a few minutes).",
                "recompile": "The recompiler changed: after the update the game's code is translated again and "
                             "rebuilt (10-30 minutes)."}[info["kind"]]
        notes = (info.get("notes") or "").strip()
        if not messagebox.askyesno(f"Update to {info['version']}",
                                   f"LodeStar {info['current']} -> {info['version']}\n\n{what}\n\nYour game files, mods, "
                                   "settings, saves and built game are kept. The launcher closes and starts again."
                                   + (f"\n\nWhat's new:\n{notes[:600]}" if notes else "")):
            return
        self._download_and_apply(info)

    def _download_and_apply(self, info: dict) -> None:
        """Download a release (updater.check / updater.switch_info), then hand over to the update helper."""
        self.btn_update.configure(state="disabled")
        self.task_var.set("Downloading the update...")

        def work():
            try:
                z = updater.download(info, lambda d, t: self.root.after(0, lambda: self.task_var.set(
                    f"Downloading the update... {d / 2**20:.1f} of {t / 2**20:.1f} MB" if t else "Downloading the update...")))
                self.root.after(0, lambda: self._apply_update(z, info))
            except (OSError, ValueError) as e:
                self.root.after(0, lambda e=e: (messagebox.showerror("Update", f"The update could not be downloaded: {e}"),
                                            self.btn_update.configure(state="normal"), self.task_var.set("Nothing running")))
        threading.Thread(target=work, daemon=True).start()

    def _apply_update(self, zip_path, info: dict) -> None:
        self._store_settings()
        updater.start_apply(zip_path, info, self.root_dir)
        self.root.destroy()

    def _after_update(self) -> None:
        """Settings/pending_update.json (written by the update helper): the build the update needs, once."""
        p = self.root_dir / "Settings" / "pending_update.json"
        try:
            d = json.loads(p.read_text(encoding="utf-8"))
            p.unlink()
        except (OSError, ValueError):
            return
        kind = d.get("kind", "launcher")
        self.log(f"[update] updated to {d.get('version')} ({d.get('files', '?')} files)", "system")
        if d.get("removed"):                                      # a rollback across a game change
            self.log(f"[update] the built game was from the newer version and was deleted: {', '.join(d['removed'])}",
                     "system")
        if kind == "launcher" or not game_files_check(self.root_dir)[0]:
            return                                                # nothing to build, or no game files to build from
        steps = []
        if kind == "recompile":
            steps.append(self._recompile_now)
        steps.append(self.on_build_xlate)                         # the translator may have changed too
        steps.append(self.on_build)
        self.pipeline = steps[1:]
        self.log(f"[update] rebuilding the game after the update ({len(steps)} step(s))", "system")
        steps[0]()

    def on_clean_build(self) -> None:
        if not messagebox.askyesno("Clean rebuild", "Delete all compiled objects and rebuild "
                                   "everything? This takes much longer than a normal build."):
            return
        shutil.rmtree(self.out_dir / "obj", ignore_errors=True)
        shutil.rmtree(self.work / "lto_cache", ignore_errors=True)   # ThinLTO's link cache
        self.on_build()

    def _run_args(self) -> tuple[list[str], dict]:
        try:
            dispatch = str(int(self.var_dispatch.get().strip() or "0", 0))
        except ValueError:
            dispatch = "0"
        env = {}
        wd = self.var_watchdog.get().strip()
        if wd.isdigit() and int(wd) > 0:
            env["SW_WATCHDOG"] = wd
        if self.var_debug.get():
            env["SW_DEBUG"] = "1"
        if self.var_trace.get():
            env["SW_TRACE_DISPATCH"] = "1"
        if self.var_profile.get():
            env["SW_PROFILE"] = "1"
        st = self.settings
        size = str(st.get("window_size", "")).strip().lower().replace(" ", "")
        if re.fullmatch(r"\d{3,4}x\d{3,4}", size):
            env["SW_WINDOW_SIZE"] = size
        if st.get("fullscreen"):
            env["SW_FULLSCREEN"] = "1"
        env.update(fps_env(st.get("fps", "30")))
        env.update(render_env(st.get("render_res", RENDER_RES_CHOICES[0])))
        if adopt_ingame_settings(st, self.root_dir / "Settings"):   # the in-game menu's render distance
            _save_settings(st)
        env["SW_FPS_OVERLAY"] = str(perf_overlay_level(st.get("fps_overlay", "FPS")))
        env.update(aniso_env(st.get("anisotropy", "16x")))
        env.update(res_scale_env(st.get("res_scale", "Original")))
        env.update(picture_env(st))
        env["SW_DLAA"] = "1" if st.get("dlaa") == "On" else "0"
        if st.get("dlaa") == "On" and not (self.out_dir / "nvngx_dlss.dll").is_file():
            src = find_dlss_dll()
            if src:
                try:
                    shutil.copy2(src, self.out_dir / "nvngx_dlss.dll")
                    self.log(f"DLAA: copied nvngx_dlss.dll from {src.parent}")
                except OSError as e:
                    self.log(f"DLAA: could not copy {src}: {e}")
            else:
                self.log("DLAA: no nvngx_dlss.dll found on this PC (put one next to LodeStar Game.exe); DLAA stays off")
        env.update(vsync_env(st.get("vsync", "On")))
        env.update(draw_distance_env(st.get("draw_distance", DRAW_DISTANCE_CHOICES[0])))
        env.update(detail_distance_env(st.get("detail_distance", DRAW_DISTANCE_CHOICES[0])))
        env.update(npc_distance_env(st.get("npc_distance", NPC_DISTANCE_CHOICES[0])))
        env.update(shadow_env(st.get("shadow_quality", SHADOW_CHOICES[0])))
        env.update(framegen_env(st.get("frame_gen", FRAMEGEN_CHOICES[0])))
        env.update(cpu_env(str(st.get("cpu_mode", "multi")), str(st.get("cpu_cores", "auto")), os.cpu_count()))
        env.update(audio_env(st.get("audio_on", True), st.get("audio_volume", 100)))
        env.update(mp_env(st.get("mp_mode", "Off"), st.get("mp_address", ""), st.get("mp_port", MP_PORT),
                          st.get("mp_name", "")))
        try:
            env.update(controls_ui.game_env(self.root_dir / "Settings", self.out_dir))
        except OSError:
            pass                                    # default keys / controller layout
        if st.get("gpu") in ("vulkan", "null"):
            env["SW_GPU"] = st["gpu"]
        if st.get("pipe_prewarm"):
            env["TOTK_PIPE_PREBUILD"] = "1"          # experimental boot prewarm of recorded pipelines
        if st.get("ipc_log"):
            env["SW_IPC_LOG"] = "1"
        if st.get("romfs_log"):
            env["SW_ROMFS_LOG"] = "1"
        if st.get("oq_force"):
            env["SW_OQ_FORCE"] = "1"
        env.update(mods_cfg.game_env(self.root_dir / "Settings"))   # Config/mods.json (Mods window)
        romfs = _resolve_romfs()                    # the RomFS folder chosen in the launcher (Config/config.json)
        if romfs and romfs.is_dir():
            env["SW_ROMFS"] = str(romfs)
        if str(st.get("peek", "")).strip():
            env["SW_PEEK"] = str(st["peek"]).strip()
        args = ["--max-dispatch", dispatch]
        if str(st.get("watch", "")).strip():
            args += ["--watch", str(st["watch"]).strip()]
        return args, env

    def on_play(self) -> None:
        ok, text, dest = romfs_check(_resolve_romfs(), self.root_dir)
        if not ok:
            more = "\n\nImport a complete dump with 'Import game files' (Game files card)." if dest else ""
            messagebox.showerror("Game files incomplete", "RomFS: " + text + more)
            return
        dump, built = self._dump_version(), built_game_version(self.work / "gen")[0]
        if dump and built and dump != built:
            # the built game's code must match the game files: 1.0.0 code on 1.1.1 data (or the other way) starts
            # but runs half broken
            if messagebox.askyesno(
                    "Game version changed",
                    f"Your game files are version {dump}, but the built game is {built}. They have to match, or the "
                    f"game runs with errors.\n\nBuild the game for {dump} now? (about 15 minutes)"):
                self.on_easy_build()
            return
        self._store_settings()
        args, env = self._run_args()
        self.result_var.set("Running...")
        self.tracker = BootTracker()
        self._prewarm_shown = False
        self._start("play", [str(self.exe), "--real-start", *args], cwd=self.out_dir, env_extra=env,
                    title="Game running")
        self._paint_stages()

    def on_reloc_audit(self) -> None:
        self._start("audit", [str(self.exe), "--reloc-audit", "--max-dispatch", "100000"],
                    cwd=self.out_dir, title="Relocation audit")

    @property
    def xlate_dll(self) -> Path:
        return self.work / "xlate" / "sw_xlate.dll"

    # -- shaders ---------------------------------------------------------------------
    def _shader_dir(self) -> Path:
        return self.out_dir / "shader-cache"

    def _refresh_shader_status(self) -> None:
        if not self.exe.is_file():
            self.shader_var.set("Build the game first (step 3).")
            return
        st = shader_prep.cache_status(self._shader_dir(), shader_prep.translator_id(self.xlate_dll), self.gpu_key)
        self.shader_var.set(st["text"])
        if not (self.task and self.task.name.startswith("shaders")):
            self.btn_shaders.configure(text=st["button"])
        if not self._gpu_probe_started:
            self._gpu_probe_started = True
            threading.Thread(target=self._gpu_probe, daemon=True).start()

    def _gpu_probe(self) -> None:
        """GPU/driver identity (a Vulkan device is opened for a moment), to notice driver updates."""
        try:
            r = subprocess.run([str(self.exe), "--gpu-info"], cwd=self.out_dir, capture_output=True, text=True,
                               timeout=60, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            key = shader_prep.gpu_key_from_output(r.stdout)
        except (OSError, subprocess.SubprocessError):
            key = ""
        if key:
            self.gpu_key = key
            try:
                self.root.after(0, self._refresh_shader_status)
            except (RuntimeError, tk.TclError):
                pass                                    # the launcher was closed meanwhile

    def _store_prewarm(self) -> None:
        self.settings["pipe_prewarm"] = bool(self.var_prewarm.get())
        self._store_settings()

    def _shader_env(self) -> dict:
        return {"SW_PREP_XLATE_ID": shader_prep.translator_id(self.xlate_dll)}

    def on_shaders(self) -> None:
        """Build / Rebuild: census of the game files, then --prepare-shaders. Refresh (driver changed only):
        --warm-shaders. Every step leaves the existing cache valid when it fails or is stopped."""
        if not self.exe.is_file():
            return
        st = shader_prep.cache_status(self._shader_dir(), shader_prep.translator_id(self.xlate_dll), self.gpu_key)
        if st["state"] == "refresh":
            self.shader_progress = shader_prep.ShaderPrepProgress(warm_only=True)
            self.btn_shaders.configure(text="Building Shaders...")
            self._start("shaders", [str(self.exe), "--warm-shaders"], cwd=self.out_dir,
                        env_extra=self._shader_env(), title="Refreshing shaders (driver cache)")
            return
        self.shader_progress = shader_prep.ShaderPrepProgress()
        self.btn_shaders.configure(text="Building Shaders...")
        self.pipeline.insert(0, self._shaders_prepare)     # ahead of any steps still waiting (Easy Build)
        self._start("shaders-scan", [sys.executable, "-u", str(self.root_dir / SYSTEM_DIR / "Engine" / "Tools" / "shader_census.py"),
                                    "--out", str(self._shader_dir())],   # RomFS: Config/config.json, as the census reads it
                    title="Building shaders: scanning game files")

    def _shaders_prepare(self) -> None:
        self._start("shaders", [str(self.exe), "--prepare-shaders"], cwd=self.out_dir, env_extra=self._shader_env(),
                    title="Building shaders: translating")

    def on_build_xlate(self) -> None:
        """Shader translator (Ryujinx's, MIT) built with Roslyn against the installed .NET runtime."""
        self._start("xlate", [sys.executable, "-u", str(self.root_dir / SYSTEM_DIR / "Engine" / "Tools" / "build_xlate.py")],
                    title="Building shader translator")

    def on_test_frame(self) -> None:
        """Run the game until it presents a frame, screenshot the window, open the picture."""
        self._start("shoot", [sys.executable, "-u", str(self.root_dir / SYSTEM_DIR / "Engine" / "Tools" / "run_and_shoot.py")],
                    title="Test frame (run + screenshot)")
        self._open_shot_after = True

    def on_tests(self) -> None:
        self._start("tests", [sys.executable, "-m", "pytest", "System/Engine/Tests", "System/tests", "-q"],
                    title="Running tests")

    def on_stop(self) -> None:
        self.pipeline.clear()
        if self.task:
            self.log(f"[launcher] stopping {self.task.name}...", "system")
            self.task.stop()

    def on_clear_log(self) -> None:
        self.all_lines.clear()
        self._refilter()

    def on_copy_errors(self) -> None:
        errs = [t for t, tag in self.all_lines if tag == "error"]
        self.root.clipboard_clear()
        self.root.clipboard_append("\n".join(errs) if errs else "(no errors)")
        self.log(f"[launcher] copied {len(errs)} error line(s) to the clipboard", "system")

    def _open(self, path: Path) -> None:
        if sys.platform == "win32":
            os.startfile(str(path))  # noqa: S606 - opening a local folder/file
        else:
            subprocess.Popen(["xdg-open", str(path)])

    def on_open_build(self) -> None:
        self.out_dir.mkdir(parents=True, exist_ok=True)
        self._open(self.out_dir)

    def on_open_log(self) -> None:
        logs = sorted((self.out_dir / "logs").glob("*.log"))
        if logs:
            self._open(logs[-1])
        else:
            self.log("[launcher] no log files yet", "system")

    def _choose_dir(self, key: str, title: str) -> None:
        path = filedialog.askdirectory(title=title, initialdir=str(self.root_dir))
        if not path:
            return
        cfg = _load_config()
        p = Path(path).resolve()
        try:
            cfg[key] = str(p.relative_to(self.root_dir)).replace("\\", "/")
        except ValueError:
            cfg[key] = str(p)
        _save_config(cfg)
        self.refresh_status()

    def on_select_exefs(self) -> None:
        self._choose_dir("exefs_dir", "Select the extracted ExeFS folder")

    def on_import_dump(self) -> None:
        """Your own already-extracted dump (no decryption here, no keys): a folder holding exefs/ and romfs/ - from
        your console (nxdumptool: ExeFS / RomFS dump) or an emulator's 'Dump RomFS / ExeFS'.  Both are checked, then
        used where they are or copied into Game/ (ask_import_mode; copy_dump)."""
        src = filedialog.askdirectory(title="Folder with your extracted game files (holds exefs and romfs)",
                                      initialdir=str(self.root_dir))
        if not src:
            return
        found = find_dump(Path(src))
        if not found["exefs"] or not found["romfs"]:
            messagebox.showerror("Import game files", found["why"] + "\n\nPick the folder that holds both an exefs "
                                 "folder (main, main.npdm, sdk, subsdk...) and a romfs folder (bin, system_resource).")
            return
        ok, text, _dest = romfs_check(found["romfs"], self.root_dir)
        if not ok:
            messagebox.showerror("Import game files", "RomFS: " + text)
            return
        ver = exefs_version(found["exefs"])
        if ver not in SUPPORTED_VERSIONS and not messagebox.askyesno(
                "Import game files", f"This ExeFS is game version {ver}, but LodeStar supports "
                f"{' and '.join(SUPPORTED_VERSIONS)} (the frame-rate fixes are made for them). Import anyway?"):
            return
        mode = ask_import_mode(self.root)
        if not mode:
            return
        game = self.root_dir / "Game"
        if mode == "place":
            use_dump_in_place(found)
            self.log(f"[import] using {found['exefs']} + {found['romfs']} where they are (nothing copied), "
                     f"game version {ver}", "system")
            offer_delete_copies(self.root, self.root_dir, found)
            self.refresh_status()
            return

        def work():
            try:
                copy_dump(found, self.root_dir, lambda t: self.root.after(0, lambda: self.log(t, "system")))
                self.root.after(0, lambda: (self.log(f"[import] done: game version {ver}", "system"), self.refresh_status()))
            except OSError as e:
                self.root.after(0, lambda e=e: messagebox.showerror("Import game files", f"Copying failed: {e}"))
        self.log(f"[import] {found['exefs']} + {found['romfs']} -> {game}", "system")
        self._importing = True

        def copy():
            try:
                work()
            finally:
                self.root.after(0, lambda: setattr(self, "_importing", False))
        threading.Thread(target=copy, daemon=True).start()

    def on_select_romfs(self) -> None:
        self._choose_dir("romfs_dir", "Select the extracted RomFS folder")

    def _on_tk_error(self, exc_type, exc, tb) -> None:
        import traceback
        for line in "".join(traceback.format_exception(exc_type, exc, tb)).splitlines():
            self.log(line, "error")
        self.set_status("Launcher error (see log)", "error")

    def on_uninstall(self, parent=None) -> None:
        """Start the installer's uninstaller (unins000.exe in the install folder; it removes the whole folder after
        asking about the saves) and close the launcher so its files are free.  A copy that was not installed with
        LodeStar-Setup.exe (a clone, the portable zip) has no uninstaller: deleting its folder removes it."""
        unins = sorted(self.root_dir.glob("unins*.exe"))
        if not unins:
            messagebox.showinfo("Uninstall", "This copy of LodeStar was not installed with the installer, so there is "
                                f"nothing to uninstall: delete the folder\n\n{self.root_dir}\n\nto remove it (keep a copy "
                                "of System\\build_work\\out\\save first if you want your saves).", parent=parent)
            return
        if self.task:
            messagebox.showerror("Uninstall", f"'{self.task.name}' is running. Stop it first.", parent=parent)
            return
        if not messagebox.askyesno("Uninstall LodeStar", "Uninstall LodeStar? The uninstaller asks about your saves "
                                   "next, then removes the whole folder.", parent=parent):
            return
        self._store_settings()
        try:
            subprocess.Popen([str(unins[-1])], cwd=str(self.root_dir.parent))
        except OSError as e:
            messagebox.showerror("Uninstall", f"The uninstaller could not start: {e}", parent=parent)
            return
        self.root.destroy()

    def on_close(self) -> None:
        if self.task and not messagebox.askyesno("Quit", f"'{self.task.name}' is running. Stop it and quit?"):
            return
        if self.task:
            self.task.stop()
        self._store_settings()
        self.root.destroy()


def main() -> None:
    if sys.platform == "win32":
        try:
            import ctypes
            ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("LodeStar.Launcher")
        except (OSError, AttributeError):
            pass
    root = tk.Tk()
    root.withdraw()            # hidden until it is built at its real size (no small empty window at start)
    LauncherApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
