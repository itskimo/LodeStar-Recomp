import importlib.util
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# loaded from its file: putting launcher/ on sys.path would hide the launcher package
_spec = importlib.util.spec_from_file_location("controls", ROOT / "launcher" / "controls.py")
controls = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(controls)


def test_actions_match_runtime():
    src = (ROOT / "Engine" / "Runtime" / "src" / "sw_hid.c").read_text(encoding="utf-8")
    block = re.search(r"k_names\[K_COUNT\] = \{(.*?)\};", src, re.S).group(1)
    runtime = re.findall(r'"([A-Z0-9_]+)"', block)
    assert sorted(runtime) == sorted(n for n, _ in controls.ACTIONS)   # matched by name, order is display only


def test_defaults_and_normalize():
    b = controls.normalize({"A": [65, 65, 300, 0x72], "B": "junk"})
    assert b["A"] == [65]                       # dupes, out of range and F3 dropped
    assert b["B"] == []                          # junk -> unbound
    assert b["X"] == controls.DEFAULTS["X"]      # missing -> default
    assert len(b) == len(controls.ACTIONS)


def test_roundtrip_and_keymap(tmp_path):
    binds = controls.normalize({})
    binds["A"] = [ord("Z")]
    controls.save(tmp_path / "c.json", binds)
    again = controls.load(tmp_path / "c.json")
    assert again["A"] == [90]
    km = controls.write_keymap(tmp_path / "k.txt", again).read_text()
    assert "\nA=90\n" in km and "LS_UP=87" in km
    assert "MOUSE" not in km


def test_keymap_mouse_lines_and_game_menu_json(tmp_path):
    # the game reloads the key map file live; its MOUSE_* lines carry the mouse settings (sw_hid.c keymap_load)
    km = controls.write_keymap(tmp_path / "k.txt", controls.normalize({}), {"camera": False, "sens": 2.5}).read_text()
    assert "MOUSE_CAMERA=0\n" in km and "MOUSE_SENS=2.50\n" in km and "MOUSE_INVERT_Y=0\n" in km
    # the game menu writes controls.json / mouse.json the way sw_hid.c sw_keys_save does: the launcher reads them
    (tmp_path / "controls.json").write_text('{\n "A": [\n  90\n ],\n "B": []\n}', encoding="utf-8")
    (tmp_path / "mouse.json").write_text('{\n "camera": false,\n "sens": 2.50,\n "invert_y": true\n}', encoding="utf-8")
    b = controls.load(tmp_path / "controls.json")
    assert b["A"] == [90] and b["B"] == [] and b["X"] == controls.DEFAULTS["X"]
    assert controls.load_mouse(tmp_path / "mouse.json") == {"camera": False, "sens": 2.5, "invert_y": True}


def test_names_and_conflicts():
    assert controls.key_name(13) == "Enter"
    assert controls.key_name(ord("Q")) == "Q"
    assert controls.key_name(0x64) == "Num 4"
    b = controls.normalize({})
    b["B"] = [13]
    assert any("Enter" in c for c in controls.conflicts(b))


def test_pad_names_match_runtime():
    src = (ROOT / "Engine" / "Runtime" / "src" / "sw_input.c").read_text(encoding="utf-8")
    pi = re.findall(r'"([A-Z]+)"', re.search(r"pi_names\[PI_COUNT\] = \{(.*?)\};", src, re.S).group(1))
    sb = re.findall(r'"([A-Z_]+)"', re.search(r"sb_names\[18\] = \{(.*?)\};", src, re.S).group(1))
    assert pi == controls.PAD_INPUTS
    assert sb == [n for n, _ in controls.PAD_ACTIONS]          # same order: SW_BTN bit order


def test_pad_normalize_and_padmap(tmp_path):
    p = controls.normalize_pad({"map": {"A": ["RT", "RT", "NOPE"], "B": "junk"}, "device": "7",
                                "deadzone": 99, "swap_sticks": 1})
    assert p["map"]["A"] == ["RT"]
    assert p["map"]["B"] == []                                   # invalid -> unbound, not default
    assert p["map"]["X"] == ["Y"]                                # missing -> default (Switch layout)
    assert p["device"] == "any" and p["deadzone"] == 50 and p["swap_sticks"] is True
    text = controls.write_padmap(tmp_path / "pad.txt", p).read_text()
    assert "DEVICE=any" in text and "A=RT" in text and "SWAP_STICKS=1" in text and "\nB=\n" in text


