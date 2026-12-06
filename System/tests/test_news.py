"""news: CHANGELOG.md sections, what to show after an update, the lines of a section."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "launcher"))
import news  # noqa: E402

LOG = """# Changelog

Intro text.

## 1.0.0 - 2026-12-10

The big one.

Speed
- Faster in the wild
  (130 fps).
- `memcpy` native

## 0.1.5.1 - 2026-12-05

- A fix with a [link](https://example.com).

## 0.1.5 - 2026-12-05

- Older
"""


def test_sections():
    s = news.sections(LOG)
    assert [x["version"] for x in s] == ["1.0.0", "0.1.5.1", "0.1.5"]
    assert s[0]["date"] == "2026-12-10"
    assert s[0]["body"].startswith("The big one.") and s[2]["body"] == "- Older"


def test_unseen():
    s = news.sections(LOG)
    assert news.unseen(s, "1.0.0", None) == []                       # first start: no news
    assert news.unseen(s, "1.0.0", "1.0.0") == []
    assert [x["version"] for x in news.unseen(s, "1.0.0", "0.1.5")] == ["1.0.0", "0.1.5.1"]
    assert [x["version"] for x in news.unseen(s, "0.1.5.1", "0.1.5")] == ["0.1.5.1"]
    assert news.unseen(s, "0.1.5", "1.0.0") == []                    # a rollback: nothing new
    assert news.of_version(s, "v1.0")["version"] == "1.0.0"


def test_items():
    it = news.items(news.sections(LOG)[0]["body"])
    assert it == [("text", "The big one."), ("head", "Speed"), ("item", "Faster in the wild (130 fps)."),
                  ("item", "`memcpy` native")]
    assert news.plain(news.items(news.sections(LOG)[1]["body"])[0][1]) == "A fix with a link."


def test_real_changelog():
    s = news.load(Path(__file__).resolve().parents[2])
    assert s and all(x["version"][0].isdigit() for x in s)
