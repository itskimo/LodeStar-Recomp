"""Nothing from the game may ever be in the repository: no ROMs, no dumped code or data, no keys, no saves.

Checks every file git tracks (and every file about to be committed) with the release script's own rules
(Engine/Tools/installer/make_release.py FORBIDDEN_*), plus Switch container/ROM formats and size: a large binary file
outside the known third-party ones fails too.  Runs on every push (.github/workflows/tests.yml)."""
from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path

SYSTEM = Path(__file__).resolve().parents[1]
PROJECT = SYSTEM.parent
sys.path.insert(0, str(SYSTEM / "Engine" / "Tools" / "installer"))
import make_release as mr  # noqa: E402

# Switch game, ROM and dump formats and keys (any of them in git would be a copyright problem)
ROM_EXT = {".nso", ".nro", ".nca", ".nsp", ".nsz", ".xci", ".xcz", ".nax0", ".npdm", ".kip", ".ncz", ".tik", ".cert",
           ".bfres", ".bntx", ".gfpak", ".trpak", ".trmdl", ".trmtr", ".trskl", ".bfsar", ".bwav", ".bfstm",
           ".sarc", ".szs", ".msbt", ".profraw", ".profdata", ".keys"}
# test files made by Engine/Tests/make_*_fixture.py: tiny made-up files that only look like a romfs / exefs
FIXTURES = ("System/Engine/Tests/mods_fixture/", "System/Engine/Tests/modbrowser_fixture/")
SPEED_PROFILE = re.compile(r"System/Engine/pgo/arceus_[0-9.]+\.(profdata\.gz|stamp)")   # counts and names only
BIG = 1_000_000              # a binary file larger than this must be listed here, with why it is allowed
BIG_OK = {"System/Engine/pgo/arceus_1.0.0.profdata.gz", "System/Engine/pgo/arceus_1.1.1.profdata.gz"}
TEXT_EXT = {".c", ".h", ".cpp", ".cs", ".py", ".md", ".txt", ".json", ".yml", ".glsl", ".comp", ".inc", ".patch"}


def tracked() -> list[str]:
    try:
        out = subprocess.run(["git", "-C", str(PROJECT), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                             capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return []
    return [p for p in out.decode("utf-8", "replace").split("\0") if p]


def problem(rel: str) -> str:
    p = PROJECT / rel
    if SPEED_PROFILE.fullmatch(rel):
        return ""
    name, ext = Path(rel).name, Path(rel).suffix.lower()
    if ext in ROM_EXT or ext in mr.FORBIDDEN_EXT:
        return f"game / ROM format ({ext})"
    if rel.startswith(FIXTURES):
        return ""
    if name in mr.FORBIDDEN_NAMES:
        return f"named like a game file ({name})"
    hit = next((f for f in mr.FORBIDDEN_PARTS if f in "/" + rel), None)
    if hit:
        return f"in a game / save folder ({hit})"
    try:
        size = p.stat().st_size
    except OSError:
        return ""
    if size > BIG and ext not in TEXT_EXT and rel not in BIG_OK:
        return f"large binary file ({size // 1024} KB): check it, then list it in BIG_OK"
    return ""


class NoGameFilesTests(unittest.TestCase):
    def test_no_game_files_in_git(self):
        files = tracked()
        if not files:
            self.skipTest("not a git checkout")
        bad = [f"{rel}: {why}" for rel in files if (why := problem(rel))]
        self.assertEqual(bad, [], "files that must never be in the repository:\n  " + "\n  ".join(bad))

    def test_rules_catch_game_files(self):
        for rel in ("Game/exefs/main", "System/build_work/out/save/main", "dump/romfs/bin/field/a.bin",
                    "x/Pokemon.nsp", "x/game.xci", "x/prod.keys", "System/build_work/gen/sw_chunk_0001.c"):
            self.assertTrue(problem(rel), rel)


if __name__ == "__main__":
    unittest.main()