def test_pad_profiles(tmp_path):
    d = tmp_path / "profiles"
    assert controls.list_profiles(d) == []
    controls.save_pad(d / "Couch.json", {"device": "1"})
    assert controls.list_profiles(d) == ["Couch"]
    assert controls.load_pad(d / "Couch.json")["device"] == "x1"           # old slot numbers -> XInput ids
    assert controls.profile_name_ok("My pad 2") and not controls.profile_name_ok("a/b")
    assert not controls.profile_name_ok("  ") and not controls.profile_name_ok("..")


def test_mouse_settings(tmp_path):
    m = controls.normalize_mouse({"sens": 50, "camera": 0})
    assert m["sens"] == 10.0 and m["camera"] is False
    env = controls.mouse_env({"sens": 2})
    assert env == {"SW_MOUSE_CAMERA": "1", "SW_MOUSE_SENS": "2.00", "SW_MOUSE_INVERT_Y": "0"}
    assert controls.normalize({"ZR": [controls.VK_LBUTTON]})["ZR"] == [1]   # mouse buttons bind like keys
    assert controls.key_name(controls.VK_RBUTTON) == "Mouse right"
    assert 0x71 in controls.RESERVED                                         # F2 = mouse capture


def test_hid_defaults_match_runtime():
    """GEN_DEFAULTS / GEN_AXES_DEFAULT = sw_input.c g_gm / g_gax (B<n> = index n-1, POV = GI_POV+i)."""
    src = (ROOT / "Engine" / "Runtime" / "src" / "sw_input.c").read_text(encoding="utf-8")
    block = re.search(r"g_gm\[18\]\[4\] = \{(.*?)\};", src, re.S).group(1)
    firsts = re.findall(r"\{\s*(GI_POV \+ \d|\d+),", block)
    names = [n for n, _ in controls.PAD_ACTIONS]
    assert len(firsts) == 18
    for name, f in zip(names, firsts):
        want = controls.POV[int(f[-1])] if f.startswith("GI_POV") else f"B{int(f) + 1}"
        assert controls.GEN_DEFAULTS[name] == [want], name
    gax = re.search(r"g_gax\[4\] = \{(.*?)\};", src).group(1)
    assert [controls.AXES[int(i)] for i in gax.split(",")] == [controls.GEN_AXES_DEFAULT[k] for k in ("lx", "ly", "rx", "ry")]


def test_devices_and_hid_padmap(tmp_path):
    nd = controls.normalize_device
    assert nd("2") == "x2" and nd("x3") == "x3" and nd("x4") == "any" and nd("") == "any"
    assert nd("j:054c:09cc") == "j:054C:09CC" and nd("j:054C:09CC:1") == "j:054C:09CC:1"
    assert nd("j:054C") == "any" and nd("j:054C:09CC:0") == "any"
    assert controls.device_kind("j:054C:09CC") == "j" and controls.device_kind("any") == "x"
    p = controls.normalize_pad({"device": "j:1949:0402", "gmap": {"A": ["B2", "POV_UP", "Z+", "B33", "LB"]},
                                "gaxes": {"lx": "U", "ry": "Q"}})
    assert p["gmap"]["A"] == ["B2", "POV_UP", "Z+"]            # B33 / Xbox names are not HID inputs
    assert p["gmap"]["B"] == ["B2"] and p["map"]["A"] == ["B"]  # missing -> each layout's default
    assert p["gaxes"] == {"lx": "U", "ly": "Y", "rx": "Z", "ry": "R"}
    text = controls.write_padmap(tmp_path / "pad.txt", p).read_text()
    assert "DEVICE=j:1949:0402" in text and "\nGA=B2,POV_UP,Z+\n" in text and "\nA=B\n" in text
    assert "\nG_LX=U\n" in text and "\nGHOME=B13\n" in text


def test_pov_and_pad_view():
    assert controls.pov_dirs(0xFFFF) == set()
    assert controls.pov_dirs(0) == {"POV_UP"}
    assert controls.pov_dirs(4500) == {"POV_UP", "POV_RIGHT"}
    assert controls.pov_dirs(18000) == {"POV_DOWN"}
    assert controls.pov_dirs(27000) == {"POV_LEFT"}
    st = {"kind": "j", "pressed": {"B3", "POV_LEFT"}, "axes": {"X": 0.9, "Y": -1.0, "Z": 0.0, "R": 0.02},
          "sticks": None, "vid": 0x054C}
    btns, ls, rs = controls.pad_view(st, {"swap_sticks": True})
    assert btns == {"A", "DPAD_LEFT"}
    assert ls == (0.9, 1.0) and rs == (0.0, 0.0)               # HID y flipped (up = +), deadzone, no swap
    assert controls.gen_input_label("B3", 0x054C) == "Circle" and controls.gen_input_label("B3") == "Button 3"


