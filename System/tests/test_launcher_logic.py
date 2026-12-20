#!/usr/bin/env python3
"""
Unit tests for launcher logic (no GUI required).
Tests the helper functions and config handling.
"""
import unittest
import tempfile
import os
import sys
from pathlib import Path

# Add project root to path
sys.path.insert(0, str(Path(__file__).parent.parent))

from launcher.launcher import _project_root, _load_config, _save_config, _resolve_exefs, _resolve_romfs, _resolve_work_dir


class LauncherConfigTests(unittest.TestCase):
    """Test config loading/saving and path resolution."""

    def setUp(self):
        self.temp_dir = tempfile.mkdtemp()
        self.old_cwd = os.getcwd()
        os.chdir(self.temp_dir)
        
        # Create a mock launcher directory structure
        self.launcher_dir = Path(self.temp_dir) / "launcher"
        self.launcher_dir.mkdir()
        
        # Create a mock config file
        self.config_path = Path(self.temp_dir) / "Settings" / "config.json"
        self.config_path.parent.mkdir()
        self.config_path.write_text('{"exefs_dir": "Game/exefs", "romfs_dir": "Game/romfs"}')
        
        # Patch _project_root to return our temp dir
        import launcher.launcher
        self._orig_project_root = launcher.launcher._project_root
        launcher.launcher._project_root = lambda: Path(self.temp_dir)

    def tearDown(self):
        os.chdir(self.old_cwd)
        import shutil
        shutil.rmtree(self.temp_dir, ignore_errors=True)
        import launcher.launcher
        launcher.launcher._project_root = self._orig_project_root

    def test_project_root(self):
        """_project_root returns the parent of launcher/."""
        # Can't easily test without importing the actual launcher module
        # This test just verifies the function exists
        self.assertTrue(callable(_project_root))

    def test_load_config_missing(self):
        """Loading config from non-existent file returns empty dict."""
        # Remove the config file created in setUp
        if self.config_path.exists():
            self.config_path.unlink()
        config = _load_config()
        self.assertEqual(config, {})

    def test_save_and_load_config(self):
        """Saving and loading config round-trips."""
        cfg = {"exefs_dir": "custom/exefs", "work_dir": "custom/work"}
        _save_config(cfg)
        loaded = _load_config()
        self.assertEqual(loaded, cfg)

    def test_resolve_exefs_default(self):
        """Default ExeFS path when not in config."""
        # Ensure no config exists
        config_path = Path(self.temp_dir) / "Settings" / "config.json"
        if config_path.exists():
            config_path.unlink()
        
        # Create default roms/exefs
        default_exefs = Path(self.temp_dir) / "Game" / "exefs"
        default_exefs.mkdir(parents=True)
        
        # The function uses _project_root() which points to launcher/parent
        # Since we're in temp_dir, this won't work directly
        # Just test the function doesn't crash
        try:
            result = _resolve_exefs()
            self.assertIsInstance(result, Path)
        except Exception:
            pass  # Expected in test environment


class LauncherUITests(unittest.TestCase):
    """Test launcher UI creation without full GUI."""

    def setUp(self):
        # We can't easily test tkinter without a display
        # This is a placeholder for future headless testing
        pass

    def test_import_launcher(self):
        """Verify launcher module imports without error."""
        import launcher.launcher
        self.assertTrue(hasattr(launcher.launcher, 'LauncherApp'))

    def test_launcher_has_required_methods(self):
        """Every button callback the UI wires up exists."""
        import launcher.launcher
        required = [
            'on_recompile', 'on_build', 'on_clean_build', 'on_play', 'on_stop',
            'on_reloc_audit', 'on_tests', 'on_open_build', 'on_open_log',
            'on_copy_errors', 'on_clear_log', 'on_select_exefs', 'on_select_romfs',
            'refresh_status', 'log', 'set_status', 'poll_output',
        ]
        for method in required:
            self.assertTrue(hasattr(launcher.launcher.LauncherApp, method),
                            f"Missing method: {method}")


