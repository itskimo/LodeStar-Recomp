"""The Build window (Build tab > Quick build > Build): one step at a time, only the steps this PC still needs -
game files, build tools, the build - each with one button.  A step that is done moves on by itself.

It drives the launcher (launcher.LauncherApp): its PC check, Import game files and its chain of build steps, so
the main window's progress bar, log and Stop keep working, and closing this window never stops a build."""
from __future__ import annotations

import time
import tkinter as tk
from pathlib import Path
from tkinter import messagebox

import ui_kit as ui

ICONS = Path(__file__).resolve().parent / "assets" / "icons"


class BuildWindow:
    def __init__(self, app):
        self.app = app
        T, P = ui.T, ui.SPACE
        self.win = win = tk.Toplevel(app.root)
        win.title("Build")
        ui.window_icon(win, "build")
        win.configure(bg=T["canvas"])
        win.transient(app.root)
        win.resizable(False, False)
        win.geometry("520x500")
        win.protocol("WM_DELETE_WINDOW", self.close)
        win.bind("<Escape>", lambda _e: self.close())
        self.pages: list[str] = []
        self.page = ""
        self.tool_vars: dict[str, tk.BooleanVar] = {}
        self._dyn = None                               # the current page's live update
        self._result = None                            # the build: None (not run / running), True, False
        self._started = 0.0
        theme = "dark" if T["page"].lower() < "#808080" else "paper"
        try:
            self.icon = tk.PhotoImage(file=str(ICONS / f"build_{theme}.png")).subsample(2)   # 48 px
        except tk.TclError:
            self.icon = None

        top = tk.Frame(win, bg=T["canvas"])
        top.pack(fill="x", padx=P["lg"], pady=(P["lg"], 0))
        self.btn_back = ui.PillButton(top, "‹  Back", self.back, kind="ghost", size="sm")
        self.dots = tk.Canvas(top, height=28, width=120, bg=T["canvas"], highlightthickness=0)
        self.dots.pack()
        self.body = tk.Frame(win, bg=T["canvas"])
        self.body.pack(fill="both", expand=True, padx=P["xxl"], pady=(P["md"], P["xl"]))

        if app._easy_running and app._easy_kind == "build":
            self._plan_pages()
            self.show("build")                        # a build is running: straight to its progress
        else:
            self.show("checking")
            app._run_pc_check(then=self._checked)
        self._poll()

    # ---- helpers -----------------------------------------------------------------------------------------------
    def alive(self) -> bool:
        try:
            return bool(self.win.winfo_exists())
        except tk.TclError:
            return False

    def close(self) -> None:
        self.app.build_win = None
        self.win.destroy()

    def lift(self) -> None:
        self.win.deiconify()
        self.win.lift()
        self.win.focus_force()

    def _text(self, text="", var=None, size=10, weight=400, muted=True, fg=None, pady=(0, 0)):
        lb = tk.Label(self.body, text=text, textvariable=var, font=ui.F(size, weight), bg=ui.T["canvas"],
                      fg=fg or (ui.T["inkMuted48"] if muted else ui.T["ink"]), justify="center", wraplength=420)
        lb.pack(pady=pady)
        return lb

    def _head(self, title: str, sentence: str) -> None:
        if self.icon:
            tk.Label(self.body, image=self.icon, bg=ui.T["canvas"]).pack(pady=(ui.SPACE["sm"], ui.SPACE["md"]))
        tk.Label(self.body, text=title, font=ui.H(18), bg=ui.T["canvas"], fg=ui.T["ink"]).pack()
        self._text(sentence, size=10, pady=(6, ui.SPACE["lg"]))

    def _button(self, text: str, command, kind: str = "primary"):
        b = ui.PillButton(self.body, text, command, kind=kind, size="lg", width=220)
        b.pack(pady=(ui.SPACE["sm"], ui.SPACE["sm"]))
        return b

    def _link(self, text: str, command) -> None:
        ui.PillButton(self.body, text, command, kind="ghost", size="sm").pack(side="bottom")

    def _draw_dots(self) -> None:
        d, T = self.dots, ui.T
        d.delete("all")
        n = len(self.pages)
        cur = self.pages.index(self.page) if self.page in self.pages else -1
        if n < 2 or cur < 0:
            return
        gap, r = 22, 5
        x0 = (120 - gap * (n - 1)) / 2
        for i in range(n):
            x = x0 + gap * i
            fill = T["primary"] if i <= cur else T["track"]
            d.create_oval(x - r, 14 - r, x + r, 14 + r, fill=fill, outline="")

    # ---- which steps this PC needs -----------------------------------------------------------------------------
    def _checked(self) -> None:
        if not self.alive():
            return
        self._plan_pages()
        rows = self.app.pc_rows or []
        if any(not r["ok"] and not r["fix"] for r in rows):
            self.show("blocked")
        else:
            self.show(self.pages[0])

    def _plan_pages(self) -> None:
        """Only the steps still missing; Build always comes last (it says 'ready to play' when nothing is left)."""
        app = self.app
        self.pages = []
        if not app._files_ok() or app._importing:
            self.pages.append("files")
        if self._missing_tools():
            self.pages.append("tools")
        self.pages.append("build")

    def _missing_tools(self) -> list[dict]:
        return [r for r in (self.app.pc_rows or []) if not r["ok"] and r["fix"]]

    # ---- navigation --------------------------------------------------------------------------------------------
    def show(self, page: str) -> None:
        self.page = page
        self._dyn = None
        for w in self.body.winfo_children():
            w.destroy()
        self._draw_dots()
        getattr(self, "page_" + page)()
        first = page not in self.pages or self.pages.index(page) == 0
        if first or self.app.task is not None:
            self.btn_back.place_forget()
        else:
            self.btn_back.place(x=0, rely=0.5, anchor="w")
        self._update()

    def back(self) -> None:
        if self.page in self.pages and self.pages.index(self.page) > 0 and not self.app.task:
            self.show(self.pages[self.pages.index(self.page) - 1])

    def next(self) -> None:
        if self.page in self.pages and self.pages.index(self.page) < len(self.pages) - 1:
            self.show(self.pages[self.pages.index(self.page) + 1])

    def _poll(self) -> None:
        if not self.alive():
            return
        self._update()
        self.win.after(250, self._poll)

    def _update(self) -> None:
        if self._dyn:
            try:
                self._dyn()
            except tk.TclError:
                pass

    # ---- pages -------------------------------------------------------------------------------------------------
    def page_checking(self) -> None:
        self._head("One moment", "Checking what this PC already has.")
        bar = ui.PillBar(self.body, bg=ui.T["canvas"])
        bar.pack(fill="x", padx=60, pady=(ui.SPACE["md"], 0))
        bar.configure(mode="indeterminate")
        bar.start()

    def page_blocked(self) -> None:
        names = ", ".join(r["name"] for r in self.app.pc_rows or [] if not r["ok"] and not r["fix"])
        self._head("This PC cannot run LodeStar", f"Missing: {names}.")
        self._text("LodeStar needs a processor with AVX2 (Intel Haswell / AMD Ryzen or newer) and a graphics "
                   "driver with Vulkan 1.3.", size=10)
        self._button("Close", self.close, kind="secondary")

    def page_files(self) -> None:
        T = ui.T
        self._head("Add your game files", "Dump the base game (version 1.0.0) from your own Switch with "
                   "nxdumptool: ExeFS and RomFS. Then choose the folder that holds both.")
        btn = self._button("Choose folder…", self.app.on_import_dump)
        status = tk.StringVar()
        lb = self._text(var=status, size=10, weight=600)
        tut = self.app.root_dir / "docs" / "TUTORIAL.md"
        if tut.is_file():
            self._link("How do I dump my game?", lambda: self.app._open(tut))
        moved = []

        def dyn():
            if self.app._importing:
                status.set("Copying... (about 6 GB)")
                lb.configure(fg=T["warningText"])
                btn.configure(state="disabled")
            elif self.app._files_ok():
                status.set("✔  Done")
                lb.configure(fg=T["successText"])
                btn.configure(state="disabled")
                if not moved:                         # done: on to the next step by itself
                    moved.append(1)
                    self.win.after(900, lambda: self.page == "files" and self.next())
            else:
                status.set("")
                btn.configure(state="normal")
        self._dyn = dyn

    def page_tools(self) -> None:
        T = ui.T
        self._head("Install build tools", "Building needs these free tools. Switch one off if you would rather "
                   "install it yourself.")
        missing = self._missing_tools()
        self.tool_vars = {r["fix"]: self.tool_vars.get(r["fix"]) or tk.BooleanVar(value=True) for r in missing}
        box = tk.Frame(self.body, bg=T["canvas"])
        box.pack(fill="x", padx=30, pady=(0, ui.SPACE["md"]))
        for r in missing:
            row = tk.Frame(box, bg=T["canvas"])
            row.pack(fill="x", pady=2)
            tk.Label(row, text=r["name"], font=ui.F(10, 600), bg=T["canvas"], fg=T["ink"]).pack(side="left")
            ui.Toggle(row, self.tool_vars[r["fix"]], bg=T["canvas"]).pack(side="right")
        btn = self._button("Install", self.install)
        bar = ui.PillBar(self.body, bg=T["canvas"], height=8)
        status = tk.StringVar()
        lb = self._text(var=status, size=10)
        detail = tk.StringVar()
        self._text(var=detail, size=9)
        self._link("Skip", self._skip_tools)
        shown = []                                    # [mode] while the bar is on screen

        def dyn():
            a = self.app
            installing = a._easy_running and a._easy_kind == "install"
            if installing:
                status.set(a.easy_note_var.get() + "... (Windows may ask for permission)")
                # the compiler: real progress from its installer's logs; the others report none - a moving bar
                mode = "determinate" if a.vs_progress else "indeterminate"
                if not shown or shown[0] != mode:
                    if not shown:
                        bar.pack(fill="x", padx=40, pady=(ui.SPACE["sm"], ui.SPACE["sm"]), before=lb)
                    else:
                        bar.stop()
                    shown[:] = [mode]
                    bar.configure(mode=mode)
                    if mode == "indeterminate":
                        bar.start()
                if mode == "determinate":
                    bar.configure(value=a._bar_target)
                    detail.set(a.detail_var.get())
                else:
                    detail.set("")
            elif shown:
                bar.stop()
                bar.pack_forget()
                shown.clear()
                detail.set("")
            if not installing:
                status.set("Checking..." if a._pc_checking else "")
            busy = a.task is not None or a._pc_checking
            btn.configure(state="disabled" if busy or not any(v.get() for v in self.tool_vars.values())
                          else "normal")
        self._dyn = dyn

    def install(self) -> None:
        keys = [k for k, v in self.tool_vars.items() if v.get()]
        if keys and not self.app.task:
            self.app._easy_start([f"install:{k}" for k in keys], kind="install",
                                 then=lambda _ok: self.app._run_pc_check(then=self._rechecked))

    def _rechecked(self) -> None:
        if not (self.alive() and self.page == "tools"):
            return
        if self._missing_tools():
            self.show("tools")                        # what is still missing
        else:
            self.next()

    def _skip_tools(self) -> None:
        names = ", ".join(r["name"] for r in self._missing_tools())
        if messagebox.askyesno("Build tools", f"Still missing: {names}.\n\nThe build fails without them, unless "
                               "they are installed somewhere LodeStar does not look. Skip anyway?", parent=self.win):
            self.next()

    def page_build(self) -> None:
        T, app = ui.T, self.app
        running = app._easy_running and app._easy_kind == "build"
        plan = [k for k in app._easy_plan() if not k.startswith("install:")]
        if not running and not plan and self._result is None:
            self._head("Ready to play", "Everything is built.")
            self._button("Play", self.play)
            return
        self._head("Build the game", "Takes about 10-30 minutes, once. You can close this window: the build "
                   "keeps going.")
        btn = self._button("Build", self.start)
        bar = ui.PillBar(self.body, bg=T["canvas"], height=8)
        status = tk.StringVar()
        lb = self._text(var=status, size=10, weight=600, muted=False)
        self._link("Show log", self.show_log)
        shown = []

        def dyn():
            a = self.app
            if a._easy_running and a._easy_kind == "build":
                if not shown:
                    shown.append(1)
                    bar.pack(fill="x", padx=40, pady=(ui.SPACE["sm"], ui.SPACE["sm"]), before=lb)
                bar.configure(value=a._bar_target)
                el = time.time() - (self._started or time.time())
                status.set(a.easy_note_var.get() + (f"   ·   {int(el // 60)}:{int(el % 60):02d}"
                                                     if self._started else ""))
                lb.configure(fg=T["ink"])
                btn.kind = "danger"
                btn.configure(text="Stop", command=a.on_stop, state="normal")
            elif self._result is True:
                btn.kind = "primary"
                bar.configure(value=1000)
                status.set("✔  Done: ready to play")
                lb.configure(fg=T["successText"])
                btn.configure(text="Play", command=self.play, state="normal")
            elif self._result is False:
                btn.kind = "primary"
                status.set("Stopped. Build again continues where it stopped.")
                lb.configure(fg=T["warningText"])
                btn.configure(text="Build again", command=self.start, state="disabled" if a.task else "normal")
            else:
                btn.configure(text="Build", command=self.start, state="disabled" if a.task else "normal")
        self._dyn = dyn

    def start(self) -> None:
        app = self.app
        if app.task:
            return
        plan = [k for k in app._easy_plan() if not k.startswith("install:")]
        self._result = None
        if not plan:
            self._result = True
            self._update()
            return
        self._started = time.time()
        app._easy_start(plan, kind="build", then=self._built)
        self.btn_back.place_forget()
        self._update()

    def _built(self, ok: bool) -> None:
        self._result = ok
        if self.alive():
            self._update()
            if ok:
                self.lift()

    def show_log(self) -> None:
        self.app.seg.select(2)
        self.app.root.lift()

    def play(self) -> None:
        self.close()
        if self.app.exe.is_file() and not self.app.task:
            self.app.on_play()
