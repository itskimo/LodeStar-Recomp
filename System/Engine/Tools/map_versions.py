"""Map main-module addresses of game 1.0.0 to another version of main (1.1.1) - code and data.

    python map_versions.py <exefs 1.0.0> <exefs other> ADDR [ADDR ...]     (runtime addresses, 0x100000 + offset)
    python map_versions.py <exefs 1.0.0> <exefs other> --check            (the 1.1.1 places known from NXAevora's notes)

Code: the instructions at ADDR (and, if that is not unique, around it) are compared with every place in the other
version, with the parts that change when code moves masked out (branch targets, ADRP pages, literal offsets, ...).
Only a unique match counts.
Data (a table, a global variable): the instructions in 1.0.0 that build the address (ADRP + ADD / LDR / STR) are
mapped as code, and the address the same instructions build in the other version is read back; the sites must agree.
Prints one line per address: the mapped address, how it was found, and how sure (sites agreeing / words compared)."""
from __future__ import annotations

import sys
import tempfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "Source"))
from swrecomp.formats.exefs import open_exefs  # noqa: E402

BASE = 0x100000                        # main's load address (recompile.choose_bases)
KNOWN_111 = {                          # 1.0.0 -> 1.1.1, from NXAevora's notes (sw_hooks.c comments)
    0xAD7FAC: 0xADBEAC,                # battle sequences
    0xD1CD00: 0xD21490,                # fades
    0x27F2350: 0x282F150,              # UI list scrolling
    0x2BB57A4: 0x2BF25B4,              # physics step
    0x1B4014C: 0x1B7191C,              # thrown-object flight
}


def load_main(exefs: str) -> tuple[np.ndarray, bytes, int]:
    """(text words, whole image, text size) of main."""
    with tempfile.TemporaryDirectory() as t:
        nso = open_exefs(Path(exefs)).load_nso("main", Path(t) / "main")
        image = bytearray(nso.image_size)
        for seg in nso.segments:                           # read_vaddr reads within one segment
            data = nso.read_vaddr(seg.mem_offset, seg.size)
            if data:
                image[seg.mem_offset:seg.mem_offset + len(data)] = data
        image = bytes(image)
        text = nso.segments[0]
    words = np.frombuffer(image[text.mem_offset:text.mem_offset + text.size], dtype="<u4")
    return words, image, text.mem_offset + text.size


def mask(words: np.ndarray) -> np.ndarray:
    w = words.astype(np.uint32)
    m = np.full_like(w, 0xFFFFFFFF)
    m[((w >> 26) & 0x1F) == 0x05] = 0xFC000000                 # B / BL imm26
    m[(w & 0x9F000000) == 0x90000000] = 0x9F00001F             # ADRP
    m[(w & 0x9F000000) == 0x10000000] = 0x9F00001F             # ADR
    m[(w & 0xFF000010) == 0x54000000] = 0xFF00001F             # B.cond
    m[(w & 0x7E000000) == 0x34000000] = 0xFF00001F             # CBZ / CBNZ
    m[(w & 0x7E000000) == 0x36000000] = 0xFFF8001F             # TBZ / TBNZ
    m[(w & 0x3B000000) == 0x18000000] = 0xFF00001F             # LDR literal
    m[(w & 0xFF800000) == 0x91000000] = 0xFF8003FF             # ADD x, imm12 (the low 12 bits after an ADRP)
    m[(w & 0x3B000000) == 0x39000000] = 0xFFC003FF             # LDR / STR unsigned offset (likewise)
    return w & m