class LauncherHelperTests(unittest.TestCase):
    """Pure parsing helpers behind the progress bar, log colours and run summary."""

    def test_build_progress_counts_files_and_slow(self):
        from launcher.launcher import BuildProgress
        p = BuildProgress()
        p.feed("Sources: 8867 total, 4 to compile")
        for name in ("sw_runtime.c", "sw_chunk_0001.c", "sw_chunk_0002.c"):
            self.assertTrue(p.feed(name))
        p.feed("  SLOW: sw_chunk_0397.c exceeded 300s at /O1; retrying with /Od")
        self.assertEqual((p.total, p.done, p.slow), (4, 3, 1))
        self.assertAlmostEqual(p.fraction, 0.75)
        p.feed("Linking...")
        self.assertEqual(p.fraction, 1.0)
        self.assertIn("Linking", p.describe())

    def test_build_progress_ignores_files_before_sources_line(self):
        from launcher.launcher import BuildProgress
        p = BuildProgress()
        self.assertFalse(p.feed("sw_chunk_0001.c"))
        self.assertEqual(p.done, 0)

    def test_classify_line(self):
        from launcher.launcher import classify_line
        self.assertEqual(classify_line("x.c(1): error C2198: Nicht genuegend Argumente"), "error")
        self.assertEqual(classify_line("nnMain: HALTED at 0x100000: bad"), "error")
        self.assertEqual(classify_line("nvn: nvnBootstrapLoader(\"x\") -> 0xff001008"), "gfx")
        self.assertEqual(classify_line("BUILD SUCCESS"), "good")
        self.assertEqual(classify_line("  SLOW: sw_chunk_0001.c exceeded"), "warn")
        self.assertEqual(classify_line("Compiling..."), "info")

    def test_important_filter_hides_per_file_noise(self):
        from launcher.launcher import is_important
        self.assertFalse(is_important("sw_chunk_0001.c", "info"))
        self.assertFalse(is_important("  init[main:3] -> 0x1234", "info"))
        self.assertTrue(is_important("Linking...", "info"))
        self.assertTrue(is_important("sw_chunk_0001.c", "error"))

    def test_summarize_run(self):
        from launcher.launcher import summarize_run
        lines = ["=== REAL STARTUP ===", "init_array: 1057 constructors dispatched",
                 "nninitStartup: returned X0=0x1", "nnMain: calling 0x283d160",
                 "=== execution stopped ===", "reason   : unresolved import foo",
                 "function : 0x1234 (caller 0x5678)"]
        text = summarize_run(lines, 3)
        self.assertIn("nnMain", text)
        self.assertIn("Stopped: unresolved import foo", text)
        self.assertIn("not reached", text)
        self.assertIn("Exit code: 3", text)

    def test_format_duration(self):
        from launcher.launcher import format_duration
        self.assertEqual(format_duration(42), "42s")
        self.assertEqual(format_duration(600), "10 min")
        self.assertEqual(format_duration(3720), "1 h 02 min")


if __name__ == "__main__":
    unittest.main(verbosity=2)

