#!/usr/bin/env python3
"""Generate base14_font_data.cpp from third_party/fonts/*.pfb.

Community-extensions ship a single .duckdb_extension binary with no companion
data files, so base-14 substitute fonts must be compiled into the extension
and extracted to a temp directory at runtime for poppler's path-based
GlobalParams::setupBaseFonts / addFontFile APIs.

Poppler's no-fontconfig path (vcpkg default-features: false) looks for the
legacy Ghostscript URW filenames in setupBaseFonts():

  Helvetica*  → n01900{3,4,23,24}l.pfb
  Times*      → n02100{3,4,23,24}l.pfb
  Courier*    → n02200{3,4,23,24}l.pfb
  Symbol      → s050000l.pfb
  ZapfDingbats→ d050000l.pfb

We ship Type 1 fonts made by make_base14_fonts.py under those .pfb names. OpenType
OTFs + addFontFile alone are not enough on community Linux CI (no fontconfig).

Usage:
  python3 scripts/embed_base14_fonts.py third_party/fonts path/to/base14_font_data.cpp
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

# (PDF base-14 name, poppler/setupBaseFonts filename on disk)
BASE14 = [
    ("Helvetica", "n019003l.pfb"),
    ("Helvetica-Bold", "n019004l.pfb"),
    ("Helvetica-Oblique", "n019023l.pfb"),
    ("Helvetica-BoldOblique", "n019024l.pfb"),
    ("Times-Roman", "n021003l.pfb"),
    ("Times-Bold", "n021004l.pfb"),
    ("Times-Italic", "n021023l.pfb"),
    ("Times-BoldItalic", "n021024l.pfb"),
    ("Courier", "n022003l.pfb"),
    ("Courier-Bold", "n022004l.pfb"),
    ("Courier-Oblique", "n022023l.pfb"),
    ("Courier-BoldOblique", "n022024l.pfb"),
    ("Symbol", "s050000l.pfb"),
    ("ZapfDingbats", "d050000l.pfb"),
]


def read_metrics(path: Path) -> dict[str, dict[str, int]]:
    """Adobe's widths: file name -> glyph name -> thousandths of the font size."""
    metrics: dict[str, dict[str, int]] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.startswith("#"):
            filename, glyph, width = line.split(",")
            metrics.setdefault(filename, {})[glyph] = int(width)
    return metrics


def decrypt(data: bytes, key: int) -> bytes:
    out = bytearray()
    for byte in data:
        out.append(byte ^ key >> 8)
        key = (byte + key) * 52845 + 22719 & 0xFFFF
    return bytes(out[4:])


def glyph_widths(pfb: bytes) -> dict[str, int]:
    """The width of each glyph of a Type 1 font, read from its program."""
    secret, pos = b"", 0
    while pfb[pos + 1] != 3:
        length = int.from_bytes(pfb[pos + 2 : pos + 6], "little")
        if pfb[pos + 1] == 2:
            secret += pfb[pos + 6 : pos + 6 + length]
        pos += 6 + length
    program = decrypt(secret, 55665)
    widths = {}
    for found in re.finditer(rb"/([A-Za-z0-9._]+) (\d+) (?:RD|-\|) ", program):
        code = decrypt(program[found.end() : found.end() + min(int(found[2]), 24)], 4330)
        numbers, i = [], 0
        while code[i] >= 32 or code[i] == 12:
            byte = code[i]
            if byte == 12:  # div
                numbers[-2:] = [numbers[-2] / numbers[-1]]
                i += 2
            elif byte < 247:
                numbers.append(byte - 139)
                i += 1
            elif byte < 255:
                high = (byte - 247) * 256 + 108 if byte < 251 else (251 - byte) * 256 - 108
                numbers.append(high + code[i + 1] if byte < 251 else high - code[i + 1])
                i += 2
            else:
                numbers.append(int.from_bytes(code[i + 1 : i + 5], "big", signed=True))
                i += 5
        widths[found[1].decode()] = round(numbers[1])  # hsbw: side bearing, width
    return widths


