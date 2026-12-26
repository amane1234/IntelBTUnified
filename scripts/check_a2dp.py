#!/usr/bin/env python3
"""Checks where the -btlfxa2dpcheck pattern of src/IntelBTUnified.cpp matches in a bluetoothd, to add its macOS build to
kA2DPVerifiedBuilds. Reads the file only.

    python3 scripts/check_a2dp.py                    # /usr/sbin/bluetoothd of this Mac
    python3 scripts/check_a2dp.py <file> [--legacy]  # another one; --legacy: the pattern of macOS 12/13

One match, inside one page, is what the patch needs. Look at the code there too before trusting the build: it has to be the
branch that logs "Failed to read BT clock".

After scripts/check_advsets.py of amane1234/BlueToolFixup-FixA2DP-BLE."""
import argparse
from pathlib import Path
import re
import struct
import sys
import uuid

PAGE = 4096
X86_64 = 0x01000007


def take(fmt, data, offset):
    if offset < 0 or offset + struct.calcsize(fmt) > len(data):
        raise ValueError("truncated file")
    return struct.unpack_from(fmt, data, offset)


def x86_64_slice(data):
    """The x86_64 part of a universal file, or the file itself"""
    magic, count = take(">2I", data, 0)
    if magic != 0xcafebabe:
        return data
    for i in range(count):
        cpu, _, offset, size, _ = take(">5I", data, 8 + i * 20)
        if cpu == X86_64:
            if offset + size > len(data):
                raise ValueError("truncated file")
            return data[offset:offset + size]
    raise ValueError("no x86_64 code in the file")


def text_section(data):
    """UUID, offset and size of __TEXT,__text"""
    magic, cpu, _, _, count, _, _, _ = take("<8I", data, 0)
    if (magic, cpu) != (0xfeedfacf, X86_64):
        raise ValueError("not an x86_64 Mach-O file")
    pos, identity, text = 32, None, None
    for _ in range(count):
        cmd, length = take("<2I", data, pos)
        if length < 8:
            raise ValueError("invalid load command")
        if cmd == 0x1b:
            identity = uuid.UUID(bytes=take("<16s", data, pos + 8)[0])
        elif cmd == 0x19:
            sections, = take("<I", data, pos + 64)
            for i in range(sections):
                name, segment, _, size, offset = take("<16s16s2QI", data, pos + 72 + i * 80)
                if name.rstrip(b"\0") == b"__text" and segment.rstrip(b"\0") == b"__TEXT":
                    text = offset, size
        pos += length
    if text is None or sum(text) > len(data):
        raise ValueError("no __text section")
    return identity, *text


def c_array(source, name):
    array = re.search(re.escape(name) + r"\[\]\s*=\s*\{([^}]*)\}", source)
    if not array:
        raise ValueError(f"{name} not found in the source")
    return bytes(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}\b", re.sub(r"//.*", "", array[1])))


def matches(data, legacy=False):
    source = (Path(__file__).resolve().parent.parent / "src" / "IntelBTUnified.cpp").read_text()
    suffix = "12_0" if legacy else "14_0"
    pattern = c_array(source, "kFastConnectA2DPGateOriginal" + suffix)
    mask = c_array(source, "kFastConnectA2DPGateMask" + suffix)
    if len(pattern) != len(mask) or set(mask) - {0, 0xff}:
        raise ValueError("pattern and mask do not fit")
    data = x86_64_slice(data)
    identity, start, size = text_section(data)
    regex = re.compile(b"(?=" + b"".join(re.escape(bytes([p])) if m else b"." for p, m in zip(pattern, mask)) + b")", re.S)
    return identity, len(pattern), [m.start() for m in regex.finditer(data, start, start + size)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("binary", type=Path, nargs="?", default=Path("/usr/sbin/bluetoothd"))
    parser.add_argument("--legacy", action="store_true")
    args = parser.parse_args()
    identity, length, found = matches(args.binary.read_bytes(), args.legacy)
    print(f"UUID {identity}, {len(found)} match(es)")
    good = len(found) == 1
    for offset in found:
        inside = offset // PAGE == (offset + length - 1) // PAGE
        good &= inside
        print(f"  0x{offset:x}" + ("" if inside else "  crosses two pages: the kext would not see it"))
    print("The pattern fits this bluetoothd" if good else "The pattern does NOT fit this bluetoothd")
    return 0 if good else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f"error: {error}")