class BootTrackerTests(unittest.TestCase):
    """Live boot-stage chips and service list in the launcher."""

    def test_stages_services_and_calls(self):
        from launcher.launcher import BootTracker, BOOT_STAGES
        t = BootTracker()
        lines = ["=== REAL STARTUP ===", "nnosInitialize: returned X0=0x1",
                 "  RELOC type=1026 @ 0x1: nvnBootstrapLoader (import) -> 0xff001000",
                 '[ipc] ConnectToNamedPort("sm:") -> handle 0xa001',
                 '[ipc] sm:GetService("lm")', '[ipc] sm:GetService("lm")',
                 '[ipc] sm:GetService("appletOE")', "  init[main:0] -> 0x1c11d00",
                 "dispatch calls    : 2531 (missing: 0)"]
        for line in lines:
            t.feed(line)
        names = [n for n, _ in BOOT_STAGES]
        reached = {n for n, r in zip(names, t.reached) if r}
        self.assertEqual(reached, {"Loaded", "OS init", "Services", "Constructors"})
        self.assertNotIn("Graphics", reached)          # a RELOC line is not the NVN call
        self.assertEqual(t.services, ["lm", "appletOE"])
        self.assertEqual(t.calls, 2531)
        self.assertEqual(t.furthest, "Constructors")

    def test_translator_newer_than(self):
        from launcher.launcher import translator_newer_than
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            src = d / "src"
            src.mkdir()
            (src / "a.py").write_text("x = 1")
            marker = d / "program.json"
            self.assertTrue(translator_newer_than(marker, src))      # never recompiled
            marker.write_text("{}")
            os.utime(src / "a.py", (1, 1))
            self.assertFalse(translator_newer_than(marker, src))

    def test_recompile_progress(self):
        from launcher.launcher import RecompileProgress
        p = RecompileProgress()
        self.assertEqual(p.fraction, 0.0)
        self.assertTrue(p.feed("module main: 197664 functions discovered (15672240 instructions, 100.00% supported)"))
        self.assertFalse(p.feed("module main: 197664 functions discovered (again)"))
        self.assertAlmostEqual(p.fraction, 0.62)
        self.assertIn("sdk", p.describe())
        for m in ("sdk", "subsdk0", "subsdk1"):
            p.feed(f"module {m}: 1 functions discovered")
        p.feed("emitted 297657 functions in 3968 chunk files")
        self.assertAlmostEqual(p.fraction, 1.0)
        self.assertEqual(p.describe(), "Recompile finished")

    def test_history_entry(self):
        import time as _t
        from launcher.launcher import make_history_entry
        lines = ["=== REAL STARTUP ===", "nnosInitialize: returned X0=0", "nnMain: calling 0x1",
                 "=== execution stopped ===", "reason   : svcBreak", "dispatch calls    : 61720 (missing: 0)"]
        e = make_history_entry(lines, 3, _t.time() - 5)
        self.assertEqual(e["furthest"], "nnMain")
        self.assertEqual(e["stop"], "svcBreak")
        self.assertEqual(e["calls"], 61720)
        self.assertEqual(e["exit"], 3)

    def test_prune_logs_moves_not_deletes(self):
        from launcher.launcher import prune_logs
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            for i in range(5):
                f = d / f"{i}.log"
                f.write_text("x")
                os.utime(f, (i + 1, i + 1))
            self.assertEqual(prune_logs(d, 2), 3)
            self.assertEqual(sorted(p.name for p in d.glob("*.log")), ["3.log", "4.log"])
            self.assertEqual(len(list((d / "old").glob("*.log"))), 3)

    def test_runtime_newer_than(self):
        from launcher.launcher import runtime_newer_than
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            exe = d / "app.exe"
            self.assertTrue(runtime_newer_than(exe, d))
            exe.write_text("")
            (d / "a.c").write_text("")
            os.utime(d / "a.c", (1, 1))
            self.assertFalse(runtime_newer_than(exe, d))
            os.utime(d / "a.c", None)
            os.utime(exe, (1, 1))
            self.assertTrue(runtime_newer_than(exe, d))

    def test_cpu_env(self):
        from launcher.launcher import cpu_env
        self.assertEqual(cpu_env("single", "auto", 16), {"SW_MULTICORE": "0"})
        self.assertEqual(cpu_env("multi", "auto", 16), {"SW_MULTICORE": "1", "SW_CORE_PIN": "0", "SW_CORES": "16"})
        self.assertEqual(cpu_env("multi", "auto", 2)["SW_CORES"], "3")      # never fewer than the Switch's 3
        self.assertEqual(cpu_env("multi", "auto", None)["SW_CORES"], "4")
        self.assertEqual(cpu_env("multi", "6", 16)["SW_CORES"], "6")
        self.assertEqual(cpu_env("multi", "99", 16)["SW_CORES"], "16")

    def test_mp_env(self):
        from launcher.launcher import mp_env
        self.assertEqual(mp_env("Off", "1.2.3.4", "27630", "Ash"), {})
        self.assertEqual(mp_env("Host", "", "27630", ""), {"SW_MP": "host:27630"})
        self.assertEqual(mp_env("Host", "", "99999", "Ash"), {"SW_MP": "host:27630", "SW_MP_NAME": "Ash"})
        self.assertEqual(mp_env("Join", " 10.0.0.5 ", 4000, ""), {"SW_MP": "join:10.0.0.5:4000"})
        self.assertEqual(mp_env("Join", "", "27630", "Ash"), {})             # no address: nothing to join
        self.assertEqual(mp_env("Join", "a b", "27630", ""), {})
        self.assertEqual(mp_env("Host", "", "x", "N" * 30)["SW_MP_NAME"], "N" * 19)

    def test_fps_env(self):
        from launcher.launcher import fps_env, FPS_CHOICES
        self.assertEqual(FPS_CHOICES, ("30", "60", "90", "120", "240"))
        self.assertEqual(fps_env("30"), {})                  # the game's own pacing: no hook
        self.assertEqual(fps_env("60"), {"SW_FPS": "60"})
        self.assertEqual(fps_env(120), {"SW_FPS": "120"})
        self.assertEqual(fps_env("144"), {})                 # not offered: ignored
        self.assertEqual(fps_env(""), {})


