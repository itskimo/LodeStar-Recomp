"""Mods window: the mods the game finds (sw_app.exe --list-mods), on/off, priority order, cheats, mod folders.
Writes Settings/mods.json (mods_cfg.py, format in MODS.md).  Changes apply the next time the game starts."""
from __future__ import annotations

import ui_kit
import json
import os
import queue
import subprocess
import sys
import threading
import tkinter as tk
import tkinter.font as tkfont
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

import mods_cfg
import modbrowser_cli as mbc

THUMB_W, THUMB_H = 160, 90
_THUMB_LOCK = threading.Lock()                       # installed_thumbs.json: written from worker threads
# icon-font glyph (Segoe Fluent Icons / MDL2 Assets), and the text used without that font
GLYPHS = {"up": ("", "Up"), "down": ("", "Down"), "cheats": ("", "Cheats"),
          "settings": ("", "Settings"), "update": ("", "Update"), "folder": ("", "Folder"),
          "trash": ("", "Remove")}
_ICON_FONT: str | None = None


def _icon_font() -> str:
    global _ICON_FONT
    if _ICON_FONT is None:
        fams = set(tkfont.families())
        _ICON_FONT = next((f for f in ("Segoe Fluent Icons", "Segoe MDL2 Assets") if f in fams), "")
    return _ICON_FONT


def _open(path: Path) -> None:
    try:
        if sys.platform == "win32":
            os.startfile(str(path))  # noqa: S606 - opens a folder / log in Explorer
        else:
            subprocess.Popen(["xdg-open", str(path)])
    except OSError as e:
        messagebox.showerror("Mods", f"Cannot open {path}:\n{e}")


def _open_text(path: Path) -> None:
    """A mod's settings file in its editor; Notepad when Windows has none for that kind of file."""
    if sys.platform != "win32":
        _open(path)
        return
    try:
        os.startfile(str(path))  # noqa: S606
    except OSError:
        subprocess.Popen(["notepad.exe", str(path)])  # noqa: S603,S607


def _recycle(path: Path) -> bool:
    """The folder to the Recycle Bin (it can be restored from there).  False if that did not happen."""
    if sys.platform != "win32":
        return False
    import ctypes
    import ctypes.wintypes as wt

    class Op(ctypes.Structure):
        _fields_ = [("hwnd", wt.HWND), ("wFunc", wt.UINT), ("pFrom", wt.LPCWSTR), ("pTo", wt.LPCWSTR),
                    ("fFlags", ctypes.c_ushort), ("aborted", wt.BOOL), ("maps", ctypes.c_void_p),
                    ("title", wt.LPCWSTR)]
    # FO_DELETE; FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI; pFrom ends in two NULs
    op = Op(None, 3, str(path) + "\0", None, 0x40 | 0x10 | 0x4 | 0x400, False, None, None)
    return ctypes.windll.shell32.SHFileOperationW(ctypes.byref(op)) == 0 and not op.aborted and not path.exists()


