"""Save editor window: numbers (money...), story progress, world unlocks, other unlocks, team, items, and every
flag / value of the game by name.

Opens build_work/out/save/main.  Every edit changes the save in memory at once; "Save changes" backs the save
up first (save_tools.backup) and re-parses the result before replacing the file.  Game files come from the
dump the launcher is set up with (Settings/config.json exefs_dir / romfs_dir).
"""
from __future__ import annotations

import json
import random
import tkinter as tk
from pathlib import Path
from tkinter import messagebox, simpledialog, ttk

import pla_data
import pla_edit
import pla_save
import pla_story
import save_tools
import ui_kit

# (label, key, max, hint) - u32 values unless the block says otherwise
NUMBERS = [
    ("Money (Pokédollars)", 0x3279D927, 9_999_999, "max 9,999,999"),
    ("Merit points (current)", 0x9D5D1CA5, 999_999, "spend at the Ancient Retreat"),
    ("Merit points (earned total)", 0xC25B0D5A, 999_999, ""),
    ("Satchel upgrades", 0x75CE2CF6, 40, "0-40 (more bag slots)"),
    ("Galaxy Team rank", 0x50FE632A, 10, "0-10 (star rank)"),
    ("Unown found", 0x3EBEE1A7, 28, "0-28"),
    ("Wisps found (total)", 0xB79EF1FE, 107, "0-107"),
    ("Wisps reported to Vessa", 0x8F0D8720, 107, "0-107"),
    ("Starter choice", 0x6960C6EF, 2, "0 Rowlet, 1 Cyndaquil, 2 Oshawott"),
    ("Text speed", 0x92EB0306, 3, "0 slow .. 3 instant"),
]

AREA_NAMES = pla_story.AREAS

RIDES = [("Wyrdeer", 0x47365FE8), ("Ursaluna", 0x4736634E), ("Basculegion", 0x473666B4),
         ("Sneasler", 0x47366A1A), ("Braviary", 0x47334812)]

# (group, label, key) - the "Unlocks" tab
TOGGLES = [
    ("Story (missions done)", "Lord Kleavor calmed", 0x96774421),
    ("Story (missions done)", "Lady Lilligant calmed", 0x3A50000C),
    ("Story (missions done)", "Lord Arcanine calmed", 0xA5981A37),
    ("Story (missions done)", "Lord Electrode calmed", 0x6EF3C712),
    ("Story (missions done)", "Lord Avalugg calmed", 0x424E9F0D),
    ("Story (missions done)", "Origin Dialga defeated", 0x5185ADC0),
    ("Story (missions done)", "Origin Palkia defeated", 0x5E5BFD94),
    ("Story (missions done)", "Arceus defeated (post-game)", 0x2F91EFD3),
    ("Story (missions done)", "Pokédex completed (Azure Flute)", 0xD985E1C2),
    ("Story (missions done)", "Pokédex perfected", 0x98ED661E),
    ("Story (missions done)", "Chose Adaman (Diamond Clan)", 0x669B325F),
    ("Story (missions done)", "Got the other starters", 0x8D45EB90),
    ("Features", "Unown notes", 0xC9127B4E),
    ("Features", "Lost & found satchels", 0xFE837926),
    ("Features", "Mass release in boxes", 0x0C16BEF4),
    ("Features", "Secret box 1", 0xF224CA8E),
    ("Features", "Secret box 2", 0x06924515),
    ("Features", "Secret box 3", 0xF67C6DC8),
    ("Rotom forms", "Fan (Fan Rotom)", 0xC734C80F),
    ("Rotom forms", "Washing machine (Wash Rotom)", 0x62872639),
    ("Rotom forms", "Lawn mower (Mow Rotom)", 0xFB87E941),
    ("Rotom forms", "Microwave (Heat Rotom)", 0xD9A315A0),
    ("Rotom forms", "Refrigerator (Frost Rotom)", 0xAE868040),
    ("Legendary spawns", "Spiritomb", 0x2DC7E4CC),
    ("Legendary spawns", "Uxie", 0x9EC1F2C4),
    ("Legendary spawns", "Mesprit", 0xEF5C95D8),
    ("Legendary spawns", "Azelf", 0xD038BD89),
    ("Legendary spawns", "Heatran", 0x3F6301AC),
    ("Legendary spawns", "Cresselia", 0x85134D02),
    ("Legendary spawns", "Darkrai", 0xEE027506),
    ("Legendary spawns", "Shaymin", 0x0DCE6659),
    ("Legendary spawns", "Tornadus", 0x07D8EC38),
    ("Legendary spawns", "Thundurus", 0x136D3D88),
    ("Legendary spawns", "Landorus", 0xE079071B),
    ("Legendary spawns", "Enamorus", 0x3AA64045),
]


def save_main(work: Path) -> Path:
    return save_tools.save_dir(work) / "main"


