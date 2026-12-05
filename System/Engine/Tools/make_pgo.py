"""Make the speed profile (PGO) for the game version in build_work/gen, then build the game with it.

    python Engine/Tools/make_pgo.py [--save <folder with main / backup / main2>] [--seconds 120] [--keep-build]

A speed profile counts which parts of the game's code run most; clang then optimises those parts (about +15 % fps
and far fewer slow frames).  It fits only the code of one game version, so there is one per version:
Engine/pgo/arceus_<version>.profdata (the build picks it by itself).  The profile holds call counts and function
names (sw_fn_<address>), no game code or data.

Steps (the launcher's Quick build runs this as one step when the version has no profile; Advanced: Speed profile):
  1. an instrumented game (SW_PGO=gen build: slower, counts the code it runs)
  2. it plays a generated route with a copy of the save (Engine/Tools/make_route.py: running, camera sweeps, full
     turns in the place the save starts), silent and off-screen; at the route's end the counts are written
  3. llvm-profdata merges them into the profile, which is checked (an empty profile would build fine but lose the gain)
  4. the normal build, optimised with the new profile (--keep-build: skip it)
The player's own save is never touched: the route uses a copy."""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

SYSTEM = Path(__file__).resolve().parents[2]
WORK = SYSTEM / "build_work"
OUT = WORK / "out"
RAW = WORK / "pgo_raw"
sys.path.insert(0, str(WORK))
import build as build_py  # noqa: E402  (build_work/build.py: game_version_of, pgo_profile_for)

LLVM_BIN = Path(r"C:\Program Files\LLVM\bin")


def step(n: int, text: str) -> None:
    print(f"[pgo] step {n} of 4: {text}", flush=True)


def run_build(extra_env: dict) -> int:
    env = dict(os.environ, **extra_env)
    return subprocess.call([sys.executable, "-u", str(WORK / "build.py")], cwd=SYSTEM, env=env)


def find_saves(given: str) -> list[Path]:
    """Save folders to try, in order: the one given, else the game's own save, then the backups."""
    cands = [Path(given)] if given else [OUT / "save"] + sorted((OUT / "save_backups").glob("*"))
    return [c for c in cands if (c / "main").is_file()]


