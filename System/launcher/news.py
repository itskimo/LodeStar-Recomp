"""What's new: the launcher's news, read from CHANGELOG.md (no tkinter here, so it is tested: tests/test_news.py).

CHANGELOG.md has a section per release, newest first:

    ## 1.0.0 - 2026-12-10
    Optional text and groups ("Speed", "Fixes" ...)
    - a change, which may go on
      over more lines

The Overview shows the section of the version installed; after an update the window opens once by itself with
every section newer than the version last seen (settings "news_seen").
"""
from __future__ import annotations

import re
from pathlib import Path

from updater import vtuple

_HEAD = re.compile(r"^##\s+v?(\d+(?:\.\d+)*)\s*(?:[-–]\s*(.+?))?\s*$")


def sections(text: str) -> list[dict]:
    """[{"version", "date", "body"}] in the file's order (newest first)."""
    out: list[dict] = []
    cur: dict | None = None
    for line in text.splitlines():
        m = _HEAD.match(line)
        if m:
            cur = {"version": m.group(1), "date": (m.group(2) or "").strip(), "body": []}
            out.append(cur)
        elif line.startswith("# ") and cur is None:
            continue
        elif cur is not None:
            cur["body"].append(line.rstrip())
    for s in out:
        while s["body"] and not s["body"][0].strip():
            s["body"].pop(0)
        while s["body"] and not s["body"][-1].strip():
            s["body"].pop()
        s["body"] = "\n".join(s["body"])
    return out


def load(root: Path) -> list[dict]:
    try:
        return sections((Path(root) / "CHANGELOG.md").read_text(encoding="utf-8"))
    except OSError:
        return []


def of_version(secs: list[dict], version: str) -> dict | None:
    for s in secs:
        if vtuple(s["version"]) == vtuple(version):
            return s
    return None


def unseen(secs: list[dict], current: str, last_seen: str | None) -> list[dict]:
    """The sections to show by themselves at start: newer than last_seen, up to the installed version.  Nothing when
    the installed version was seen already, or on a first start (last_seen None: no news before the first run)."""
    if not last_seen or vtuple(current) <= vtuple(last_seen):
        return []
    return [s for s in secs if vtuple(last_seen) < vtuple(s["version"]) <= vtuple(current)]


def items(body: str) -> list[tuple[str, str]]:
    """A section's lines as ("head" | "item" | "text", text): a bullet's following indented lines join it; a line
    alone with no bullet before a list is a group heading ("Speed")."""
    out: list[tuple[str, str]] = []
    for raw in body.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith(("- ", "* ")):
            out.append(("item", line[2:].strip()))
        elif raw[:1] in (" ", "\t") and out and out[-1][0] == "item":
            out[-1] = ("item", out[-1][1] + " " + line)
        else:
            out.append(("text", line))
    # a text line straight before an item is the group's heading
    for i, (kind, t) in enumerate(out):
        if kind == "text" and i + 1 < len(out) and out[i + 1][0] == "item" and len(t) <= 40 and not t.endswith("."):
            out[i] = ("head", t)
    return out


def plain(t: str) -> str:
    """Markdown marks off: `code`, **bold**, [text](link) -> text."""
    t = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", t)
    return t.replace("**", "").replace("`", "")