def differences(font_dir: Path) -> list[str]:
    """Where the fonts do not have a glyph of Adobe's, or not at its width."""
    found = []
    for filename, wanted in read_metrics(font_dir / "adobe_metrics.csv").items():
        widths = glyph_widths((font_dir / filename).read_bytes())
        found += [f"{filename}: no {glyph}" for glyph in wanted if glyph not in widths]
        found += [f"{filename}: {glyph} is {widths[glyph]} wide, not {width}" for glyph, width in wanted.items()
                  if widths.get(glyph, width) != width]
    return found


def c_ident(filename: str) -> str:
    return "kFont_" + filename.replace("-", "_").replace(".", "_")


def emit_array(out, name: str, data: bytes) -> None:
    out.write(f"static const unsigned char {name}[] = {{\n")
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        line = ", ".join(f"0x{b:02x}" for b in chunk)
        if i + 16 < len(data):
            out.write(f"\t{line},\n")
        else:
            out.write(f"\t{line}\n")
    out.write("};\n")
    out.write(f"static const size_t {name}_len = {len(data)};\n\n")


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    font_dir = Path(sys.argv[1])
    out_path = Path(sys.argv[2])
    if not font_dir.is_dir():
        print(f"font dir not found: {font_dir}", file=sys.stderr)
        return 1

    blobs = []
    for base14_name, filename in BASE14:
        path = font_dir / filename
        if not path.is_file():
            print(f"missing font file: {path}", file=sys.stderr)
            return 1
        blobs.append((base14_name, filename, path.read_bytes()))

    wrong = differences(font_dir)
    if wrong:
        print("fonts that differ from Adobe's metrics:", *wrong[:40], f"{len(wrong)} in all", sep="\n  ", file=sys.stderr)
        return 1

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("w", encoding="utf-8") as out:
        out.write("// AUTO-GENERATED by scripts/embed_base14_fonts.py — do not edit.\n")
        out.write("// Source fonts: third_party/fonts/ (Type 1, under the names Poppler looks for).\n\n")
        out.write('#include "base14_fonts.hpp"\n')
        out.write('#include "staged_file.hpp"\n\n')
        out.write('#include "GlobalParams.h"\n\n')
        out.write("#include <cerrno>\n")
        out.write("#include <cstdio>\n")
        out.write("#include <cstdlib>\n")
        out.write("#include <cstring>\n")
        out.write("#include <string>\n\n")
        out.write("#ifdef _WIN32\n")
        out.write("#include <direct.h>\n")
        out.write("#include <io.h>\n")
        out.write("#include <windows.h>\n")
        out.write("#else\n")
        out.write("#include <sys/stat.h>\n")
        out.write("#include <sys/types.h>\n")
        out.write("#include <unistd.h>\n")
        out.write("#include <cstdlib>\n")
        out.write("#endif\n\n")

        for base14_name, filename, data in blobs:
            emit_array(out, c_ident(filename), data)

        out.write("struct Base14FontBlob {\n")
        out.write("\tconst char *base14_name;\n")
        out.write("\tconst char *filename;\n")
        out.write("\tconst unsigned char *data;\n")
        out.write("\tsize_t size;\n")
        out.write("};\n\n")
        out.write("static const Base14FontBlob kBase14Fonts[] = {\n")
        for base14_name, filename, _data in blobs:
            ident = c_ident(filename)
            out.write(f'\t{{"{base14_name}", "{filename}", {ident}, {ident}_len}},\n')
        out.write("};\n")
        out.write(f"static const size_t kBase14FontCount = {len(blobs)};\n\n")

        out.write(r'''
static std::string Base14TempRoot() {
#ifdef _WIN32
const char *candidates[] = {std::getenv("TEMP"), std::getenv("TMP"), "."};
#else
const char *candidates[] = {std::getenv("TMPDIR"), std::getenv("TMP"), "/tmp"};
#endif
for (const char *c : candidates) {
if (c && *c) {
std::string dir(c);
while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
dir.pop_back();
}
return dir;
}
}
return ".";
}

static bool EnsureDir(const std::string &path) {
#ifdef _WIN32
if (_mkdir(path.c_str()) == 0) {
return true;
}
return errno == EEXIST;
#else
if (mkdir(path.c_str(), 0755) == 0) {
return true;
}
return errno == EEXIST;
#endif
}

namespace duckdb {

std::string Base14FontProgram(const std::string &base14_name) {
for (const auto &font : kBase14Fonts) {
if (base14_name == font.base14_name) {
return std::string(reinterpret_cast<const char *>(font.data), font.size);
}
}
return std::string();
}

// Absolute-ize path so setupBaseFonts openFile works even if process cwd moves
// (extension CI / docker often chdir under the build tree).
static std::string AbsPath(const std::string &path) {
#ifdef _WIN32
char buf[MAX_PATH];
DWORD n = GetFullPathNameA(path.c_str(), MAX_PATH, buf, nullptr);
if (n > 0 && n < MAX_PATH) {
return std::string(buf, n);
}
return path;
#else
char *rp = realpath(path.c_str(), nullptr);
if (rp) {
std::string out(rp);
free(rp);
return out;
}
// realpath fails if last component missing — resolve parent + basename.
std::string parent = path;
auto slash = parent.find_last_of('/');
if (slash == std::string::npos) {
return path;
}
std::string base = parent.substr(slash + 1);
parent.resize(slash == 0 ? 1 : slash);
char *pp = realpath(parent.c_str(), nullptr);
if (!pp) {
return path;
}
std::string out = std::string(pp) + "/" + base;
free(pp);
return out;
#endif
}

// Extract the bundled Type 1 base-14 fonts to a process temp dir and register
// them with poppler so display-font resolution works without fontconfig.
//
// Safe under PopplerMutex. Disk extract is once-per-process; *registration*
// must re-run whenever globalParams is recreated. poppler-cpp's
// GlobalParamsIniter destroys globalParams when the last document closes
// (refcount → 0), wiping fontFiles — a permanent "done" flag then skips
// re-register and every later redact/raster fails with "No display font".
void EnsurePdfBase14Fonts() {
// poppler creates globalParams on first document open; without it we cannot
// register fonts yet. Caller retries on the next render.
if (!globalParams) {
return;
}

#ifdef _WIN32
const char sep = '\\';
#else
const char sep = '/';
#endif
// Bump dir suffix when font payload changes so stale bad trees are not reused.
// v6 = re-register after GlobalParamsIniter teardown (not just extract once).
const std::string dir_rel = Base14TempRoot() + sep + "duckdb_pdf_base14_fonts_v7_free";
if (!EnsureDir(dir_rel)) {
// Non-fatal: poppler may still find system fonts; fail-loudly remains last resort.
return;
}
const std::string dir = AbsPath(dir_rel);

static bool extracted = false;
if (!extracted) {
bool all_ok = true;
for (size_t i = 0; i < kBase14FontCount; i++) {
const Base14FontBlob &blob = kBase14Fonts[i];
const std::string path_rel = dir_rel + sep + blob.filename;
if (!pdf_files::ExtractFile(path_rel, blob.data, blob.size)) {
all_ok = false;
std::fprintf(stderr, "pdf: base14 write failed: %s\n", path_rel.c_str());
}
}
if (all_ok) {
extracted = true;
}
}

for (size_t i = 0; i < kBase14FontCount; i++) {
const Base14FontBlob &blob = kBase14Fonts[i];
const std::string path_rel = dir_rel + sep + blob.filename;
const std::string path = AbsPath(path_rel);
// External-font map (findFontFile) — covers callers that do not go through
// the base-14 displayFontTab path. Re-run every time globalParams is live.
globalParams->addFontFile(std::string(blob.base14_name), path);
}
// Critical for vcpkg poppler with fontconfig OFF: walk displayFontTab and
// resolve Helvetica/etc. via the legacy n0*.pfb filenames we just wrote.
// Files must be real binary PFB (FreeType rejects mislabeled PFA on some builds).
// Pass absolute dir — relative fails when openFile is not cwd-relative.
// setupBaseFonts skips names already in fontFiles (addFontFile above).
//
// Nothing here touches the process environment: a FONTCONFIG_* set here would be
// inherited by every child process the host starts (LibreOffice then finds only
// these 14 fonts). With poppler built on fontconfig, setupBaseFonts is a no-op and
// findBase14FontFile asks fontconfig, but GfxFont::locateFont first tries
// findFontFile(name), and its 8-bit fallback findFontFile(substitute name), so
// the exact base-14 names still resolve to the fonts addFontFile registered.
globalParams->setupBaseFonts(dir.c_str());
}

} // namespace duckdb
''')
    print(f"wrote {out_path} ({out_path.stat().st_size} bytes, {len(blobs)} fonts)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
