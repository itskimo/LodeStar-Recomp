"""pc_check.VsInstallProgress: the C++ compiler install's progress, from the Visual Studio installer's own logs
(line formats copied from a real install: dd_setup_<time>.log and the Windows SDK's winsdksetup log)."""
import importlib.util
import time
from pathlib import Path

_spec = importlib.util.spec_from_file_location("pc_check", Path(__file__).resolve().parents[1] / "launcher" / "pc_check.py")
pc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pc)

PKGS = ["Microsoft.VC.Tools,version=14.52", "Microsoft.VC.CRT,version=14.52", "Win11SDK_10.0.26100,version=10.0.26100.18"]


def plan(p):
    return f"[3138:0009][2026-12-04T15:54:54] Package: {p}, CurrentState: Absent, RequestedState: Present, PlannedAction: Install.\n"


def dl(p):
    return f'[3138:0028][2026-12-04T15:55:24] END: Downloading package "{p}"\n'


def inst(p):
    return f'[3138:0009][2026-12-04T15:55:36] END: Installing "{p}"\n'


def sdk_plan(n, execute="Install"):
    return f"[232C:1A28][2026-12-04T15:56:15]i201: Planned package: package_{n}, state: Absent, execute: {execute}, rollback: None\n"


def sdk_done(n):
    return f"[232C:1A28][2026-12-04T15:57:06]i319: Applied execute package: package_{n}, result: 0x0, restart: None\n"


def test_progress_through_download_install_and_sdk(tmp_path):
    (tmp_path / "windowssdk").mkdir()
    v = pc.VsInstallProgress(time.time() - 10, temp=tmp_path, cache=tmp_path / "cache")
    v.poll()
    assert v.fraction == 0 and "ready" in v.describe()                        # no log yet
    main = tmp_path / "dd_setup_20261204155451.log"
    (tmp_path / "dd_setup_20261204155451_001_Microsoft.VC.Tools.log").write_text(plan(PKGS[0]))  # a package log: ignored
    seen = []

    def add(text, sdk=False):
        f = tmp_path / "windowssdk" / "dd_setup_20261204155451_145_Win11SDK.winsdksetup_1.log" if sdk else main
        with open(f, "a", encoding="utf-8") as h:
            h.write(text)
        v.poll()
        seen.append(v.fraction)

    add("".join(plan(p) for p in PKGS) + "[3138:0009] Package: Other, PlannedAction: None.\n")
    assert v.total == 3 and v.has_sdk
    add(dl(PKGS[0]) + dl(PKGS[1]) + inst(PKGS[0]) + inst(PKGS[0]))          # a package logged twice counts once
    assert v.downloaded == 2 and v.installed == 1 and "Downloading the compiler: 2 of 3" in v.describe()
    add(dl(PKGS[2]) + inst(PKGS[1]) + "[3138:0009] Started: Installing Win11SDK_10.0.26100\n")
    assert "Windows SDK" in v.describe()
    add(sdk_plan("A") + sdk_plan("B") + sdk_plan("C", execute="None"), sdk=True)
    assert v.sdk_total == 2 and "0 of 2" in v.describe()
    add(sdk_done("A"), sdk=True)
    assert "1 of 2" in v.describe()
    add(sdk_done("B"), sdk=True)
    add(inst(PKGS[2]))
    assert v.fraction == 1.0 and v.describe() == "Finishing..."
    assert all(a <= b for a, b in zip(seen, seen[1:]))                       # never goes back


def test_half_written_line_waits(tmp_path):
    v = pc.VsInstallProgress(time.time() - 10, temp=tmp_path, cache=tmp_path / "cache")
    main = tmp_path / "dd_setup_20261204155451.log"
    main.write_text(plan(PKGS[0]) + plan(PKGS[1]) + 'END: Downloading package "Microsoft.VC.To')
    v.poll()
    assert v.downloaded == 0
    with open(main, "a") as h:
        h.write('ols,version=14.52"\n')
    v.poll()
    assert v.downloaded == 1 and not v.has_sdk and v.fraction == 0.25     # without the SDK: half download, half install


def test_old_logs_are_ignored(tmp_path):
    import os
    old = tmp_path / "dd_setup_20250101000000.log"
    old.write_text(plan(PKGS[0]) + dl(PKGS[0]))
    os.utime(old, (time.time() - 3600, time.time() - 3600))
    v = pc.VsInstallProgress(time.time(), temp=tmp_path, cache=tmp_path / "cache")
    v.poll()
    assert v.log is None and v.total == 0
