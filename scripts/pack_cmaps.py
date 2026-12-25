#!/usr/bin/env python3
"""Pack Adobe's CMap resources into third_party/cmaps/cmaps.bin.

A PDF may name a character encoding of Chinese, Japanese or Korean text, such as 90ms-RKSJ-H,
without defining it, and then its font says only which glyph (CID) of Adobe's collection it
draws. The tables behind those names are 12 MB of PostScript. This packs what is needed to
read text, about 0.3 MB, which scripts/embed_cmaps.py compiles into the extension.

The result is committed. Run this again only for a new release of the source:

  git clone https://github.com/adobe-type-tools/cmap-resources
  python3 scripts/pack_cmaps.py cmap-resources third_party/cmaps/cmaps.bin

The file is a series of collections, each: length of its name, name, u32 length of its data
before compression, u32 length after, zlib data. The data is a list of maps and then the
Unicode character of each glyph, in variable-length integers. src/cjk_cmaps.cpp reads it.
"""

from __future__ import annotations

import re
import struct
import sys
import zlib
from pathlib import Path

COLLECTIONS = ["Adobe-CNS1", "Adobe-GB1", "Adobe-Japan1", "Adobe-Korea1", "Adobe-KR"]
# Parts of a font, not encodings of a language, and encodings no PDF may name.
LEFT_OUT = re.compile(r"^(Adobe-|Identity|Hankaku|Hiragana|Katakana|Roman|WP-Symbol|.*UTF8)")


def varint(number: int) -> bytes:
    out = bytearray()
    while number > 127:
        out.append(number & 127 | 128)
        number >>= 7
    out.append(number)
    return bytes(out)


def signed(number: int) -> bytes:
    return varint(2 * number if number >= 0 else -2 * number - 1)


def read_cmap(folder: Path, name: str) -> dict:
    """{(bytes in the code, code): glyph}"""
    text = (folder / name).read_text("latin-1")
    base = re.search(r"/(\S+)\s+usecmap", text)
    cids = dict(read_cmap(folder, base.group(1))) if base else {}
    for block in re.findall(r"begincidrange(.*?)endcidrange", text, re.S):
        for low, high, cid in re.findall(r"<(\w+)>\s*<(\w+)>\s*(\d+)", block):
            for code in range(int(low, 16), int(high, 16) + 1):
                cids[len(low) // 2, code] = int(cid) + code - int(low, 16)
    for block in re.findall(r"begincidchar(.*?)endcidchar", text, re.S):
        for code, cid in re.findall(r"<(\w+)>\s*(\d+)", block):
            cids[len(code) // 2, int(code, 16)] = int(cid)
    return cids


def pack_ranges(cids: dict) -> bytes:
    """Ranges that stay within one value of all bytes but the last, as a CMap wants them."""
    out = b""
    for size in range(1, 5):
        ranges = []
        for code in sorted(code for bytes_, code in cids if bytes_ == size):
            cid = cids[size, code]
            last = ranges[-1] if ranges else None
            if last and code & 255 and code == last[1] + 1 and cid == last[2] + code - last[0]:
                last[1] = code
            else:
                ranges.append([code, code, cid])
        out += varint(len(ranges))
        before, cid_before = 0, 0
        for low, high, cid in ranges:
            out += varint(low - before) + varint(high - low) + signed(cid - cid_before)
            before, cid_before = high, cid + high - low
    return out


def difference(cids: dict, base: dict) -> dict:
    changed = {code: cid for code, cid in cids.items() if base.get(code) != cid}
    changed.update({code: 0 for code in base if code not in cids})
    return changed


def plainness(character: int) -> tuple:
    """Of the characters that share a glyph, the one meant is seldom the one kept for
    compatibility with an older set."""
    odd = (
        character == 0xA0
        or character == 0xAD
        or 0x2E80 <= character <= 0x2FDF
        or 0xF900 <= character <= 0xFAFF
        or 0xFE30 <= character <= 0xFE4F
        or 0x2F800 <= character <= 0x2FA1F
        or 0xE000 <= character <= 0xF8FF
    )
    return odd, character


def characters_of(cmaps: dict) -> dict:
    """{glyph: character}"""
    found: dict = {}
    # The plain map of each collection first, then those that add glyphs of another width,
    # direction or shape for characters it already has.
    by_character = sorted((n for n in cmaps if n.startswith("Uni")), key=lambda n: (n.count("-") + n.endswith("V"), n))
    by_character.sort(key=lambda n: not re.fullmatch(r"Uni(CNS|GB|JIS|KS|AKR)-UTF32-H", n))
    for name in by_character:
        added: dict = {}
        for (_, character), cid in cmaps[name].items():
            if cid not in found and (cid not in added or plainness(character) < plainness(added[cid])):
                added[cid] = character
        found.update(added)
    # A code means one character, whichever shape an encoding gives it.
    others = [cmaps[name] for name in cmaps if not name.startswith("Uni")]
    for cids in others:
        for code, cid in cids.items():
            if cid not in found:
                for other in others:
                    if other.get(code) in found:
                        found[cid] = found[other[code]]
                        break
    found.pop(0, None)
    return found


def pack_collection(folder: Path) -> bytes:
    cmaps = {}
    for path in sorted(folder.iterdir()):
        # UCS2 and UTF16 are ways to write the characters that the UTF32 map lists, apart from
        # the maps with half-width letters, which exist as UCS2 only.
        if LEFT_OUT.match(path.name) or ("UTF16" in path.name or "UCS2" in path.name) and "HW" not in path.name:
            continue
        cids = read_cmap(folder, path.name)
        if path.name.startswith("Uni"):
            cids = {(4, code): cid for (_, code), cid in cids.items()}
        cmaps[path.name] = cids
    names = sorted(cmaps, key=lambda name: (name.endswith("V"), -len(cmaps[name]), name))
    out = varint(len(names))
    for index, name in enumerate(names):
        packed, base = pack_ranges(cmaps[name]), 0
        for other in range(index):
            if names[other].startswith("Uni") == name.startswith("Uni"):
                smaller = pack_ranges(difference(cmaps[name], cmaps[names[other]]))
                if len(smaller) < len(packed):
                    packed, base = smaller, other + 1
        out += varint(len(name)) + name.encode() + varint(base) + packed
    out += pack_ranges({(4, cid): character for cid, character in characters_of(cmaps).items()})
    return out


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    out = b""
    for collection in COLLECTIONS:
        folder = max(Path(sys.argv[1]).glob(collection + "-*/CMap"))
        data = pack_collection(folder)
        packed = zlib.compress(data, 9)
        out += bytes([len(collection)]) + collection.encode() + struct.pack("<II", len(data), len(packed)) + packed
        print(f"{folder.parent.name}: {len(data)} bytes, {len(packed)} compressed")
    Path(sys.argv[2]).write_bytes(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
