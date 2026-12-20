"""Pack three Win32 character type masks per UTF-16 code unit using the UCD."""
from pathlib import Path
import sys
import unicodedata as ucd

# Values defined by the public GetStringTypeW character type tables.
direction = dict(L=1, R=2, AL=2, EN=3, ES=4, ET=5, AN=6, CS=7, B=8, S=9, WS=10, ON=11)


def classify(code):
    if 0xd800 <= code < 0xe000:
        return 0, 0, 0x800 if code < 0xdc00 else 0x1000
    ch = chr(code)
    kind = ucd.category(ch)
    if kind == "Cn":
        return 0, 0, 0
    alpha = kind.startswith("L") or kind == "Nl"
    first = 0x100 if alpha else 0
    if ch.isupper():
        first |= 1
    if ch.islower():
        first |= 2
    if kind == "Nd":
        first |= 4
    if kind.startswith("Z") or ch in "\t\n\v\f\r\x85":
        first |= 8
    if kind[0] in "PS":
        first |= 16
    if kind in {"Cc", "Cf"}:
        first |= 32
    if ch == "\t" or kind == "Zs":
        first |= 64
    if ch in "0123456789ABCDEFabcdef０１２３４５６７８９ＡＢＣＤＥＦａｂｃｄｅｆ":
        first |= 128
    second = direction.get(ucd.bidirectional(ch), 0)
    third = 0x8000 if alpha else 0
    if kind == "Mn":
        third |= 1
        if ucd.combining(ch):
            third |= 2
    if kind.startswith("M") and "VOWEL" in ucd.name(ch, ""):
        third |= 4
    if kind.startswith("S"):
        third |= 8
    if 0x30a0 <= code <= 0x30ff or 0xff66 <= code <= 0xff9f or 0x31f0 <= code <= 0x31ff:
        third |= 0x10
    if 0x3040 <= code <= 0x309f:
        third |= 0x20
    width = ucd.east_asian_width(ch)
    if width in {"Na", "H"}:
        third |= 0x40
    if width in {"W", "F"}:
        third |= 0x80
    if 0x3400 <= code < 0x4dc0 or 0x4e00 <= code < 0xa000 or 0xf900 <= code < 0xfb00:
        third |= 0x100
    if ch == "\u0640":
        third |= 0x200
    if ch in "-'=\u00aa\u00ba\u0640\u2010\u2011\u2019":
        third |= 0x400
    return first or 0x200, second, third


def generate(path):
    kinds, pages, indices = {}, {}, []
    for high in range(256):
        page = []
        for low in range(256):
            value = classify((high << 8) | low)
            page.append(kinds.setdefault(value, len(kinds)))
        indices.append(pages.setdefault(tuple(page), len(pages)))
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="ascii") as output:
        print(f"// Unicode {ucd.unidata_version} via Python unicodedata", file=output)
        print("constexpr std::uint16_t character_types[][3] = {", file=output)
        for k in kinds:
            print("    {" + ",".join(map(str, k)) + "},", file=output)
        print("};", file=output)
        bits = 8 if len(kinds) <= 256 else 16
        print(f"constexpr std::uint{bits}_t type_pages[][256] = {{", file=output)
        for p in pages:
            print("    {" + ",".join(map(str, p)) + "},", file=output)
        print("};", file=output)
        print("constexpr std::uint8_t type_index[256] = {" + ",".join(map(str, indices)) + "};", file=output)
    print(f"Unicode {ucd.unidata_version}, {len(kinds)} type combinations in {len(pages)} pages")


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