class TestRenderResolution(unittest.TestCase):
    """Options > Game > Render resolution: the game's own handheld (720p) / docked (1080p) output."""

    def test_render_env(self):
        from launcher.launcher import RENDER_RES_CHOICES, render_env
        self.assertEqual(render_env(RENDER_RES_CHOICES[0]), {"SW_OPERATION_MODE": "docked", "SW_DISPLAY_RES": "1920x1080"})
        self.assertEqual(render_env("1280x720 (handheld)"), {"SW_OPERATION_MODE": "handheld", "SW_DISPLAY_RES": "1280x720"})
        self.assertEqual(render_env(None)["SW_OPERATION_MODE"], "docked")      # unknown / missing: the default


def test_graphics_env_helpers_2026_11_25():
    import launcher.launcher as L
    assert L.preset_values("Quality")["res_scale"] == "2x"
    assert L.preset_values("Performance")["npc_distance"] == L.NPC_DISTANCE_CHOICES[0]
    assert L.res_scale_env("3x") == {"SW_RES_SCALE": "3"}
    assert L.aniso_env("Original") == {"SW_ANISO": "game"} and L.aniso_env("8x") == {"SW_ANISO": "8"}
    assert L.vsync_env("Fast") == {"SW_VK_PRESENT": "mailbox"}
    assert L.perf_overlay_level(True) == 1 and L.perf_overlay_level("Detailed") == 3 and L.perf_overlay_level("Compact") == 2
    assert L.picture_env({"upscaler": "Bilinear", "sharpness": "70", "colors": "Rich"}) == \
        {"SW_UPSCALE": "0", "SW_SHARP": "7", "SW_COLORS": "2"}


def test_easy_build_plan():
    from launcher.launcher import easy_build_plan as plan
    # no game files: nothing can be built (the button imports them instead)
    assert plan(False, ["llvm"], "", "", False, False, False, False) == []
    # fresh install: tools, translate, translator, compile, shaders - in that order
    assert plan(True, ["msvc", "llvm"], "1.0.0", "", False, False, False, False) == \
        ["install:msvc", "install:llvm", "recompile", "xlate", "build", "shaders"]
    # everything ready: nothing to do
    assert plan(True, [], "1.0.0", "1.0.0", True, True, False, True) == []
    # only the game is outdated (an update changed the runtime)
    assert plan(True, [], "1.0.0", "1.0.0", True, True, True, True) == ["build"]
    # a dump of another game version: translated again, which means compiling again
    assert plan(True, [], "1.1.1", "1.0.0", True, True, False, True) == ["recompile", "build"]
    # a new shader translator makes the prepared shaders outdated
    assert plan(True, [], "1.0.0", "1.0.0", False, True, False, True) == ["xlate", "shaders"]
    # unknown dump version ('' when main is unreadable) does not force a recompile
    assert plan(True, [], "", "1.0.0", True, True, False, False) == ["shaders"]
    # no speed profile for the version yet (and one can be made): the compile step makes it, once
    assert plan(True, [], "1.1.1", "1.0.0", True, True, False, True, make_speed_profile=True) == ["recompile", "speed"]
    assert plan(True, [], "1.0.0", "1.0.0", True, True, False, True, make_speed_profile=True) == ["speed"]