class ModsWindow:
    """The mod list.  parent=None: its own window; parent=<frame>: built inside it (the launcher's Mods tab)."""

    def __init__(self, root: tk.Misc, root_dir: Path, exe: Path, colors: dict, parent: tk.Misc | None = None,
                 cli: "mbc.Cli | None" = None):
        self.c = colors
        self.cli = cli                                  # mb_cli.exe: uninstall / updates of browser-installed mods
        self.updates: dict[str, str] = {}               # folder -> newer version
        self.embedded = parent is not None
        self.root_dir = Path(root_dir)
        self.exe = Path(exe)
        self.cfg_path = self.root_dir / "Settings" / "mods.json"
        self.mods_dir = self.root_dir / "Mods"
        self.cfg = mods_cfg.load(self.cfg_path)
        self.rows: list[dict] = []
        self.listing: dict = {}
        self._results: queue.Queue = queue.Queue()     # worker thread -> UI thread (Tk is not thread-safe)

        if self.embedded:
            w = self.win = parent
        else:
            w = self.win = tk.Toplevel(root)
            w.title("Mods")
            w.configure(bg=colors["card"])
            w.transient(root)
            w.geometry("980x640")
            w.minsize(860, 520)
        f = ttk.Frame(w, style="Card.TFrame", padding=12)
        f.pack(fill="both", expand=True)
        ttk.Label(f, text="Mods", style="Head.TLabel").pack(anchor="w")
        intro = ttk.Label(f, text=(f"Put mods into {self.mods_dir} - any emulator layout works (yuzu / Eden load/, Ryujinx "
                                   "mods/contents/, Atmosphere contents/, or one folder per mod with romfs/ exefs/ cheats/). "
                                   "First in the list = highest priority. Code (exefs) patches cannot work in the "
                                   "recompiled game: they are reported in the log and skipped. See MODS.md."),
                          style="Muted.TLabel", wraplength=930, justify="left")
        intro.pack(anchor="w", pady=(2, 8))

        opts = ttk.Frame(f, style="Card.TFrame")
        opts.pack(fill="x")
        self.var_on = tk.BooleanVar(value=bool(self.cfg.get("enabled", True)))
        self.var_emu = tk.BooleanVar(value=bool(self.cfg.get("search_emulator_dirs", False)))
        ttk.Checkbutton(opts, text="Load mods", variable=self.var_on).pack(side="left")
        ttk.Checkbutton(opts, text="Also use the mod folders of installed emulators (yuzu, Eden, suyu, Ryujinx ...)",
                        variable=self.var_emu, command=self.refresh).pack(side="left", padx=(16, 0))
        extra = ttk.Frame(f, style="Card.TFrame")
        extra.pack(fill="x", pady=(6, 0))
        ttk.Label(extra, text="Extra mods folder:").pack(side="left")
        dirs = self.cfg.get("mods_dirs") or []
        self.var_dir = tk.StringVar(value=dirs[0] if isinstance(dirs, list) and dirs else str(dirs or ""))
        ttk.Entry(extra, textvariable=self.var_dir, width=70).pack(side="left", padx=6, fill="x", expand=True)
        ttk.Button(extra, text="Browse...", command=self._browse).pack(side="left")

        # bottom rows first (side=bottom): they always stay visible, the list gets what is left
        bottom = ttk.Frame(f, style="Card.TFrame")
        bottom.pack(side="bottom", fill="x", pady=(8, 0))
        if not self.embedded:
            ttk.Button(bottom, text="Close", command=self.close).pack(side="right")
            w.protocol("WM_DELETE_WINDOW", self.close)
        for text, cmd in (("Save", self.save), ("Mod log", self._open_log), ("Mods folder", self._open_dir),
                          ("Check updates", self.check_updates), ("Refresh", self.refresh)):
            ttk.Button(bottom, text=text, command=cmd).pack(side="right", padx=(0, 6))
        # after the buttons: on a narrow window the note gives way, never a button
        ttk.Label(bottom, text="Changes apply the next time the game starts.", style="Muted.TLabel").pack(side="left")
        self.status = tk.StringVar(value="")
        status = ttk.Label(f, textvariable=self.status, style="Muted.TLabel", wraplength=930, justify="left")
        status.pack(side="bottom", anchor="w", pady=(8, 0))
        f.bind("<Configure>", lambda e: [lb.configure(wraplength=max(300, e.width - 30)) for lb in (intro, status)])

        # the mods as cards (picture, name, contents, on / off, actions); first = highest priority
        T = ui_kit.T
        holder = tk.Frame(f, bg=T["canvas"])
        holder.pack(fill="both", expand=True, pady=(8, 0))
        cv = self.list_cv = tk.Canvas(holder, bg=T["canvas"], highlightthickness=0, bd=0)
        sb = ttk.Scrollbar(holder, orient="vertical", command=cv.yview)
        cv.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        cv.pack(side="left", fill="both", expand=True)
        self.cards = tk.Frame(cv, bg=T["canvas"])
        win_id = cv.create_window((0, 0), window=self.cards, anchor="nw")
        self.cards.bind("<Configure>", lambda _e: cv.configure(scrollregion=cv.bbox("all")))
        cv.bind("<Configure>", lambda e: cv.itemconfigure(win_id, width=e.width))

        def wheel(e):
            if self.cards.winfo_height() > cv.winfo_height():
                cv.yview_scroll(int(-e.delta / 120), "units")
        # the wheel scrolls the list only while the pointer is over it (bind_all would take it from the launcher)
        cv.bind("<Enter>", lambda _e: cv.bind_all("<MouseWheel>", wheel))
        cv.bind("<Leave>", lambda _e: cv.unbind_all("<MouseWheel>"))
        self._imgs: dict[str, tk.PhotoImage | None] = {}   # mod folder -> its picture (None: looked, none yet)
        self._pics: dict[str, tk.Canvas] = {}               # mod folder -> the picture canvas on its card
        self._thumbq: queue.Queue = queue.Queue()
        self._thumbs_pending = 0

        self.refresh()

    # ---- data ----
    def _current_cfg(self) -> dict:
        cfg = mods_cfg.config_from_rows(self.cfg, self.rows)
        cfg["enabled"] = bool(self.var_on.get())
        cfg["search_emulator_dirs"] = bool(self.var_emu.get())
        d = self.var_dir.get().strip()
        cfg["mods_dirs"] = [d] if d else []
        return cfg

    def refresh(self) -> None:
        if not self.exe.is_file():
            self.status.set(f"The game is not built yet ({self.exe.name} missing): build it first to see your mods.")
            return
        cfg = self._current_cfg() if self.rows or self.listing else dict(self.cfg)
        cfg["search_emulator_dirs"] = bool(self.var_emu.get())
        d = self.var_dir.get().strip()
        cfg["mods_dirs"] = [d] if d else []
        tmp = self.cfg_path.with_name("mods.preview.json")       # list with the unsaved settings
        try:
            mods_cfg.save(tmp, cfg)
        except OSError as e:
            self.status.set(f"Cannot write {tmp}: {e}")
            return
        self.status.set("Looking for mods...")

        def work():
            try:
                res = mods_cfg.list_mods(self.exe, tmp)
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as e:
                res = e
            self._results.put(res)
        threading.Thread(target=work, daemon=True).start()
        self.win.after(100, self._poll)

    def _poll(self) -> None:
        try:
            res = self._results.get_nowait()
            if isinstance(res, tuple) and res and res[0] == "updates":
                if isinstance(res[1], Exception):
                    self.status.set(f"Update check: {res[1]}")
                else:
                    self.updates = {u["folder"]: u["latest"] for u in res[1].get("mods", [])}
                    self.status.set(f"{len(self.updates)} update(s) available." if self.updates else "All up to date.")
                    self._fill()
                return
            if isinstance(res, tuple) and res and res[0] == "updated":
                name, out = res[1]
                self.status.set(f"{name}: {out.get('message') or out.get('error') or 'done'}")
                self.updates.clear()
                self.refresh()
                return
        except queue.Empty:
            try:
                self.win.after(100, self._poll)
            except tk.TclError:
                pass                                   # window closed meanwhile
            return
        self._listed(res)

    def _listed(self, res) -> None:
        try:
            self.cfg_path.with_name("mods.preview.json").unlink()
        except OSError:
            pass
        if isinstance(res, Exception):
            self.status.set(f"Could not list the mods: {res}")
            return
        self.listing = res
        self.rows = mods_cfg.rows_from_listing(res)
        self._fill()
        warn = [m for m in res.get("messages", []) if m.startswith("WARNING") or m.startswith("conflict")]
        where = ", ".join(res.get("search", [])) or "(no folder)"
        text = f"{len(self.rows)} mod(s) found in: {where}."
        if res.get("conflicts"):
            text += f" {res['conflicts']} file(s) are in more than one mod: the one higher in the list wins."
        if warn:
            text += f" {len(warn)} warning(s) - details in the mod log after the next start. First: {warn[0][:220]}"
        self.status.set(text)

    def _fill(self, select: int | None = None) -> None:
        """One card per mod; select: the card to outline (the one just moved)."""
        T, F = ui_kit.T, ui_kit.F
        for ch in self.cards.winfo_children():
            ch.destroy()
        self._pics.clear()
        if not self.rows:
            tk.Label(self.cards, text=f"No mods yet.  Get some in Browse, or put them into {self.mods_dir}.",
                     font=F(11), bg=T["canvas"], fg=T["inkMuted48"]).pack(pady=40)
            return
        for i, r in enumerate(self.rows):
            r["update"] = self.updates.get(r.get("path", ""), "")
            self._card(i, r, i == select)

    def _card(self, i: int, r: dict, outlined: bool) -> None:
        T, F = ui_kit.T, ui_kit.F
        bg = T["canvas"]
        meta = r.get("meta") or {}
        card = tk.Frame(self.cards, bg=bg, highlightthickness=1, padx=10, pady=10,
                        highlightbackground=T["primary"] if outlined else T["hairline"])
        card.pack(fill="x", pady=(0, 8), padx=(0, 6))
        pic = tk.Canvas(card, width=THUMB_W, height=THUMB_H, bg=T["parchment"], highlightthickness=0, bd=0)
        pic.pack(side="left")
        self._pics[r["path"]] = pic
        self._draw_pic(r)

        right = tk.Frame(card, bg=bg)                 # on / off, then the actions
        right.pack(side="right", anchor="n", padx=(10, 0))
        var = tk.BooleanVar(value=r["enabled"])
        ui_kit.Toggle(right, var, lambda _on, i=i, var=var: self.toggle(i, var), bg=bg).pack(anchor="e")
        icons = tk.Frame(right, bg=bg)
        icons.pack(anchor="e", pady=(10, 0))
        acts = [("up", "Move up (higher priority)", lambda: self.move(i, -1)),
                ("down", "Move down", lambda: self.move(i, 1))]
        if r["cheats"]:
            acts.append(("cheats", f"Cheats ({len(r['cheats'])})", lambda: self.cheats(i)))
        sets = mods_cfg.settings_files(r["path"])
        if sets:
            acts.append(("settings", "Mod settings: " + ", ".join(p.name for p in sets), lambda: self.mod_settings(sets)))
        if r.get("update"):
            acts.append(("update", f"Update to {r['update']}", lambda: self.update(i)))
        acts += [("folder", "Open its folder", lambda: _open(Path(r["path"]))),
                 ("trash", "Uninstall", lambda: self.uninstall(i))]
        for kind, tip, cmd in acts:
            self._icon(icons, kind, f"{tip}  -  {r['name']}", cmd, bg)

        mid = tk.Frame(card, bg=bg)
        mid.pack(side="left", fill="both", expand=True, padx=(14, 0))
        head = tk.Frame(mid, bg=bg)
        head.pack(fill="x")
        tk.Label(head, text=f"#{i + 1}", font=F(9, 700), bg=T["parchment"], fg=T["inkMuted80"],
                 padx=6).pack(side="left", padx=(0, 8))
        tk.Label(head, text=meta.get("name") or r["name"], font=F(13, 600), bg=bg,
                 fg=T["ink"] if r["enabled"] else T["inkMuted48"], anchor="w").pack(side="left")
        by = "  ·  ".join(x for x in (f"v{meta['version']}" if meta.get("version") else "",
                                      f"by {meta['author']}" if meta.get("author") else "",
                                      "" if meta else r["layout"]) if x)
        for text, fg in ((by, T["inkMuted48"]), (mods_cfg.describe(r), T["inkMuted80"])):
            if text and text != "-":
                tk.Label(mid, text=text, font=F(10), bg=bg, fg=fg, anchor="w").pack(fill="x", pady=(3, 0))
        notes = mods_cfg.notes(r)
        if r["marker"]:
            notes = ", ".join(x for x in ("off: a .disabled file is in its folder", notes) if x)
        if notes:
            bad = "!" in notes or "wrong" in notes or r["marker"]
            fg = T["dangerText"] if bad else T["warningText"] if "unknown" in notes else T["successText"]
            tk.Label(mid, text=notes, font=F(10, 600), bg=bg, fg=fg, anchor="w", justify="left",
                     wraplength=520).pack(fill="x", pady=(6, 0))

    def _icon(self, parent, kind: str, tip: str, cmd, bg: str) -> None:
        """A small icon button; its name shows in the status line while the pointer is on it."""
        T = ui_kit.T
        glyph, word = GLYPHS[kind]
        fam = _icon_font()
        lb = tk.Label(parent, text=glyph if fam else word, font=(fam, 13) if fam else ui_kit.F(9, 600), bg=bg,
                      fg=T["dangerText"] if kind == "trash" else T["ink"], padx=7, pady=5, cursor="hand2")
        lb.pack(side="left", padx=(2, 0))
        before = [""]

        def enter(_e):
            lb.configure(bg=T["parchment"])
            before[0] = self.status.get()
            self.status.set(tip)

        def leave(_e):
            lb.configure(bg=bg)
            if self.status.get() == tip:
                self.status.set(before[0])
        lb.bind("<Enter>", enter)
        lb.bind("<Leave>", leave)
        lb.bind("<ButtonRelease-1>", lambda _e: cmd())

    # ---- pictures: one the mod ships (preview.png ...), else for browser-installed mods their page's picture
    def _draw_pic(self, r: dict) -> None:
        cv, path = self._pics.get(r["path"]), r["path"]
        if cv is None or not cv.winfo_exists():
            return
        cv.delete("all")
        img = self._imgs.get(path)
        if img is not None:
            cv.create_image(THUMB_W / 2, THUMB_H / 2, image=img)
            return
        name = (r.get("meta") or {}).get("name") or r["name"]
        letters = "".join(w[0] for w in name.split()[:2] if w[:1].isalnum()).upper() or "?"
        cv.create_text(THUMB_W / 2, THUMB_H / 2, text=letters, font=ui_kit.H(26), fill=ui_kit.T["inkMuted48"])
        if path not in self._imgs:
            self._fetch_pic(r)

    def _fetch_pic(self, r: dict) -> None:
        path, meta = r["path"], r.get("meta") or {}
        self._imgs[path] = None                         # looked for (once per launcher run)
        self._thumbs_pending += 1

        def work():
            png = None
            try:
                png = mods_cfg.preview_image(path)
                if png is None and meta.get("source") and meta.get("mod_id") and self.cli and self.cli.available():
                    png = self._remote_thumb(meta)
            except (mbc.CliError, OSError, ValueError):
                pass
            finally:
                self._thumbq.put((r, png))              # always: the poller counts the answers
        threading.Thread(target=work, daemon=True).start()
        if self._thumbs_pending == 1:
            self.win.after(150, self._poll_thumbs)

    def _remote_thumb(self, meta: dict) -> Path | None:
        """The picture of a browser-installed mod: its page's thumbnail URL (asked once, kept in the cache)."""
        key = f"{meta['source']}:{meta['mod_id']}"
        known = Path(self.cli.cache) / "installed_thumbs.json"
        with _THUMB_LOCK:
            try:
                urls = json.loads(known.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                urls = {}
        url = urls.get(key) if isinstance(urls, dict) else None
        if url is None:
            d = self.cli.call("details", source=meta["source"], id=meta["mod_id"], timeout=60)
            url = d.get("thumb_url") or next(iter(d.get("images") or []), "")
            with _THUMB_LOCK:
                try:
                    urls = json.loads(known.read_text(encoding="utf-8"))
                except (OSError, ValueError):
                    urls = {}
                urls = urls if isinstance(urls, dict) else {}
                urls[key] = url
                known.parent.mkdir(parents=True, exist_ok=True)
                known.write_text(json.dumps(urls, indent=1), encoding="utf-8")
        return self.cli.thumbnail(meta["source"], url, THUMB_W) if url else None

    def _poll_thumbs(self) -> None:
        while True:
            try:
                r, png = self._thumbq.get_nowait()
            except queue.Empty:
                break
            self._thumbs_pending -= 1
            if png is None:
                continue
            try:
                img = tk.PhotoImage(file=str(png))
                k = max(1, int(min(img.width() / THUMB_W, img.height() / THUMB_H)))   # fill the box, then crop
                self._imgs[r["path"]] = img.subsample(k) if k > 1 else img
            except tk.TclError:
                continue
            self._draw_pic(r)
        if self._thumbs_pending > 0:
            try:
                self.win.after(150, self._poll_thumbs)
            except tk.TclError:
                pass

    # ---- actions ----
    def toggle(self, i: int, var: tk.BooleanVar) -> None:
        r = self.rows[i]
        if r["marker"]:
            var.set(False)
            messagebox.showinfo("Mods", f"{r['name']} is switched off by a .disabled file in its folder:\n{r['path']}\n\n"
                                "Delete that file to use the mod.", parent=self.win)
            return
        r["enabled"] = bool(var.get())
        self._fill()

    def move(self, i: int, delta: int) -> None:
        self._fill(mods_cfg.move(self.rows, i, delta))

    def mod_settings(self, files: list[Path]) -> None:
        if len(files) == 1:
            _open_text(files[0])
            return
        menu = tk.Menu(self.win, tearoff=False)
        for p in files:
            menu.add_command(label=f"{p.parent.name}/{p.name}", command=lambda p=p: _open_text(p))
        menu.tk_popup(*self.win.winfo_pointerxy())

    def cheats(self, i: int) -> None:
        r = self.rows[i]
        dlg = tk.Toplevel(self.win)
        dlg.title(f"Cheats - {r['name']}")
        ui_kit.window_icon(dlg, "saves")
        dlg.configure(bg=self.c["card"])
        dlg.transient(self.win)
        fr = ttk.Frame(dlg, style="Card.TFrame", padding=12)
        fr.pack(fill="both", expand=True)
        ttk.Label(fr, text="Cheats to run (Atmosphere format). Cheats that write game code are skipped.",
                  style="Muted.TLabel").pack(anchor="w", pady=(0, 6))
        vars_ = []
        for ch in r["cheats"]:
            v = tk.BooleanVar(value=bool(ch.get("enabled")))
            ttk.Checkbutton(fr, text=ch["name"], variable=v).pack(anchor="w")
            vars_.append((ch, v))

        def ok():
            for ch, v in vars_:
                ch["enabled"] = bool(v.get())
            self._fill(i)
            dlg.destroy()
        ttk.Button(fr, text="OK", command=ok).pack(anchor="e", pady=(8, 0))
        dlg.grab_set()

    def uninstall(self, i: int) -> None:
        """Browser-installed mods: removed by mb_cli.exe.  Others: their folder goes to the Recycle Bin."""
        r = self.rows[i]
        folder = Path(r["path"])
        if r.get("meta") and self.cli is not None and self.cli.available():
            if not messagebox.askyesno("Uninstall", f"Remove \"{r['name']}\"?\n\nOnly its folder is deleted:\n{folder}",
                                       parent=self.win):
                return
            try:
                self.cli.call("uninstall", folder=str(folder))
                self.status.set(f"{r['name']}: removed.")
            except mbc.CliError as e:
                self.status.set(f"{r['name']}: {e}")
            self.refresh()
            return
        if not folder.is_dir() or len(folder.resolve().parts) < 3:     # never a drive or a top folder
            messagebox.showinfo("Mods", f"Remove {r['name']} yourself: {folder}", parent=self.win)
            return
        if not messagebox.askyesno("Uninstall", f"Move \"{r['name']}\" to the Recycle Bin?\n\n{folder}\n\n"
                                   "You can restore it from there.", parent=self.win):
            return
        if _recycle(folder):
            self.status.set(f"{r['name']}: moved to the Recycle Bin.")
            self.refresh()
        else:
            messagebox.showerror("Mods", f"Could not move it to the Recycle Bin:\n{folder}", parent=self.win)

    def check_updates(self) -> None:
        if self.cli is None or not self.cli.available():
            return
        self.status.set("Checking for updates...")

        def work():
            try:
                res = self.cli.call("check-updates", timeout=300)
            except mbc.CliError as e:
                res = e
            self._results.put(("updates", res))
        threading.Thread(target=work, daemon=True).start()
        self.win.after(100, self._poll)

    def update(self, i: int) -> None:
        r = self.rows[i]
        if not r.get("meta") or self.cli is None or not self.cli.available():
            return
        if not self.updates.get(r["path"]):
            self.status.set(f"{r['name']}: no update known - click Check updates first.")
            return
        m = r["meta"]
        self.status.set(f"Updating {r['name']}...")

        def work():
            try:
                proc = self.cli.start_install(source=m.get("source"), mod_id=m.get("mod_id"))
                last = {}
                for msg in mbc.read_lines(proc):
                    last = msg
                res = last
            except OSError as e:
                res = {"type": "error", "error": str(e)}
            self._results.put(("updated", (r["name"], res)))
        threading.Thread(target=work, daemon=True).start()
        self.win.after(100, self._poll)

    def save(self) -> bool:
        try:
            mods_cfg.save(self.cfg_path, self._current_cfg())
        except OSError as e:
            messagebox.showerror("Mods", f"Cannot save {self.cfg_path}:\n{e}", parent=self.win)
            return False
        self.cfg = mods_cfg.load(self.cfg_path)
        self.status.set(f"Saved {self.cfg_path}.")
        return True

    def close(self) -> None:
        if self.rows or self.listing:
            new = self._current_cfg()
            if new != mods_cfg.config_from_rows(self.cfg, mods_cfg.rows_from_listing(self.listing)) or \
                    new.get("enabled") != self.cfg.get("enabled") or \
                    new.get("search_emulator_dirs") != self.cfg.get("search_emulator_dirs") or \
                    new.get("mods_dirs") != (self.cfg.get("mods_dirs") or []):
                a = messagebox.askyesnocancel("Mods", "Save the changes?", parent=self.win)
                if a is None or (a and not self.save()):
                    return
        self.win.destroy()

    def _browse(self) -> None:
        d = filedialog.askdirectory(parent=self.win, title="Mods folder (e.g. yuzu's load folder)")
        if d:
            self.var_dir.set(d)
            self.refresh()

    def _open_dir(self) -> None:
        self.mods_dir.mkdir(exist_ok=True)
        _open(self.mods_dir)

    def _open_log(self) -> None:
        log = self.exe.parent / "mods.log"
        if log.is_file():
            _open(log)
        else:
            messagebox.showinfo("Mods", "No mod log yet: it is written when the game starts with mods.", parent=self.win)


class ModsPanel:
    """The launcher's Mods tab.  Built the first time the tab is shown (nothing runs before), and only when the
    game files work: files_check() -> (ok, text) - the same ExeFS / RomFS checks Play uses."""

    def __init__(self, parent: tk.Frame, root_dir: Path, exe: Path, colors: dict, files_check, exefs=None):
        self.parent, self.root_dir, self.exe, self.c, self.files_check = parent, root_dir, exe, colors, files_check
        self.exefs = exefs                               # callable -> the ExeFS folder (the browser's target build id)
        self.view: ModsWindow | None = None
        self.browse = None
        self.nb: ttk.Notebook | None = None
        self.blocker: tk.Frame | None = None

    def show(self) -> None:
        ok, text = self.files_check()
        if not ok:
            if self.view:                                # game files went away: hide the list again
                for ch in self.parent.winfo_children():
                    ch.destroy()
                self.view = None
            self._block(text)
            return
        if self.blocker:
            self.blocker.destroy()
            self.blocker = None
        if self.view is None:
            import modbrowser_ui                         # the Browse page: only loaded when the Mods tab is used
            self.nb = ttk.Notebook(self.parent)
            self.nb.pack(fill="both", expand=True)
            inst = ttk.Frame(self.nb, style="Card.TFrame")
            brw = ttk.Frame(self.nb, style="Card.TFrame")
            self.nb.add(inst, text="  Installed  ")
            self.nb.add(brw, text="  Browse  ")
            out_dir = Path(self.exe).parent
            exefs = self.exefs() if self.exefs else None
            self.browse = modbrowser_ui.BrowsePanel(brw, self.root_dir, out_dir, self.c, exefs=exefs)
            self.view = ModsWindow(self.parent, self.root_dir, self.exe, self.c, parent=inst, cli=self.browse.cli)
            self.nb.bind("<<NotebookTabChanged>>", self._tab_changed)
        else:
            self.view.refresh()

    def _tab_changed(self, _e=None) -> None:
        if self.nb is None:
            return
        if self.nb.index("current") == 1:
            self.browse.show()                           # nothing runs before the Browse page is opened
        else:
            self.view.refresh()                          # what the browser installed shows up here

    def _block(self, text: str) -> None:
        if self.blocker:
            self.blocker.destroy()
        b = self.blocker = ttk.Frame(self.parent, style="Card.TFrame", padding=24)
        b.pack(fill="both", expand=True)
        ttk.Label(b, text="Mods need working game files", style="Head.TLabel").pack(anchor="w")
        ttk.Label(b, text=text + "\n\nFix the ExeFS / RomFS folders in Overview (Game files), then come back here.",
                  style="Muted.TLabel", wraplength=860, justify="left").pack(anchor="w", pady=(6, 12))
        ttk.Button(b, text="Check again", command=self.show).pack(anchor="w")