def game_dirs(root_dir: Path) -> tuple[Path, Path | None]:
    """(exefs, romfs/bin or None) of the dump the launcher uses: Settings/config.json, then Game/."""
    try:
        cfg = json.loads((root_dir / "Settings" / "config.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        cfg = {}
    exefs = (root_dir / cfg.get("exefs_dir", "Game/exefs")).resolve()
    cands = [(root_dir / cfg["romfs_dir"]).resolve() / "bin"] if cfg.get("romfs_dir") else []
    cands.append(root_dir / "Game" / "romfs" / "bin")
    for c in cands:
        if (c / "pml" / "personal" / "personal_data_total.perbin").exists():
            return exefs, c
    return exefs, pla_data.romfs_bin(root_dir)


class SaveEditor:
    def __init__(self, parent: tk.Misc, colors: dict, root_dir: Path, busy) -> None:
        self.root_dir, self.work, self.busy = root_dir, root_dir / "System" / "build_work", busy
        self.c = colors
        self.win = None
        path = save_main(self.work)
        if not path.exists():
            messagebox.showinfo("Save editor", f"No save yet ({path}).\nPlay until the first autosave, "
                                "or import a save in 'Saves & cheats'.", parent=parent)
            return
        exefs, bin_dir = game_dirs(root_dir)
        if bin_dir is None:
            messagebox.showerror("Save editor", "The game's RomFS is needed for Pokémon names, stats and the "
                                 "story. Set up your game files first (Game files card).", parent=parent)
            return
        try:
            parent.configure(cursor="watch")
            parent.update_idletasks()
        except tk.TclError:
            pass
        try:
            keys = pla_save.keys_from_game(exefs, root_dir / "System" / "Build" / "Cache" / "modules", sample=path)
            self.gd = pla_data.load(bin_dir)
            self.sf = pla_edit.SaveFile(path, keys)
            self.names = pla_story.names(bin_dir)
            self.phases = pla_story.story(bin_dir)
        except Exception as e:           # noqa: BLE001 - show any load problem to the user
            messagebox.showerror("Save editor", f"Could not open the save:\n{e}", parent=parent)
            return
        finally:
            try:
                parent.configure(cursor="")
            except tk.TclError:
                pass
        self.path = path
        self.party = self.sf.party()
        self.dirty = False
        self._loading = False            # True while the widgets are refreshed from the save (no writes back)
        self._flag_vars: list[tuple[tk.BooleanVar, list[int]]] = []

        win = self.win = tk.Toplevel(parent)
        win.title("Save editor & cheats")
        ui_kit.window_icon(win, "saves")
        win.configure(bg=self.c["card"])
        win.geometry("980x720")
        win.minsize(820, 560)
        win.transient(parent)
        top = ttk.Frame(win, style="Card.TFrame", padding=(12, 10, 12, 0))
        top.pack(fill="x")
        ttk.Label(top, text="Save editor & cheats", style="Head.TLabel").pack(side="left")
        self.state_lbl = ttk.Label(top, text=f"{path}", style="Muted.TLabel")
        self.state_lbl.pack(side="left", padx=12)
        bottom = ttk.Frame(win, style="Card.TFrame", padding=(12, 0, 12, 10))
        bottom.pack(side="bottom", fill="x")
        ttk.Label(bottom, text="Nothing is written until 'Save changes'. A backup is made first "
                  "(Saves & cheats > Restore). Close the game before saving.", style="Muted.TLabel").pack(side="left")
        ttk.Button(bottom, text="Close", command=self.close).pack(side="right")
        ttk.Button(bottom, text="💾  Save changes", command=self.write).pack(side="right", padx=6)
        nb = self.nb = ttk.Notebook(win)
        nb.pack(fill="both", expand=True, padx=12, pady=8)
        self._tab_numbers(nb)
        self._tab_story(nb)
        self._tab_world(nb)
        self._tab_toggles(nb)
        self._tab_team(nb)
        self._tab_items(nb)
        self._tab_flags(nb)
        win.protocol("WM_DELETE_WINDOW", self.close)

    # -- helpers ---------------------------------------------------------------
    def _frame(self, nb, title) -> ttk.Frame:
        outer = ttk.Frame(nb, style="Card.TFrame", padding=10)
        nb.add(outer, text=title)
        return outer

    def _scroll(self, parent) -> ttk.Frame:
        canvas = tk.Canvas(parent, bg=self.c["card"], highlightthickness=0)
        sb = ttk.Scrollbar(parent, orient="vertical", command=canvas.yview)
        inner = ttk.Frame(canvas, style="Card.TFrame")
        inner.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.create_window((0, 0), window=inner, anchor="nw")
        canvas.configure(yscrollcommand=sb.set)
        canvas.pack(side="left", fill="both", expand=True)
        sb.pack(side="right", fill="y")
        # the wheel scrolls this list only while the pointer is over it (bind_all would take it from the launcher)
        wheel = lambda e: canvas.yview_scroll(int(-e.delta / 120), "units")
        canvas.bind("<Enter>", lambda e: canvas.bind_all("<MouseWheel>", wheel))
        canvas.bind("<Leave>", lambda e: canvas.unbind_all("<MouseWheel>"))
        return inner

    def _changed(self) -> None:
        if self._loading:
            return
        self.dirty = True
        self.state_lbl.configure(text="unsaved changes")

    def _bool(self, key: int) -> bool | None:
        b = self.sf.by_key.get(key)
        return bool(b.value) if b is not None and b.type in (1, 2) else None

    def _flag_check(self, parent, text: str, keys: list[int], **grid) -> tk.BooleanVar | None:
        """A checkbox that sets save flags directly; shows the first key's state.  None if the save lacks it."""
        keys = [k for k in keys if self._bool(k) is not None]
        if not keys:
            return None
        v = tk.BooleanVar(value=bool(self._bool(keys[0])))

        def on_change(*_):
            if self._loading:
                return
            for k in keys:
                self.sf.set(k, bool(v.get()))
            self._changed()
        v.trace_add("write", on_change)
        self._flag_vars.append((v, keys))
        ttk.Checkbutton(parent, text=text, variable=v).grid(**grid)
        return v

    def _refresh_flags(self) -> None:
        """Show the save's current values again (after a story jump, a group button, ...)."""
        self._loading = True
        try:
            for v, keys in self._flag_vars:
                v.set(bool(self._bool(keys[0])))
            for key, (v, _mx, _orig) in self.num_vars.items():
                v.set(str(self.sf.get(key)))
            self.num_vars = {k: (v, mx, v.get()) for k, (v, mx, _o) in self.num_vars.items()}
            self.story_lbl.configure(text=pla_story.describe(self.phases, self.sf.get(pla_story.key_of("WPHA_STORY"))))
            self._fill_story_targets()
            self._fill_flags()
        finally:
            self._loading = False

    # -- numbers ---------------------------------------------------------------
    def _tab_numbers(self, nb) -> None:
        f = self._frame(nb, "Money & numbers")
        self.num_vars = {}
        for r, (label, key, mx, hint) in enumerate(NUMBERS):
            if not self.sf.has(key) or self.sf.get(key) is None:
                continue
            ttk.Label(f, text=label, style="Card.TLabel").grid(row=r, column=0, sticky="w", pady=3)
            v = tk.StringVar(value=str(self.sf.get(key)))
            self.num_vars[key] = (v, mx, v.get())
            ttk.Entry(f, textvariable=v, width=14).grid(row=r, column=1, padx=8)
            ttk.Button(f, text="Max", width=6, command=lambda v=v, mx=mx: v.set(str(mx))).grid(row=r, column=2)
            ttk.Label(f, text=hint, style="Muted.TLabel").grid(row=r, column=3, sticky="w", padx=8)
            v.trace_add("write", lambda *_: self._changed())

    def _apply_numbers(self) -> str | None:
        """Write the numbers that were changed (an untouched value is kept exactly as the game left it)."""
        for key, (v, mx, orig) in self.num_vars.items():
            if v.get() == orig:
                continue
            try:
                n = int(v.get().replace(",", "").replace(".", "").strip())
            except ValueError:
                return f"'{v.get()}' is not a number"
            n = max(0, min(mx, n))
            b = self.sf.by_key[key]
            n = min(n, {8: 0xFF, 9: 0xFFFF, 12: 0x7F, 13: 0x7FFF, 14: 0x7FFFFFFF}.get(b.type, n))
            self.sf.set(key, n)
        return None

    # -- story -----------------------------------------------------------------
    def _tab_story(self, nb) -> None:
        f = self._frame(nb, "Story")
        self.story_lbl = ttk.Label(f, text=pla_story.describe(self.phases, self.sf.get(pla_story.key_of("WPHA_STORY"))),
                                   style="Head.TLabel")
        self.story_lbl.pack(anchor="w")
        ttk.Label(f, text="Move your story forward to a point of your choice: the game's own story table is played "
                  "through up to there - story flags, missions, areas, camps, rides and key items (plates, flutes) "
                  "are set exactly as the game sets them. Pokémon and ordinary items you would have been given are "
                  "not added. You keep standing where you saved.", style="Muted.TLabel", wraplength=880,
                  justify="left").pack(anchor="w", pady=(4, 10))
        row = ttk.Frame(f, style="Card.TFrame")
        row.pack(fill="both", expand=True)
        self.story_list = tk.Listbox(row, height=16, bg=self.c["bg"], fg=self.c["text"], font=("Segoe UI", 11),
                                     selectbackground=self.c["accent"], highlightthickness=0, activestyle="none",
                                     exportselection=False)
        self.story_list.pack(side="left", fill="both", expand=True)
        side = ttk.Frame(row, style="Card.TFrame", padding=(12, 0))
        side.pack(side="left", fill="y")
        self.story_all = tk.BooleanVar(value=False)
        ttk.Checkbutton(side, text="Show every story step", variable=self.story_all,
                        command=self._fill_story_targets).pack(anchor="w")
        ttk.Button(side, text="Move the story here", command=self._story_jump).pack(anchor="w", pady=(10, 0))
        self.story_info = ttk.Label(side, text="", style="Muted.TLabel", wraplength=280, justify="left")
        self.story_info.pack(anchor="w", pady=(10, 0))
        self._fill_story_targets()

    def _fill_story_targets(self) -> None:
        self.story_list.delete(0, "end")
        self._story_targets = []
        if not self.phases:
            self.story_list.insert("end", "(the story table was not found in the game files)")
            return
        cur = pla_story.current_index(self.phases, self.sf.get(pla_story.key_of("WPHA_STORY")))
        if self.story_all.get():
            clean = pla_story.clean_targets(self.phases)
            labels = {m.target: m.label for m in pla_story.milestones(self.phases)}
            items = [(i, f"Step {i + 1}" + (f"  -  {labels[i]}" if i in labels else ""))
                     for i in range(cur + 1, len(self.phases)) if clean[i]]
        else:
            items = [(m.target, f"Just after: {m.label}") for m in pla_story.milestones(self.phases) if m.target > cur]
        for t, text in items:
            self._story_targets.append(t)
            self.story_list.insert("end", text)
        if not items:
            self.story_list.insert("end", "Nothing ahead - your story is already past every point.")

    def _story_jump(self) -> None:
        sel = self.story_list.curselection()
        if not sel or sel[0] >= len(self._story_targets):
            messagebox.showinfo("Story", "Pick a point in the list first.", parent=self.win)
            return
        target = self._story_targets[sel[0]]
        text = self.story_list.get(sel[0])
        if not messagebox.askyesno("Story", f"Move the story forward to\n\n{text}\n\nThis cannot be undone in the "
                                   "editor (the backup made on saving can bring it back). Go on?", parent=self.win):
            return
        try:
            r = pla_story.jump(self.sf, self.phases, target)
        except ValueError as e:
            messagebox.showerror("Story", str(e), parent=self.win)
            return
        self.story_info.configure(text=f"Done: {r['to'] - r['from']} story steps, {r['flags']} flags, "
                                       f"{r['missions']} missions, {r['works']} values, {r['key_items']} key items.\n"
                                       "Press 'Save changes' to keep it.")
        self._changed()
        self._refresh_flags()

    # -- world -----------------------------------------------------------------
    def _tab_world(self, nb) -> None:
        f = self._frame(nb, "World")
        ttk.Label(f, text="For a clean unlock use the Story tab (it plays the story up to there). Ticking an area "
                  "here opens it and its first camp right away; its story events may then start when you get there.",
                  style="Muted.TLabel", wraplength=880, justify="left").pack(anchor="w")
        inner = self._scroll(f)
        row = 0

        def head(text, keys):
            nonlocal row
            ttk.Label(inner, text=text, style="Head.TLabel").grid(row=row, column=0, sticky="w", pady=(10, 2))
            ttk.Button(inner, text="All on", width=8, command=lambda: self._set_keys(keys, True)).grid(
                row=row, column=1, sticky="w")
            ttk.Button(inner, text="All off", width=8, command=lambda: self._set_keys(keys, False)).grid(
                row=row, column=2, sticky="w")
            row += 1

        def check(text, keys):
            nonlocal row
            if self._flag_check(inner, text, keys, row=row, column=0, columnspan=3, sticky="w", padx=14):
                row += 1

        k = pla_story.key_of
        areas = [(f"{AREA_NAMES[n]}", [k(x) for x in pla_story.area_flags(n)]) for n in range(1, 7)]
        head("Areas", [x for _, ks in areas for x in ks])
        for text, ks in areas:
            check(text, ks)
        camps = pla_story.camp_flags(self.names)
        head("Camps and travel points", [k(c) for c in camps])
        for c in camps:
            check(pla_story.camp_label(c), [k(c)])
        travel = [("Fast travel", [k("FSYS_CAN_USE_FAST_TRAVEL")]),
                  ("Space-time distortions", [k("FSYS_WORMHOLE_OPEN")])]
        head("Travel", [x for _, ks in travel for x in ks])
        for text, ks in travel:
            check(text, ks)
        head("Ride Pokémon", [key for _, key in RIDES])
        for text, key in RIDES:
            check(text, [key])

    def _set_keys(self, keys, on: bool) -> None:
        for key in keys:
            if self._bool(key) is not None:
                self.sf.set(key, on)
        self._changed()
        self._refresh_flags()

    # -- toggles ---------------------------------------------------------------
    def _tab_toggles(self, nb) -> None:
        f = self._frame(nb, "Unlocks")
        ttk.Label(f, text="Ticked = done / unlocked. Skipping story steps here can confuse the game's scripts - "
                  "the Story tab moves the story properly.", style="Muted.TLabel").pack(anchor="w")
        inner = self._scroll(f)
        groups: dict[str, list] = {}
        for g, label, key in TOGGLES:
            groups.setdefault(g, []).append((label, key))
        row = 0
        for g, items in groups.items():
            keys = [key for _l, key in items]
            ttk.Label(inner, text=g, style="Head.TLabel").grid(row=row, column=0, sticky="w", pady=(10, 2))
            ttk.Button(inner, text="All on", width=8,
                       command=lambda ks=keys: self._set_keys(ks, True)).grid(row=row, column=1, sticky="w")
            ttk.Button(inner, text="All off", width=8,
                       command=lambda ks=keys: self._set_keys(ks, False)).grid(row=row, column=2, sticky="w")
            row += 1
            for label, key in items:
                if self._flag_check(inner, label, [key], row=row, column=0, columnspan=3, sticky="w", padx=14):
                    row += 1

    # -- every flag ------------------------------------------------------------
    def _tab_flags(self, nb) -> None:
        f = self._frame(nb, "All flags")
        bar = ttk.Frame(f, style="Card.TFrame")
        bar.pack(fill="x")
        ttk.Label(bar, text="Search", style="Card.TLabel").pack(side="left")
        self.flag_q = tk.StringVar()
        ent = ttk.Entry(bar, textvariable=self.flag_q, width=36)
        ent.pack(side="left", padx=6)
        self.flag_kind = tk.StringVar(value="all")
        for val, text in (("all", "All"), ("flag", "Flags"), ("work", "Values"), ("mission", "Missions")):
            ttk.Radiobutton(bar, text=text, value=val, variable=self.flag_kind,
                            command=self._fill_flags).pack(side="left", padx=4)
        ttk.Label(f, text="Every flag and value of the game by its own name (FSYS = system, FEVE = event, FMAP = map, "
                  "W... = values, mainN-M = missions, 255 = done). Double-click to change one.",
                  style="Muted.TLabel", wraplength=880, justify="left").pack(anchor="w", pady=(6, 6))
        holder = ttk.Frame(f, style="Card.TFrame")
        holder.pack(fill="both", expand=True)
        tv = self.flag_tv = ttk.Treeview(holder, columns=("name", "kind", "value"), show="headings",
                                         selectmode="browse")
        for col, text, w in (("name", "Name", 520), ("kind", "Kind", 140), ("value", "Value", 120)):
            tv.heading(col, text=text)
            tv.column(col, width=w, anchor="w")
        sb = ttk.Scrollbar(holder, orient="vertical", command=tv.yview)
        tv.configure(yscrollcommand=sb.set)
        tv.pack(side="left", fill="both", expand=True)
        sb.pack(side="right", fill="y")
        tv.bind("<Double-1>", self._edit_flag)
        tv.bind("<Return>", self._edit_flag)
        missions = sorted({a[1] for ph in self.phases for a in ph.actions if a[0].startswith("q_")})
        rows = [(key, n.name, n.kind) for key, n in self.names.items()]
        rows += [(pla_story.key_of(m), m, "mission") for m in missions]
        self._flag_rows = sorted(((k, nm, kind) for k, nm, kind in rows if k in self.sf.by_key), key=lambda r: r[1])
        self._flag_after = None
        self.flag_q.trace_add("write", lambda *_: self._flag_search_later())
        self._fill_flags()

    def _flag_value(self, key: int) -> str:
        b = self.sf.by_key[key]
        if b.type in (1, 2):
            return "on" if b.value else "off"
        if b.type == 4 and len(b.data) == 1:
            return str(b.data[0])
        v = b.value
        return "-" if v is None else str(v)

    def _flag_search_later(self) -> None:
        if self._flag_after:
            self.win.after_cancel(self._flag_after)
        self._flag_after = self.win.after(180, self._fill_flags)

    def _fill_flags(self) -> None:
        self._flag_after = None
        tv = self.flag_tv
        q = self.flag_q.get().strip().upper()
        kind = self.flag_kind.get()
        tv.delete(*tv.get_children())
        for key, name, k in self._flag_rows:
            if (kind != "all" and k != kind) or (q and q not in name.upper()):
                continue
            tv.insert("", "end", iid=str(key), values=(name, k, self._flag_value(key)))

    def _edit_flag(self, event=None) -> None:
        sel = self.flag_tv.selection()
        if not sel:
            return
        key = int(sel[0])
        b = self.sf.by_key[key]
        name = self.flag_tv.set(sel[0], "name")
        if b.type in (1, 2):
            b.set_value(not b.value)
        elif b.type == 4 and len(b.data) == 1:
            n = simpledialog.askinteger("Mission", f"{name}\n0 = not started, 255 = done", parent=self.win,
                                        initialvalue=b.data[0], minvalue=0, maxvalue=255)
            if n is None:
                return
            b.data = bytes([n])
        elif b.value is not None:
            if b.type in (16, 17):
                n = simpledialog.askfloat("Value", name, parent=self.win, initialvalue=b.value)
            else:
                n = simpledialog.askinteger("Value", name, parent=self.win, initialvalue=b.value)
            if n is None:
                return
            try:
                b.set_value(n)
            except Exception as e:       # noqa: BLE001 - struct range errors
                messagebox.showerror("Value", f"Not stored: {e}", parent=self.win)
                return
        else:
            return
        self._changed()
        self._refresh_flags()
        if self.flag_tv.exists(sel[0]):
            self.flag_tv.selection_set(sel[0])
            self.flag_tv.see(sel[0])

    # -- team ------------------------------------------------------------------
    def _tab_team(self, nb) -> None:
        f = self._frame(nb, "Team")
        left = ttk.Frame(f, style="Card.TFrame")
        left.pack(side="left", fill="y")
        self.team_list = tk.Listbox(left, width=30, height=8, bg=self.c["bg"], fg=self.c["text"],
                                    selectbackground=self.c["accent"], highlightthickness=0,
                                    font=("Segoe UI", 11), activestyle="none", exportselection=False)
        self.team_list.pack(fill="y")
        self._selected_slot = 0
        self.team_list.bind("<<ListboxSelect>>", self._on_slot_select)
        right = ttk.Frame(f, style="Card.TFrame", padding=(14, 0))
        right.pack(side="left", fill="both", expand=True)
        self.species = self.gd.present_species()
        self.sp_labels = [f"{s[2]}  (#{s[0]})" for s in self.species]
        self.sp_lower = [x.lower() for x in self.sp_labels]
        self.sp_var = tk.StringVar()
        self.lvl_var = tk.StringVar(value="50")
        self.shiny_var, self.alpha_var = tk.BooleanVar(), tk.BooleanVar()
        self.nat_var = tk.StringVar()
        self.nick_var = tk.StringVar()

        ttk.Label(right, text="Pokémon (type to search)", style="Card.TLabel").grid(row=0, column=0, sticky="w")
        self.sp_box = ttk.Combobox(right, textvariable=self.sp_var, values=self.sp_labels, width=34)
        self.sp_box.grid(row=0, column=1, sticky="w", pady=3)
        self._sp_after = None
        self.sp_box.bind("<KeyRelease>", self._filter_species_later)
        ttk.Label(right, text="Level (1-100)", style="Card.TLabel").grid(row=1, column=0, sticky="w")
        ttk.Spinbox(right, from_=1, to=100, textvariable=self.lvl_var, width=6).grid(row=1, column=1, sticky="w", pady=3)
        ttk.Label(right, text="Nickname", style="Card.TLabel").grid(row=2, column=0, sticky="w")
        ttk.Entry(right, textvariable=self.nick_var, width=16).grid(row=2, column=1, sticky="w", pady=3)
        ttk.Label(right, text="Nature", style="Card.TLabel").grid(row=3, column=0, sticky="w")
        ttk.Combobox(right, textvariable=self.nat_var, values=self.gd.nature_names[:25], width=14,
                     state="readonly").grid(row=3, column=1, sticky="w", pady=3)
        ttk.Checkbutton(right, text="Shiny", variable=self.shiny_var).grid(row=4, column=1, sticky="w")
        ttk.Checkbutton(right, text="Alpha", variable=self.alpha_var).grid(row=5, column=1, sticky="w")
        btns = ttk.Frame(right, style="Card.TFrame")
        btns.grid(row=6, column=0, columnspan=2, sticky="w", pady=(10, 4))
        ttk.Button(btns, text="Put this Pokémon in the slot", command=self._replace_slot).pack(side="left")
        ttk.Button(btns, text="Apply level/nature/shiny/alpha", command=self._edit_slot).pack(side="left", padx=6)
        btns2 = ttk.Frame(right, style="Card.TFrame")
        btns2.grid(row=7, column=0, columnspan=2, sticky="w")
        ttk.Button(btns2, text="Perfect IVs + max effort levels", command=self._max_slot).pack(side="left")
        ttk.Button(btns2, text="Heal team", command=self._heal).pack(side="left", padx=6)
        self.info = ttk.Label(right, text="", style="Muted.TLabel", justify="left", wraplength=480)
        self.info.grid(row=8, column=0, columnspan=2, sticky="w", pady=(12, 0))
        ttk.Label(right, text="New Pokémon get the moves they learn up to their level, a random nature, "
                  "and your trainer data (OT, ball) from the slot they replace.\nEmpty slots copy your "
                  "first Pokémon's trainer data.", style="Muted.TLabel", justify="left",
                  wraplength=480).grid(row=9, column=0, columnspan=2, sticky="w", pady=(12, 0))
        self._refresh_team()

    def _filter_species_later(self, event=None) -> None:
        if event is not None and event.keysym in ("Up", "Down", "Return", "Escape", "Tab"):
            return
        if self._sp_after:
            self.win.after_cancel(self._sp_after)
        self._sp_after = self.win.after(150, self._filter_species)

    def _filter_species(self) -> None:
        self._sp_after = None
        t = self.sp_var.get().lower()
        self.sp_box.configure(values=[x for x, lo in zip(self.sp_labels, self.sp_lower) if t in lo]
                              if t else self.sp_labels)

    def _on_slot_select(self, event=None) -> None:
        sel = self.team_list.curselection()
        if sel:
            self._selected_slot = sel[0]
        self._show_slot()

    def _refresh_team(self) -> None:
        idx = self._selected_slot
        self.team_list.delete(0, "end")
        for i, m in enumerate(self.party):
            if m.is_empty:
                self.team_list.insert("end", f"{i + 1}.  (empty)")
            else:
                tag = (" ★" if m.shiny else "") + (" α" if m.alpha else "")
                self.team_list.insert("end", f"{i + 1}.  {m.nickname}  Lv {m.level}{tag}")
        idx = max(0, min(idx, len(self.party) - 1))
        self._selected_slot = idx
        self.team_list.selection_clear(0, "end")
        self.team_list.selection_set(idx)
        self.team_list.activate(idx)
        self.team_list.see(idx)
        self._show_slot()

    def _slot(self) -> int:
        return self._selected_slot

    def _show_slot(self) -> None:
        m = self.party[self._slot()]
        if m.is_empty:
            self.info.configure(text="Empty slot - pick a Pokémon and press 'Put this Pokémon in the slot'.")
            return
        g = self.gd
        name = g.species_names[m.species] if m.species < len(g.species_names) else str(m.species)
        self.sp_var.set(next((f"{s[2]}  (#{s[0]})" for s in self.species
                              if s[0] == m.species and s[1] == m.form), name))
        self.lvl_var.set(str(m.level))
        self.nick_var.set(m.nickname)
        self.nat_var.set(g.nature_names[m.nature] if m.nature < len(g.nature_names) else "")
        self.shiny_var.set(m.shiny)
        self.alpha_var.set(m.alpha)
        moves = ", ".join(g.move_names[x] for x in m.moves if x and x < len(g.move_names))
        st = m.stats()
        self.info.configure(text=f"{name}  Lv {m.level}   Ability: {g.ability_names[m.ability] if m.ability < len(g.ability_names) else m.ability}\n"
                                 f"Moves: {moves}\nStats HP/Atk/Def/Spe/SpA/SpD: {'/'.join(map(str, st))}\n"
                                 f"IVs: {'/'.join(map(str, m.ivs))}   Effort levels: {'/'.join(map(str, m.gvs))}")

    def _picked(self):
        t = self.sp_var.get()
        for s in self.species:
            if f"{s[2]}  (#{s[0]})" == t:
                return s
        matches = [s for s in self.species if t.lower() and t.lower() in s[2].lower()]
        return matches[0] if len(matches) == 1 else None

    def _level(self) -> int:
        try:
            return max(1, min(100, int(self.lvl_var.get())))
        except ValueError:
            return 50

    def _replace_slot(self) -> None:
        s = self._picked()
        if s is None:
            messagebox.showinfo("Team", "Pick a Pokémon from the list first.", parent=self.win)
            return
        i = self._slot()
        m = self.party[i]
        if m.is_empty:                    # copy trainer data from the first real Pokémon
            src = next((x for x in self.party if not x.is_empty), None)
            if src is None:
                messagebox.showinfo("Team", "Your team is empty - catch one Pokémon in the game first.",
                                    parent=self.win)
                return
            m = pla_edit.Pokemon(bytearray(src.d))
            self.party[i] = m
        m.make_species(self.gd, s[0], s[1], self._level(), random.Random())
        self._apply_slot_opts(m, nickname=False)
        self._changed()
        self._refresh_team()

    def _apply_slot_opts(self, m, nickname=True) -> None:
        if self.nat_var.get() in self.gd.nature_names[:25] and nickname:
            m.nature = self.gd.nature_names.index(self.nat_var.get())
        if nickname and self.nick_var.get().strip():
            new = self.nick_var.get().strip()[:12]
            if new != m.nickname:
                m.nickname = new
                m._w32(0x94, m._u32(0x94) | 0x80000000)    # nicknamed
        m.shiny = self.shiny_var.get()
        m.alpha = self.alpha_var.get()
        m.set_level(self.gd, self._level())

    def _edit_slot(self) -> None:
        m = self.party[self._slot()]
        if m.is_empty:
            return
        self._apply_slot_opts(m)
        self._changed()
        self._refresh_team()

    def _max_slot(self) -> None:
        m = self.party[self._slot()]
        if m.is_empty:
            return
        m.ivs = [31] * 6
        m.gvs = [10] * 6
        m.refresh(self.gd)
        self._changed()
        self._refresh_team()

    def _heal(self) -> None:
        for m in self.party:
            if not m.is_empty:
                m.refresh(self.gd)
        self._changed()
        self._refresh_team()

    # -- items -----------------------------------------------------------------
    def _tab_items(self, nb) -> None:
        f = self._frame(nb, "Items")
        ttk.Label(f, text="Satchel (bag)", style="Head.TLabel").grid(row=0, column=0, sticky="w")
        self.bag_count = tk.StringVar(value="999")
        ttk.Label(f, text="Set the count of every item in the satchel to", style="Card.TLabel").grid(
            row=1, column=0, sticky="w")
        ttk.Spinbox(f, from_=1, to=999, textvariable=self.bag_count, width=6).grid(row=1, column=1, padx=6)
        ttk.Button(f, text="Apply", command=self._bag_all).grid(row=1, column=2)
        ttk.Label(f, text="Add an item to the pasture storage (no satchel space needed)",
                  style="Head.TLabel").grid(row=2, column=0, columnspan=3, sticky="w", pady=(16, 2))
        owned = {it for k in (pla_edit.K_ITEMS, pla_edit.K_STORAGE, 0xF5D9F4A5) if self.sf.has(k)
                 for it, n in self.sf.items(k) if it}
        names = self.gd.item_names
        self.item_labels = sorted({f"{names[i]}  (#{i})" for i in owned if i < len(names) and names[i]})
        self.all_items = sorted({f"{n}  (#{i})" for i, n in enumerate(names) if n and i})
        self.item_var, self.item_n = tk.StringVar(), tk.StringVar(value="999")
        self.item_all = tk.BooleanVar(value=False)
        box = ttk.Combobox(f, textvariable=self.item_var, values=self.item_labels, width=34)
        box.grid(row=3, column=0, sticky="w")
        ttk.Spinbox(f, from_=1, to=999, textvariable=self.item_n, width=6).grid(row=3, column=1, padx=6)
        ttk.Button(f, text="Add", command=self._add_item).grid(row=3, column=2)
        ttk.Checkbutton(f, text="Show every item name (some may not exist in this game)",
                        variable=self.item_all,
                        command=lambda: box.configure(values=self.all_items if self.item_all.get()
                                                      else self.item_labels)).grid(row=4, column=0, sticky="w")
        self.item_info = ttk.Label(f, text="", style="Muted.TLabel")
        self.item_info.grid(row=5, column=0, columnspan=3, sticky="w", pady=(10, 0))

    def _bag_all(self) -> None:
        try:
            n = max(1, min(999, int(self.bag_count.get())))
        except ValueError:
            return
        if not self.sf.has(pla_edit.K_ITEMS):
            return
        items = self.sf.items(pla_edit.K_ITEMS)
        self.sf.set_items(pla_edit.K_ITEMS, [(it, n if it else 0) for it, _ in items])
        self.item_info.configure(text=f"{sum(1 for it, _ in items if it)} satchel items set to {n}.")
        self._changed()

    def _add_item(self) -> None:
        t = self.item_var.get()
        if "(#" not in t or not self.sf.has(pla_edit.K_STORAGE):
            return
        it = int(t.rsplit("(#", 1)[1].rstrip(")"))
        try:
            n = max(1, min(999, int(self.item_n.get())))
        except ValueError:
            return
        entries = [e for e in self.sf.items(pla_edit.K_STORAGE) if e[0]]
        for j, (x, _c) in enumerate(entries):
            if x == it:
                entries[j] = (it, n)
                break
        else:
            entries.append((it, n))
        self.sf.set_items(pla_edit.K_STORAGE, entries)
        self.item_info.configure(text=f"{t.split('  (#')[0]} x{n} is in the pasture storage.")
        self._changed()

    # -- write -----------------------------------------------------------------
    def write(self) -> None:
        if self.busy():
            return
        err = self._apply_numbers()
        if err:
            messagebox.showerror("Save editor", err, parent=self.win)
            return
        self.sf.set_party(self.party)
        try:
            save_tools.backup(self.work, "before_edit")
            self.sf.save()
        except Exception as e:           # noqa: BLE001
            messagebox.showerror("Save editor", f"Not saved: {e}", parent=self.win)
            return
        self.dirty = False
        self._refresh_flags()
        self.state_lbl.configure(text="saved ✓ (backup made)")

    def close(self) -> None:
        if self.dirty and not messagebox.askyesno("Save editor", "Discard unsaved changes?", parent=self.win):
            return
        self.win.unbind_all("<MouseWheel>")
        self.win.destroy()
