"""Story progress, flags and world unlocks of a Legends: Arceus save, read from the user's own game files.

Names: romfs bin/flagwork/*.tbl ("AHTB" tables: u32 count, then u64 FNV-1a-64 hash + u16 length + name).  A
save block's key is the low 32 bits of that hash, so every event / system / map flag and work value has its
game name (FSYS_AREA_02_OPEN, WPHA_STORY, ...).  Missions use the same keys ("main3-1" -> a 1-byte object,
255 = done).

Story: romfs bin/event/event_progress/phase/phase_progress_table_story.bin, a FlatBuffer with one entry per
story phase in order.  Entry: f0 = the value WPHA_STORY holds while the phase runs, f1 = the conditions that
end it, f2 = the actions the game then does (args are strings): flag on / flag off / set a work value / give
an item / mission started, step, done / a few presentation ones.  Moving a save forward = doing the actions of
every phase in between, in order, and setting WPHA_STORY to the target phase - what the game itself would
have done.  Only phases where no mission is "started but not on a step yet" are offered (the byte the game
writes for that state is not known), so missions are always left done or on a known step.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field
from functools import lru_cache
from pathlib import Path

FLAG_TABLES = {"event_flags": "flag", "system_flags": "flag", "map_flags": "flag",
               "event_works": "work", "system_works": "work", "map_works": "work", "phase_works": "work"}

# action type -> FNV-1a-64 of its (unseen) name, as stored in the table
A_FLAG_ON, A_FLAG_OFF, A_WORK = 0x2719CB6B0BCC8398, 0x861AC906050FBC07, 0x555FCEA6D6C83ADB
A_ITEM, A_Q_STEP, A_Q_START, A_Q_DONE = 0x6D35E2EAB45C0F6E, 0x8F4ECBA903BE3CD2, 0xACDCFB9B749A3D26, 0x7F22B0CAFA5DFD63
Q_DONE = 255

# Items a story phase hands over that belong in the key-item pocket (plates, flutes, the Red Chain, ...).
KEY_ITEMS = set(range(298, 314)) | {441, 455, 1625, 1626, 1627, 1629, 1744, 1782}

AREAS = ["Jubilife Village", "Obsidian Fieldlands", "Crimson Mirelands", "Cobalt Coastlands",
         "Coronet Highlands", "Alabaster Icelands", "Temple of Sinnoh"]
NOBLES = {"01": "Lord Kleavor", "02": "Lady Lilligant", "03": "Lord Arcanine", "04": "Lord Electrode",
          "05": "Lord Avalugg"}
RIDES = {"01": "Wyrdeer", "03": "Ursaluna", "05": "Basculegion", "07": "Sneasler", "10": "Braviary"}


def fnv1a64(s: str) -> int:
    h = 0xCBF29CE484222645
    for c in s.encode():
        h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def key_of(name: str) -> int:
    """The save block key of a flag / work / mission name."""
    return fnv1a64(name) & 0xFFFFFFFF


def read_ahtb(path: Path) -> list[tuple[int, str]]:
    d = Path(path).read_bytes()
    if d[:4] != b"AHTB":
        raise ValueError(f"{path.name}: not an AHTB table")
    n, o, out = struct.unpack_from("<I", d, 4)[0], 8, []
    for _ in range(n):
        h, ln = struct.unpack_from("<QH", d, o)
        o += 10
        out.append((h, d[o:o + ln].split(b"\0")[0].decode("ascii", "replace")))
        o += ln
    return out


@dataclass(frozen=True)
class Name:
    name: str
    kind: str          # "flag" or "work"
    table: str         # event_flags, system_works, ...


@lru_cache(maxsize=4)
def names(bin_dir: Path) -> dict[int, Name]:
    """Save key -> game name for every flag and work value; {} without the tables."""
    out: dict[int, Name] = {}
    fw = Path(bin_dir) / "flagwork"
    for table, kind in FLAG_TABLES.items():
        p = fw / f"{table}.tbl"
        if not p.is_file():
            continue
        for h, s in read_ahtb(p):
            out[h & 0xFFFFFFFF] = Name(s, kind, table)
    return out


# -- story table -------------------------------------------------------------------------------------------------

class _FB:
    def __init__(self, d: bytes):
        self.d = d

    def u32(self, o): return struct.unpack_from("<I", self.d, o)[0]

    def _f(self, t: int, k: int) -> int:
        vt = t - struct.unpack_from("<i", self.d, t)[0]
        n = (struct.unpack_from("<H", self.d, vt)[0] - 4) // 2
        return struct.unpack_from("<H", self.d, vt + 4 + 2 * k)[0] if k < n else 0

    def num(self, t: int, k: int, width: int = 4) -> int:
        f = self._f(t, k)
        return int.from_bytes(self.d[t + f:t + f + width], "little") if f else 0

    def vec(self, t: int, k: int) -> list[int]:
        f = self._f(t, k)
        if not f:
            return []
        p = t + f + self.u32(t + f)
        return [p + 4 + 4 * i + self.u32(p + 4 + 4 * i) for i in range(self.u32(p))]

    def str(self, p: int) -> str:
        return self.d[p + 4:p + 4 + self.u32(p)].decode("ascii", "replace")


@dataclass
class Phase:
    index: int
    value: int                                   # WPHA_STORY while this phase runs
    actions: list[tuple] = field(default_factory=list)


STORY_TABLE = Path("event") / "event_progress" / "phase" / "phase_progress_table_story.bin"


@lru_cache(maxsize=4)
def story(bin_dir: Path) -> list[Phase]:
    """The story phases in order; [] without the table."""
    p = Path(bin_dir) / STORY_TABLE
    if not p.is_file():
        return []
    fb = _FB(p.read_bytes())
    out = []
    for i, ph in enumerate(fb.vec(fb.u32(0), 0)):
        acts = []
        for a in fb.vec(ph, 2):
            t, args = fb.num(a, 0, 8), [fb.str(x) for x in fb.vec(a, 2)]
            try:
                if t == A_FLAG_ON and args:
                    acts.append(("on", args[0]))
                elif t == A_FLAG_OFF and args:
                    acts.append(("off", args[0]))
                elif t == A_WORK and len(args) >= 2:
                    acts.append(("work", args[0], int(args[1])))
                elif t == A_ITEM and len(args) >= 2:
                    acts.append(("item", int(args[0]), int(args[1])))
                elif t == A_Q_STEP and len(args) >= 2:
                    acts.append(("q_step", args[0], int(args[1])))
                elif t == A_Q_START and args:
                    acts.append(("q_start", args[0]))
                elif t == A_Q_DONE and args:
                    acts.append(("q_done", args[0]))
            except ValueError:
                continue
        out.append(Phase(i, fb.num(ph, 0), acts))
    return out


def _missions_open(phases: list[Phase], upto: int) -> set[str]:
    """Missions started but not yet on a step / done once phases [0, upto) have run."""
    st: dict[str, object] = {}
    for ph in phases[:upto]:
        for a in ph.actions:
            if a[0] == "q_start":
                st[a[1]] = "start"
            elif a[0] == "q_step":
                st[a[1]] = a[2]
            elif a[0] == "q_done":
                st[a[1]] = Q_DONE
    return {q for q, s in st.items() if s == "start"}


def clean_targets(phases: list[Phase]) -> list[bool]:
    """For each phase index: can a save be put there safely (no mission in an unknown state)?"""
    return [not _missions_open(phases, i) for i in range(len(phases))]


def _label(flag: str) -> str | None:
    if flag.startswith("FSYS_AREA_0") and flag.endswith("_OPEN"):
        n = int(flag[len("FSYS_AREA_0")])
        return f"{AREAS[n] if n < len(AREAS) else f'Area {n}'} opens"
    if flag.startswith("FSYS_NS_0") and flag.endswith("_CLEARED"):
        return f"{NOBLES.get(flag[8:10], 'Noble')} calmed"
    if flag.startswith("FSYS_RIDE_OPEN_"):
        return f"{RIDES.get(flag[-2:], 'New')} ride unlocked"
    return {"FSYS_CAN_USE_FAST_TRAVEL": "Fast travel unlocked",
            "FSYS_WORMHOLE_OPEN": "Space-time distortions start",
            "FSYS_NS_D_CLEARED": "Main story finished (credits)",
            "FSYS_SCENARIO_CLEARED_URA": "Post-game finished (Arceus)"}.get(flag)


@dataclass
class Milestone:
    target: int        # phase index the save is put at
    label: str


def milestones(phases: list[Phase]) -> list[Milestone]:
    """Points a save can be moved to: just after each area opening, Noble, ride, ... (first time each)."""
    clean = clean_targets(phases)
    out, seen = [], set()
    for ph in phases:
        for a in ph.actions:
            if a[0] != "on":
                continue
            lab = _label(a[1])
            if lab is None or lab in seen:
                continue
            seen.add(lab)
            t = ph.index + 1
            while t < len(phases) and not clean[t]:
                t += 1
            if t < len(phases):
                out.append(Milestone(t, lab))
    out.sort(key=lambda m: m.target)
    return out


def current_index(phases: list[Phase], story_value: int | None) -> int:
    """The phase a WPHA_STORY value is at (the last phase whose value is not above it)."""
    if story_value is None or not phases:
        return 0
    idx = 0
    for ph in phases:
        if ph.value <= story_value:
            idx = ph.index
    return idx


def describe(phases: list[Phase], story_value: int | None) -> str:
    if not phases:
        return "Story table not found in the game files."
    cur = current_index(phases, story_value)
    if cur >= len(phases) - 1:
        return "Story: everything finished (post-game done)."
    done = [m for m in milestones(phases) if m.target <= cur]
    where = f"after “{done[-1].label}”" if done else "at the very beginning"
    return f"Story: {where} - step {cur + 1} of {len(phases)}."


def jump(sf, phases: list[Phase], target: int) -> dict:
    """Move the save's story forward to phase index target, doing what the game does in between.

    sf is a pla_edit.SaveFile.  Never moves backwards; never lowers a mission.  Returns a summary."""
    k_story = key_of("WPHA_STORY")
    cur = current_index(phases, sf.get(k_story))
    if target <= cur:
        raise ValueError("the save is already at or past that point")
    if target >= len(phases):
        raise ValueError("no such story point")
    flags = works = missions = 0
    items: list[tuple[int, int]] = []
    for ph in phases[cur:target]:
        for a in ph.actions:
            if a[0] in ("on", "off"):
                b = sf.by_key.get(key_of(a[1]))
                if b is not None and b.type in (1, 2):
                    b.set_value(a[0] == "on")
                    flags += 1
            elif a[0] == "work":
                b = sf.by_key.get(key_of(a[1]))
                if b is not None and b.value is not None:
                    b.set_value(a[2])
                    works += 1
            elif a[0] in ("q_step", "q_done"):
                b = sf.by_key.get(key_of(a[1]))
                v = Q_DONE if a[0] == "q_done" else a[2]
                if b is not None and b.type == 4 and len(b.data) == 1 and (b.data[0] < v or b.data[0] == 0):
                    b.data = bytes([v])
                    missions += 1
            elif a[0] == "item" and a[1] in KEY_ITEMS:
                items.append((a[1], a[2]))
    given = give_key_items(sf, items)
    sf.set(k_story, phases[target].value)
    return {"flags": flags, "works": works, "missions": missions, "key_items": given,
            "from": cur, "to": target}


def give_key_items(sf, items: list[tuple[int, int]]) -> int:
    """Put key items into the key-item pocket (count 1 each, nothing doubled)."""
    import pla_edit
    if not items or not sf.has(pla_edit.K_KEY_ITEMS):
        return 0
    have = [e for e in sf.items(pla_edit.K_KEY_ITEMS) if e[0]]
    ids = {i for i, _ in have}
    n = 0
    for it, _c in items:
        if it not in ids:
            have.append((it, 1))
            ids.add(it)
            n += 1
    sf.set_items(pla_edit.K_KEY_ITEMS, have)
    return n


# -- world -------------------------------------------------------------------------------------------------------

def area_flags(n: int) -> list[str]:
    """What opening area n needs: the area itself and its first camp (where travel from the village lands)."""
    return [f"FSYS_AREA_{n:02d}_OPEN", f"FSYS_WARP_OPEN_AREA{n:02d}_01"]


def camp_label(flag: str) -> str:
    """FSYS_WARP_OPEN_AREA02_FT03 -> 'Crimson Mirelands - travel point 3'."""
    rest = flag[len("FSYS_WARP_OPEN_AREA"):]
    try:
        area, point = int(rest[:2]), rest[3:]
    except ValueError:
        return flag
    where = AREAS[area] if area < len(AREAS) else f"Area {area}"
    if point.startswith("FT"):
        return f"{where} - travel point {int(point[2:])}"
    return f"{where} - camp {int(point)}" if area else f"{where} - spot {int(point)}"


def camp_flags(nm: dict[int, Name]) -> list[str]:
    return sorted(n.name for n in nm.values() if n.name.startswith("FSYS_WARP_OPEN_AREA"))
