"""Stage a desktop-only test of the verified 2015 demo in the build folder."""

import argparse
import hashlib
import shutil
import struct
from pathlib import Path


DEMO_SHA256 = "6d5ed0cc9c99f91aba064d587b4648f8c8a7435cff1245492c77d01261beccc0"


def text_offset(binary, address):
    pe = struct.unpack_from("<I", binary, 0x3C)[0]
    section = pe + 24 + struct.unpack_from("<H", binary, pe + 20)[0]
    name, size, rva, raw_size, offset = struct.unpack_from("<8sIIII", binary, section)
    image_base = struct.unpack_from("<I", binary, pe + 52)[0]
    relative = address - image_base - rva
    if name.rstrip(b"\0") != b".text" or not 0 <= relative < min(size, raw_size):
        raise ValueError(f"Address {address:#x} is outside the executable code section")
    return offset + relative


def replace(binary, address, expected, replacement):
    offset = text_offset(binary, address)
    if len(expected) != len(replacement) or binary[offset:offset + len(expected)] != expected:
        raise ValueError(f"Unexpected code at {address:#x}")
    binary[offset:offset + len(expected)] = replacement


def retain_allocator_only(binary):
    # The Neon renderer uses Oculus's allocator even on the desktop path.
    # Return from module initialization after that allocator is installed.
    replace(binary, 0x482D73, bytes.fromhex("e8 b8 3c 00 00"), bytes.fromhex("b0 01 5b c3 90"))
    replace(binary, 0x47E862, bytes.fromhex("e8 a9 33 00 00"), b"\x90" * 5)


def enable_desktop_startup(binary):
    retain_allocator_only(binary)
    # Skip legacy headset creation and leave EAX null for the existing branch.
    replace(binary, 0x47E867, bytes.fromhex("6a 00 e8 52 45 00 00 83 c4 04"), b"\x31\xc0" + b"\x90" * 8)
    # The no-HMD branch can continue into the game's existing desktop window setup.
    replace(binary, 0x47E8F9, bytes.fromhex("75 87"), bytes.fromhex("eb 87"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("demo_folder", type=Path)
    source = parser.parse_args().demo_folder.resolve()
    target = Path(__file__).resolve().parent / "build" / "desktop-game"
    binary = bytearray((source / "TxK-DK2.exe").read_bytes())
    if hashlib.sha256(binary).hexdigest() != DEMO_SHA256:
        raise ValueError("This patch requires the verified January 2015 TxK demo")
    enable_desktop_startup(binary)

    target.mkdir(parents=True, exist_ok=True)
    for directory in ("Assets", "Graphics"):
        shutil.copytree(source / directory, target / directory, dirs_exist_ok=True)
    shutil.copy2(source / "fmod.dll", target / "fmod.dll")
    output = target / "TxK-Desktop-Probe.exe"
    output.write_bytes(binary)
    print(output)


if __name__ == "__main__":
    main()