class Mapper:
    def __init__(self, exefs_a: str, exefs_b: str):
        self.a, self.img_a, _ = load_main(exefs_a)
        self.b, self.img_b, _ = load_main(exefs_b)
        self.ma, self.mb = mask(self.a), mask(self.b)
        self._first, self._first_a = {}, {}

    def _find(self, hay: np.ndarray, cache: dict, i: int, n: int) -> list[int]:
        key = self.ma[i:i + n]
        k0 = int(key[0])
        if k0 not in cache:
            cache[k0] = np.nonzero(hay == key[0])[0]
        cand = cache[k0]
        cand = cand[cand + n <= len(hay)]
        return [int(j) for j in cand if np.array_equal(hay[j:j + n], key)]

    def _hits(self, i: int, n: int) -> list[int]:
        """Positions in b where the n masked words of a from index i match - only if those words are unique in a
        too (code that exists twice in a could match the other copy in b)."""
        if i < 0 or i + n > len(self.ma):
            return []
        hits = self._find(self.mb, self._first, i, n)
        if len(hits) == 1 and len(self._find(self.ma, self._first_a, i, n)) != 1:
            return []
        return hits

    def code(self, addr: int) -> tuple[int | None, str]:
        """addr (1.0.0, runtime) -> the same instruction in b, or None.  Tries windows starting at the address,
        then windows that end at it (an address near a function's end), growing until the match is unique."""
        i = (addr - BASE) // 4
        for n in (16, 32, 64, 128, 256):
            for start in (i, i - n + 1, i - n // 2):
                hits = self._hits(start, n)
                if len(hits) == 1:
                    return BASE + (hits[0] + (i - start)) * 4, f"code, {n} words"
        return None, "code: no unique match"

    # ---- data: ADRP + ADD / LDR / STR -----------------------------------------------------------------------------
    @staticmethod
    def _adrp(w: int, pc: int) -> tuple[int, int] | None:
        if (w & 0x9F000000) != 0x90000000:
            return None
        imm = ((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2)
        if imm & (1 << 20):
            imm -= 1 << 21
        return w & 31, (pc & ~0xFFF) + (imm << 12)

    @staticmethod
    def _lo12(w: int, reg: int) -> int | None:
        """The low 12 bits that instruction w adds to register reg (ADD imm, or LDR/STR unsigned offset)."""
        if (w & 0xFF800000) == 0x91000000 and ((w >> 5) & 31) == reg:
            return (w >> 10) & 0xFFF
        if (w & 0x3B000000) == 0x39000000 and ((w >> 5) & 31) == reg:
            size = w >> 30
            if (w >> 26) & 1:                                       # SIMD: size from opc too
                size = 4 if (w >> 23) & 1 and size == 0 else size
            return ((w >> 10) & 0xFFF) << size
        return None

    def _refs(self, words: np.ndarray, target: int) -> list[int]:
        """Indexes of ADRP instructions whose ADRP + following ADD/LDR/STR builds target."""
        page = target & ~0xFFF
        out = []
        idx = np.nonzero((words & 0x9F000000) == 0x90000000)[0]
        for i in idx:
            r = self._adrp(int(words[i]), BASE + int(i) * 4)
            if not r or r[1] != page:
                continue
            for k in range(1, 9):
                if i + k >= len(words):
                    break
                lo = self._lo12(int(words[i + k]), r[0])
                if lo is not None and page + lo == target:
                    out.append(int(i))
                    break
        return out

    def _built_at(self, words: np.ndarray, i: int) -> list[int]:
        r = self._adrp(int(words[i]), BASE + i * 4)
        if not r:
            return []
        out = []
        for k in range(1, 9):
            if i + k < len(words):
                lo = self._lo12(int(words[i + k]), r[0])
                if lo is not None:
                    out.append(r[1] + lo)
        return out

    def data(self, addr: int, max_sites: int = 12) -> tuple[int | None, str]:
        refs = self._refs(self.a, addr)
        if not refs:
            return None, "data: no code builds this address"
        votes: dict[int, int] = {}
        for i in refs[:max_sites]:
            m, _ = self.code(BASE + i * 4)
            if m is None:
                continue
            j = (m - BASE) // 4
            # the same ADD/LDR offset relative to the ADRP as in a: the address it builds there
            a_built = self._built_at(self.a, i)
            b_built = self._built_at(self.b, j)
            if a_built and b_built and len(a_built) == len(b_built):
                k = a_built.index(addr)
                votes[b_built[k]] = votes.get(b_built[k], 0) + 1
        if not votes:
            return None, f"data: {len(refs)} site(s), none mapped"
        best = max(votes, key=votes.get)
        agree, total = votes[best], sum(votes.values())
        if agree < total:
            return None, f"data: sites disagree {votes}"
        return best, f"data, {agree} site(s) agree"

    def map(self, addr: int) -> tuple[int | None, str]:
        text_end = BASE + len(self.a) * 4
        return self.code(addr) if addr < text_end else self.data(addr)


def main() -> int:
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    m = Mapper(sys.argv[1], sys.argv[2])
    if sys.argv[3] == "--check":
        bad = 0
        for a, want in KNOWN_111.items():
            got, how = m.map(a)
            ok = got == want
            bad += not ok
            print(f"{'OK ' if ok else 'BAD'} 0x{a:x} -> {f'0x{got:x}' if got else '-'} (known 0x{want:x}; {how})")
        return 1 if bad else 0
    for arg in sys.argv[3:]:
        a = int(arg, 16)
        got, how = m.map(a)
        print(f"0x{a:x} -> {f'0x{got:x}' if got else '-'}   ({how})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