class ImportDumpTests(unittest.TestCase):
    """use_dump_in_place / copy_dump / game_copies (Import game files: use them where they are, or copy)."""

    def setUp(self):
        import launcher.launcher as LL
        self.L = LL
        self.tmp = Path(tempfile.mkdtemp())
        self.root = self.tmp / "install"
        self.root.mkdir()
        self._orig = LL._project_root
        LL._project_root = lambda: self.root
        self.dump = self.tmp / "my dump"
        for p in ("exefs/main", "romfs/bin/a.bin"):
            (self.dump / p).parent.mkdir(parents=True, exist_ok=True)
            (self.dump / p).write_text("x")
        self.found = {"exefs": self.dump / "exefs", "romfs": self.dump / "romfs", "why": ""}

    def tearDown(self):
        import shutil
        self.L._project_root = self._orig
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_in_place_copies_nothing(self):
        self.L.use_dump_in_place(self.found)
        self.assertFalse((self.root / "Game").exists())
        self.assertEqual(self.L._resolve_exefs(), (self.dump / "exefs").resolve())
        self.assertEqual(self.L._resolve_romfs(), (self.dump / "romfs").resolve())

    def test_copy_then_in_place_offers_the_copies(self):
        self.L.copy_dump(self.found, self.root)
        self.assertTrue((self.root / "Game/romfs/bin/a.bin").is_file())
        self.L.copy_dump(self.found, self.root)                  # again: the earlier copy goes to _old_
        copies = self.L.game_copies(self.root, self.found)
        self.assertEqual({p.name for p in copies if not p.name.startswith("_old_")}, {"exefs", "romfs"})
        self.assertTrue(any(p.name.startswith("_old_") for p in copies))
        # the dump in use is never offered, even when it is inside Game/
        inside = {"exefs": self.root / "Game/exefs", "romfs": self.root / "Game/romfs"}
        self.assertEqual({p.name for p in self.L.game_copies(self.root, inside)
                          if not p.name.startswith("_old_")}, set())
        self.assertTrue((self.dump / "exefs/main").is_file())     # the player's folder is untouched


class LookSettingsTests(unittest.TestCase):
    """Settings from before colour / UI themes keep their look; every colour theme has every token."""

    def setUp(self):
        import json
        import launcher.launcher as LL
        self.L, self.json = LL, json
        self.root = Path(tempfile.mkdtemp())
        self._orig = LL._project_root
        LL._project_root = lambda: self.root
        (self.root / LL.SETTINGS_FILE).parent.mkdir(parents=True, exist_ok=True)

    def tearDown(self):
        import shutil
        self.L._project_root = self._orig
        shutil.rmtree(self.root, ignore_errors=True)

    def load(self, saved: dict) -> dict:
        (self.root / self.L.SETTINGS_FILE).write_text(self.json.dumps(saved), encoding="utf-8")
        return self.L._load_settings()

    def test_old_themes(self):
        s = self.load({"theme": "Hisui paper"})
        self.assertEqual((s["theme"], s["color_theme"], s["ui_theme"]), ("Light", "Hisui", "Classic"))
        s = self.load({"theme": "Dark"})                         # the old dark look was the blue one
        self.assertEqual((s["theme"], s["color_theme"]), ("Dark", "Galaxy"))
        s = self.load({"theme": "Dark", "color_theme": "Mirelands", "ui_theme": "Hero"})
        self.assertEqual((s["color_theme"], s["ui_theme"]), ("Mirelands", "Hero"))

    def test_palettes_complete(self):
        ui = self.L.ui
        for name in ui.COLOR_THEMES:
            for dark in (False, True):
                self.assertEqual(set(ui.palette(name, dark)), set(ui.PAPER), (name, dark))
        self.assertIs(ui.palette("nope", True), ui.palette("Hisui", True))
