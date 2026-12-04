"""updater: version compare, what an update needs, protected paths, applying a release zip."""
import importlib.util
import zipfile
from pathlib import Path

_spec = importlib.util.spec_from_file_location("updater", Path(__file__).resolve().parents[1] / "launcher" / "updater.py")
up = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(up)


def test_versions():
    assert up.newer("v0.2.0", "0.1.0") and up.newer("0.10.0", "0.9.9") and not up.newer("0.1.0", "0.1.0")
    assert up.vtuple("v1.2") == (1, 2, 0)


def test_kind_of_change():
    assert up.kind_of_change(["System/launcher/launcher.py", "README.md"]) == "launcher"
    assert up.kind_of_change(["System/launcher/x.py", "System/Engine/Runtime/src/sw_thread.c"]) == "rebuild"
    assert up.kind_of_change(["System/build_work/build.py"]) == "rebuild"
    assert up.kind_of_change(["System/Engine/Runtime/gfx/vk/vk_fsr.c", "System/Engine/Source/swrecomp/arm64/emit.py"]) == "recompile"


def test_switch_kind():
    rels = [{"version": "0.1.3", "kind": "launcher"}, {"version": "0.1.2", "kind": "rebuild"},
            {"version": "0.1.1", "kind": "launcher"}, {"version": "0.1.0", "kind": "recompile"}]
    assert up.switch_kind("0.1.2", "0.1.3", rels) == "launcher"     # rolls back only 0.1.3's launcher change
    assert up.switch_kind("0.1.1", "0.1.3", rels) == "rebuild"      # also undoes 0.1.2's runtime change
    assert up.switch_kind("0.1.3", "0.1.1", rels) == "rebuild"      # the same span forwards
    assert up.switch_kind("0.1.0", "0.1.3", rels) == "rebuild"      # 0.1.0's own change is not undone
    assert up.switch_kind("0.1.3", "0.1.3", rels) == "launcher"
    assert up.switch_kind("0.1.2", "0.1.4", rels) == "recompile"    # 0.1.4 is no release: unknown changes


def test_switch_info(tmp_path):
    (tmp_path / "System").mkdir()
    (tmp_path / "System" / "VERSION").write_text("0.1.3")
    rels = [{"version": "0.1.3", "kind": "launcher", "notes": "", "zip_url": "u3", "sha256": "", "error": ""},
            {"version": "0.1.2", "kind": "rebuild", "notes": "old", "zip_url": "u2", "sha256": "ab", "error": ""}]
    i = up.switch_info(rels[1], rels, tmp_path)
    assert i["rollback"] and i["current"] == "0.1.3" and i["version"] == "0.1.2" and i["kind"] == "launcher"
    assert i["zip_url"] == "u2" and i["sha256"] == "ab"
    assert not up.switch_info(rels[0], rels, tmp_path)["rollback"]
    assert not up.is_dev_checkout(tmp_path)
    (tmp_path / ".git").mkdir()
    assert up.is_dev_checkout(tmp_path)


def test_remove_built_game(tmp_path):
    out = tmp_path / "System" / "build_work" / "out"
    for p in ("LodeStar Game.exe", "obj/a.obj", "save/main", "logs/run.log"):
        (out / p).parent.mkdir(parents=True, exist_ok=True)
        (out / p).write_text("x")
    gen = tmp_path / "System" / "build_work" / "gen"
    gen.mkdir()
    (gen / "sw_chunk_0001.c").write_text("x")
    (tmp_path / "Game" / "exefs").mkdir(parents=True)
    (tmp_path / "Game" / "exefs" / "main").write_text("dump")
    assert up.remove_built_game(tmp_path, "launcher") == []
    assert (out / "LodeStar Game.exe").exists()
    assert sorted(up.remove_built_game(tmp_path, "rebuild")) == ["System/build_work/out/LodeStar Game.exe",
                                                                 "System/build_work/out/obj"]
    assert gen.exists()                                               # a rebuild keeps the translated code
    assert up.remove_built_game(tmp_path, "recompile") == ["System/build_work/gen"]
    assert (out / "save" / "main").exists() and (out / "logs" / "run.log").exists()
    assert (tmp_path / "Game" / "exefs" / "main").read_text() == "dump"   # never the player's game files


def test_protected_and_apply(tmp_path):
    for p in ("Game/exefs/main", "Mods/x.txt", "Settings/launcher.json", "System/build_work/out/save/main",
              "System/build_work/gen/sw_chunk_0001.c"):
        assert up.protected(p)
    assert not up.protected("System/launcher/launcher.py") and not up.protected("LodeStar.exe")
    root = tmp_path / "install"
    (root / "Settings").mkdir(parents=True)
    (root / "Settings" / "launcher.json").write_text("mine")
    z = tmp_path / "r.zip"
    with zipfile.ZipFile(z, "w") as f:
        f.writestr("LodeStar/System/launcher/launcher.py", "new")
        f.writestr("LodeStar/Settings/launcher.json", "theirs")
        f.writestr("LodeStar/../evil.txt", "x")
    assert up.apply_files(z, root) == 1
    assert (root / "System/launcher/launcher.py").read_text() == "new"
    assert (root / "Settings/launcher.json").read_text() == "mine"
    assert not (tmp_path / "evil.txt").exists()