def config_romfs() -> str:
    """The romfs the launcher is set to (Settings/config.json romfs_dir), '' when not set."""
    import json
    try:
        cfg = json.loads((SYSTEM.parent / "Settings" / "config.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return ""
    r = cfg.get("romfs_dir", "")
    return str((SYSTEM.parent / r).resolve()) if r else ""


def play_route(route: Path, seconds: float, romfs: str) -> int:
    """The instrumented game plays the route (bench.py ROUTE=...); the profile is written at its end."""
    env = dict(os.environ)
    env["LLVM_PROFILE_FILE"] = str(RAW / "pgo_%p.profraw")
    env["SW_FPS"] = env.get("SW_FPS", "60")
    # single-core, as both shipped profiles were made (bench.py runs multi-core by default since 2026-12-05): the
    # profile's counters are not atomic, so threads running at once would lose counts
    env["SW_MULTICORE"] = env.get("SW_MULTICORE", "0")
    if romfs:
        env["SW_ROMFS"] = romfs
    return subprocess.call([sys.executable, "-u", str(SYSTEM / "Engine" / "Tools" / "bench.py"), "pgo_route",
                            str(seconds + 240), f"ROUTE={route}"], cwd=SYSTEM, env=env)


def check_profile(prof: Path) -> tuple[int, int]:
    """(functions, total count) of a merged profile, from llvm-profdata show."""
    out = subprocess.run([str(LLVM_BIN / "llvm-profdata.exe"), "show", str(prof)], capture_output=True, text=True).stdout
    funcs = total = 0
    for line in out.splitlines():
        if line.strip().startswith("Total functions:"):
            funcs = int(line.split(":")[1])
        elif line.strip().startswith("Maximum function count:") or line.strip().startswith("Total count:"):
            try:
                total = max(total, int(line.split(":")[1]))
            except ValueError:
                pass
    return funcs, total


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--save", default="", help="a save folder (main, backup, main2); default: the game's own save")
    ap.add_argument("--seconds", type=float, default=120.0, help="length of the generated route")
    ap.add_argument("--romfs", default=os.environ.get("SW_ROMFS", "") or config_romfs(),
                    help="the game's romfs (default: the launcher's game files)")
    ap.add_argument("--keep-build", action="store_true", help="stop after making the profile (no final build)")
    a = ap.parse_args()

    ver = build_py.game_version_of(build_py.GEN_DIR)
    if not ver:
        print("[pgo] the generated code is from an unknown game version (translate the game first)", file=sys.stderr)
        return 1
    if not (LLVM_BIN / "clang-cl.exe").is_file() or not (LLVM_BIN / "llvm-profdata.exe").is_file():
        print("[pgo] needs LLVM (clang-cl and llvm-profdata in C:\\Program Files\\LLVM\\bin)", file=sys.stderr)
        return 1
    saves = find_saves(a.save)
    if not saves:
        print("[pgo] needs a save that is in the game world (play until the first save, or pick a save folder)",
              file=sys.stderr)
        return 1
    prof = build_py.pgo_profile_for(build_py.GEN_DIR)
    print(f"[pgo] game {ver}: making Engine/pgo/{prof.name}.gz", flush=True)
    t0 = time.time()

    step(1, "the instrumented game (counts the code it runs; about 10-20 minutes)")
    if run_build({"SW_PGO": "gen"}) != 0:
        print("[pgo] the instrumented build failed", file=sys.stderr)
        return 1

    step(2, f"the game plays a {a.seconds:.0f} s route (silent, off-screen)")
    raws: list[Path] = []
    for save in saves:                 # a save that never gets into the world (e.g. still in the intro): the next one
        print(f"[pgo] with the save in {save}", flush=True)
        route = OUT / "routes" / f"pgo_{ver}"
        if route.exists():
            shutil.rmtree(route)
        shutil.copytree(save, route / "save")
        subprocess.check_call([sys.executable, str(SYSTEM / "Engine" / "Tools" / "make_route.py"), str(route),
                               str(a.seconds)], cwd=SYSTEM)
        if RAW.exists():
            shutil.rmtree(RAW)
        RAW.mkdir(parents=True)
        play_route(route, a.seconds, a.romfs)
        raws = sorted(p for p in RAW.glob("*.profraw") if p.stat().st_size > 0)
        if raws:
            break
        print("[pgo] no counts with this save (it did not get into the world?), trying the next", flush=True)
    if not raws:
        print("[pgo] the game wrote no counts with any save (see build_work/out/logs/bench_pgo_route.log); "
              "play until you can save in the world, then try again", file=sys.stderr)
        return 1

    step(3, "merging the counts into the profile")
    prof.parent.mkdir(parents=True, exist_ok=True)
    tmp = prof.with_suffix(".new")
    if subprocess.call([str(LLVM_BIN / "llvm-profdata.exe"), "merge", "-o", str(tmp), *map(str, raws)]) != 0:
        print("[pgo] llvm-profdata merge failed", file=sys.stderr)
        return 1
    funcs, total = check_profile(tmp)
    print(f"[pgo] profile: {funcs} functions, highest count {total}", flush=True)
    if funcs < 50000 or total <= 0:
        tmp.unlink(missing_ok=True)
        print("[pgo] the profile is too small to be right: kept the old one (if any)", file=sys.stderr)
        return 1
    # the project keeps it small: only functions that ran (--sparse), gzip-compressed; build.py unpacks it
    packed = build_py.PGO_DIR / (prof.name + ".gz")
    sparse = prof.with_suffix(".sparse")
    if subprocess.call([str(LLVM_BIN / "llvm-profdata.exe"), "merge", "--sparse", "-o", str(sparse), str(tmp)]) != 0:
        print("[pgo] llvm-profdata merge --sparse failed", file=sys.stderr)
        return 1
    import gzip
    packed.parent.mkdir(parents=True, exist_ok=True)
    with open(sparse, "rb") as src, gzip.open(packed, "wb", 9) as dst:
        shutil.copyfileobj(src, dst)
    sparse.unlink()
    tmp.unlink()
    (build_py.PGO_DIR / prof.name.replace(".profdata", ".stamp")).write_text(
        build_py.gen_stamp(build_py.GEN_DIR) + "\n", encoding="utf-8")
    prof = build_py.pgo_profile_for(build_py.GEN_DIR)    # unpacked again for the build

    if a.keep_build:
        print(f"[pgo] done: {prof} ({(time.time() - t0) / 60:.0f} min); build the game to use it", flush=True)
        return 0
    step(4, "the game, optimised with the new profile (about 10-20 minutes)")
    if run_build({}) != 0:
        print("[pgo] the final build failed", file=sys.stderr)
        return 1
    print(f"[pgo] done in {(time.time() - t0) / 60:.0f} min: the game is built with {prof.name}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
