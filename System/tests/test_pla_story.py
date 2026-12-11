import random
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "launcher"))
import pla_edit  # noqa: E402
import pla_save  # noqa: E402
import pla_story  # noqa: E402
from pla_save import Block  # noqa: E402

KEYS = pla_save.Keys(bytes(range(1, 128)), bytes(range(64)), bytes(range(64, 128)))


def test_keystream_matches_xorshift():
    for key in (0, 1, 0xDEADBEEF, 0x2985FE5D, 0xFFFFFFFF):
        for n in (1, 3, 4, 5, 17, 300):
            pla_save._KS_CACHE.clear()
            assert pla_save.keystream(key, n) == pla_save.XorShift(key).bytes(n)
        assert pla_save.keystream(key, 9) == pla_save.XorShift(key).bytes(9)     # cut from the cached longer one


def _blocks():
    r = random.Random(3)
    return [Block(0x11111111, 1), Block(0x22222222, 2), Block(0x33333333, 4, r.randbytes(700)),
            Block(0x44444444, 10, (123456).to_bytes(4, "little")), Block(0x55555555, 8, b"\x07"),
            Block(0x66666666, 5, r.randbytes(40), 10), Block(0x77777777, 5, bytes([1, 2, 1]), 2),
            Block(0x88888888, 4, b"\x00")]


def test_encrypt_decrypt_roundtrip():
    raw = pla_save.encrypt(_blocks(), KEYS)
    back = pla_save.decrypt(raw, KEYS)
    assert [(b.key, b.type, b.data, b.sub) for b in back] == [(b.key, b.type, b.data, b.sub) for b in _blocks()]
    assert pla_save.encrypt(back, KEYS) == raw
    with pytest.raises(ValueError):
        pla_save.decrypt(raw[:-1] + bytes([raw[-1] ^ 1]), KEYS)


def test_key_of_is_low_fnv1a64():
    assert pla_story.fnv1a64("") == 0xCBF29CE484222645
    assert pla_story.key_of("FSYS_AREA_01_OPEN") == 0x24C0252D     # the key the editor always used for it
    assert pla_story.key_of("WSYS_U_RANK") == 0x50FE632A


class FakeSave:
    """Just what pla_story.jump uses of pla_edit.SaveFile."""

    def __init__(self, blocks):
        self.blocks = blocks
        self.by_key = {b.key: b for b in blocks}

    has = pla_edit.SaveFile.has
    get = pla_edit.SaveFile.get
    set = pla_edit.SaveFile.set
    items = pla_edit.SaveFile.items
    set_items = pla_edit.SaveFile.set_items


def _story():
    P = pla_story.Phase
    return [P(0, 0, [("on", "FEVE_A_END"), ("q_start", "main1-1")]),
            P(1, 100, [("q_step", "main1-1", 20)]),
            P(2, 200, [("on", "FSYS_AREA_01_OPEN"), ("off", "FSYS_LOCK"), ("item", 298, 1), ("item", 1710, 50),
                       ("work", "WSYS_U_RANK", 3)]),
            P(3, 300, [("q_done", "main1-1"), ("q_start", "main1-2")]),
            P(4, 400, [("q_step", "main1-2", 30), ("on", "FSYS_NS_01_CLEARED")]),
            P(5, 999999, [])]


def _save(story_value):
    k = pla_story.key_of
    return FakeSave([Block(k("WPHA_STORY"), 10, story_value.to_bytes(4, "little")),
                     Block(k("FEVE_A_END"), 1), Block(k("FSYS_AREA_01_OPEN"), 1), Block(k("FSYS_LOCK"), 2),
                     Block(k("FSYS_NS_01_CLEARED"), 1), Block(k("WSYS_U_RANK"), 10, bytes(4)),
                     Block(k("main1-1"), 4, b"\x00"), Block(k("main1-2"), 4, b"\x00"),
                     Block(pla_edit.K_KEY_ITEMS, 4, (1782).to_bytes(2, "little") + b"\x01\x00" + bytes(36))])


def test_clean_targets_and_milestones():
    ph = _story()
    assert pla_story.clean_targets(ph) == [True, False, True, True, False, True]
    ms = pla_story.milestones(ph)
    assert [(m.target, m.label) for m in ms] == [(3, "Obsidian Fieldlands opens"), (5, "Lord Kleavor calmed")]


def test_jump_does_the_story_actions():
    ph, sf, k = _story(), _save(100), pla_story.key_of
    r = pla_story.jump(sf, ph, 3)
    assert sf.get(k("WPHA_STORY")) == 300
    assert sf.get(k("FSYS_AREA_01_OPEN")) is True and sf.get(k("FSYS_LOCK")) is False
    assert sf.get(k("WSYS_U_RANK")) == 3
    assert sf.by_key[k("main1-1")].data == b"\x14"        # step 20 (phase 1 ran: the save was at phase 1)
    assert sf.get(k("FEVE_A_END")) is False                # phase 0 was already behind the save: untouched
    assert dict(sf.items(pla_edit.K_KEY_ITEMS)).get(298) == 1 and 1710 not in dict(sf.items(pla_edit.K_KEY_ITEMS))
    assert r["key_items"] == 1
    pla_story.jump(sf, ph, 5)
    assert sf.by_key[k("main1-1")].data == b"\xff" and sf.by_key[k("main1-2")].data == b"\x1e"
    assert sf.get(k("FSYS_NS_01_CLEARED")) is True
    with pytest.raises(ValueError):
        pla_story.jump(sf, ph, 2)                          # never backwards


def test_jump_never_lowers_a_mission():
    ph, sf, k = _story(), _save(100), pla_story.key_of
    sf.by_key[k("main1-1")].data = b"\x28"                  # already further than step 20
    pla_story.jump(sf, ph, 2)
    assert sf.by_key[k("main1-1")].data == b"\x28"


def test_describe_and_current_index():
    ph = _story()
    assert pla_story.current_index(ph, 250) == 2
    assert "finished" in pla_story.describe(ph, 999999)
    assert "Obsidian Fieldlands opens" in pla_story.describe(ph, 300)


def test_camp_labels():
    assert pla_story.camp_label("FSYS_WARP_OPEN_AREA02_FT03") == "Crimson Mirelands - travel point 3"
    assert pla_story.camp_label("FSYS_WARP_OPEN_AREA01_01") == "Obsidian Fieldlands - camp 1"


def test_real_story_table_if_present():
    import save_editor
    root = Path(__file__).resolve().parents[2]
    _exefs, bin_dir = save_editor.game_dirs(root)
    if bin_dir is None or not (bin_dir / pla_story.STORY_TABLE).is_file():
        pytest.skip("no game files")
    ph = pla_story.story(bin_dir)
    assert len(ph) > 100 and ph[-1].value == 999999
    labels = [m.label for m in pla_story.milestones(ph)]
    for area in pla_story.AREAS[1:6]:
        assert f"{area} opens" in labels
    names = pla_story.names(bin_dir)
    assert names[pla_story.key_of("WPHA_STORY")].kind == "work"
