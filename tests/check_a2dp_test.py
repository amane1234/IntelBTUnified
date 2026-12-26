"""scripts/check_a2dp.py on Mach-O files made here."""
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
from check_a2dp import matches, x86_64_slice  # noqa: E402

GATE = bytes.fromhex("4585f67425488d05aabbccdd488b184889dfbe10000000")
FAULT = GATE[:-5] + bytes.fromhex("be11000000")      # "Unable to get firmware image file buffer" on 24H232
LEGACY = bytes.fromhex("85db7425488d05aabbccdd488b184889dfbe10000000")


def macho(text, cpu=0x01000007):
    uuid = struct.pack("<2I16s", 0x1b, 24, bytes(range(16)))
    segment = struct.pack("<2I16s4Q4I", 0x19, 72 + 80, b"__TEXT", 0, 0, 0, 0, 7, 5, 1, 0)
    section = struct.pack("<16s16s2Q8I", b"__text", b"__TEXT", 0, len(text), 4096, 0, 0, 0, 0, 0, 0, 0)
    commands = uuid + segment + section
    return (struct.pack("<8I", 0xfeedfacf, cpu, 0, 2, 2, len(commands), 0, 0) + commands).ljust(4096, b"\0") + text


def fat(*slices):
    data = struct.pack(">2I", 0xcafebabe, len(slices)).ljust(4096, b"\0")
    header = b""
    for cpu, content in slices:
        header += struct.pack(">5I", cpu, 0, len(data), len(content), 12)
        data += content.ljust(-(-len(content) // 4096) * 4096, b"\0")
    return data[:8] + header + data[8 + len(header):]


thin = macho(b"\x90" * 100 + FAULT + b"\x90" * 50 + GATE + b"\x90" * 20)
assert matches(thin)[2] == [4096 + 100 + len(FAULT) + 50]
assert matches(macho(GATE + b"\x90" + GATE))[2] == [4096, 4096 + len(GATE) + 1]
assert matches(macho(FAULT + LEGACY[:-1]))[2] == [] and matches(macho(LEGACY), legacy=True)[2] == [4096]
universal = fat((0x0100000c, macho(GATE * 3, 0x0100000c)), (0x01000007, thin))
assert x86_64_slice(universal) == thin and matches(universal) == matches(thin)
for broken in (b"", thin[:40], thin[:4100], macho(GATE, 0x0100000c), fat((0x0100000c, thin))):
    try:
        matches(broken)
    except ValueError:
        continue
    raise SystemExit("a broken file was accepted")
print("check_a2dp: ok")