def test_assign_moves_input():
    """One press = one Switch button: assigning takes the input off the others (Minus left on the pad's ZL)."""
    lay = controls.normalize_pad({"gmap": {"ZL": ["B9"]}})["gmap"]
    assert lay["MINUS"] == ["B9"]                                      # the PlayStation default: same button as ZL
    assert controls.layout_conflicts(lay) == {"B9": ["ZL", "MINUS"]}
    assert controls.assign_input(lay, "MINUS", "B11") == ["LSTICK"]         # B11 = L3 in the PlayStation default
    assert lay["MINUS"] == ["B11"] and lay["ZL"] == ["B9"]
    assert controls.layout_conflicts(lay) == {}
    assert controls.assign_input(lay, "HOME", "B11") == ["MINUS"]       # moved, not doubled
    assert lay["HOME"] == ["B11"] and lay["MINUS"] == []


def test_auto_profiles(tmp_path):
    assert controls.load_auto(tmp_path) == {}
    controls.save_auto(tmp_path, {"x0": "Xbox", "j:054c:0ce6": "PS5", "any": "nope", "x1": ""})
    auto = controls.load_auto(tmp_path)
    assert auto == {"x0": "Xbox", "j:054C:0CE6": "PS5"}          # normalized, "any" and empty dropped
    assert controls.auto_profile_for(auto, "x0") == "Xbox"
    assert controls.auto_profile_for(auto, "x1") == ""
    assert controls.auto_profile_for(auto, "j:054C:0CE6:2") == "PS5"   # a second pad of the same model
    assert controls.auto_profile_for(auto, "j:057E:2009") == ""
    (tmp_path / controls.AUTO_FILE).write_text("[1, 2]", encoding="utf-8")
    assert controls.load_auto(tmp_path) == {}


def test_auto_profiles_file_matches_runtime():
    # the runtime (src/sw_input.c) reads the same file by this name, with no escapes in names
    src = (ROOT / "Engine" / "Runtime" / "src" / "sw_input.c").read_text(encoding="utf-8")
    assert f'"{controls.AUTO_FILE}"' in src
    assert not set('"\\') - controls._BAD


def test_known_generic_controller_layout():
    # SDL's controller database (launcher/pad_db.json): an Ipega-style pad (1949:0402) has A on button 2, not 3
    known = controls.gen_defaults_for("j:1949:0402")
    assert known["A"] == ["B2"] and known["B"] == ["B1"] and known["X"] == ["B5"] and known["Y"] == ["B4"]
    assert controls.gen_defaults_for("j:054C:0CE6") is None and controls.gen_defaults_for("x0") is None
    p = controls.normalize_pad({"device": "j:1949:0402", "gmap": controls.GEN_DEFAULTS})
    assert p["gmap"]["A"] == ["B2"]                                   # the untouched guess: replaced
    own = {**controls.GEN_DEFAULTS, "A": ["B9"]}
    assert controls.normalize_pad({"device": "j:1949:0402", "gmap": own})["gmap"]["A"] == ["B9"]   # kept
    assert controls.normalize_pad({"device": "any"})["gmap"] == controls.GEN_DEFAULTS


def test_keyboard_defaults_match_runtime():
    """controls.DEFAULTS = sw_hid.c K_DEFAULT_MAP (the game's own defaults and its in-game reset)."""
    import re
    src = (Path(__file__).resolve().parents[1] / "Engine" / "Runtime" / "src" / "sw_hid.c").read_text(encoding="utf-8")
    body = src[src.index("#define K_DEFAULT_MAP"):]
    body = body[:body.index("}}") + 2]
    vk = {"VK_ESCAPE": 27, "VK_RETURN": 13, "VK_LCONTROL": 0xA2, "VK_BACK": 8, "VK_SPACE": 32, "VK_RBUTTON": 2, "VK_LBUTTON": 1,
          "VK_MBUTTON": 4, "VK_TAB": 9, "VK_LSHIFT": 0xA0, "VK_UP": 0x26, "VK_DOWN": 0x28, "VK_LEFT": 0x25,
          "VK_RIGHT": 0x27}
    vk.update({f"VK_NUMPAD{i}": 0x60 + i for i in range(10)})
    rows = []
    for row in re.findall(r"\{([^{}]*)\}", body.split("{", 1)[1]):
        rows.append([ord(t[1]) if t.startswith("'") else vk[t] for t in (x.strip() for x in row.split(",")) if t])
    names = ["A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "LSTICK", "RSTICK", "DPAD_UP", "DPAD_DOWN",
             "DPAD_LEFT", "DPAD_RIGHT", "LS_LEFT", "LS_RIGHT", "LS_UP", "LS_DOWN", "RS_LEFT", "RS_RIGHT", "RS_UP",
             "RS_DOWN"]                                   # sw_hid.c k_names order
    assert dict(zip(names, rows)) == controls.DEFAULTS
