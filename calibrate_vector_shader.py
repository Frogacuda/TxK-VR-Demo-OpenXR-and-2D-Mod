"""Calibrate the January 2015 TxK demo's vector glow in a staged game copy."""

import argparse
import hashlib
import math
import struct
import tempfile
from pathlib import Path


REFERENCE_EYE = (1150, 1450)
VECTOR_SHADER = Path("Graphics/Shaders/Vectors2_gs.cso")
STOCK_SHA256 = "ea7188c44a1aa1fea0e29546c39f3bf720778fc9a23f46552bfc50001c1b9827"
MASK = (1 << 32) - 1
MD5_CONSTANTS = tuple(int(abs(math.sin(index)) * (1 << 32)) for index in range(1, 65))
MD5_ROTATIONS = ((7, 12, 17, 22), (5, 9, 14, 20), (4, 11, 16, 23), (6, 10, 15, 21))


def dxbc_checksum(container):
    # DXBC uses MD5 compression with different final blocks. See GPUOpen's
    # CalculateDXBCChecksum in common-src-ShaderUtils/DX10/DXBCChecksum.cpp.
    payload = container[20:]
    complete = len(payload) & ~63
    tail = payload[complete:] + b"\x80"
    bit_count = len(payload) * 8
    first = struct.pack("<I", bit_count)
    last = struct.pack("<I", (bit_count >> 2) | 1)
    if len(tail) > 56:
        final_blocks = tail.ljust(64, b"\0") + first.ljust(60, b"\0") + last
    else:
        final_blocks = (first + tail).ljust(60, b"\0") + last
    padded = payload[:complete] + final_blocks
    state = (0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476)
    for offset in range(0, len(padded), 64):
        words = struct.unpack_from("<16I", padded, offset)
        a, b, c, d = state
        for step, constant in enumerate(MD5_CONSTANTS):
            if step < 16:
                mix, word = (b & c) | (~b & d), step
            elif step < 32:
                mix, word = (d & b) | (~d & c), (5 * step + 1) % 16
            elif step < 48:
                mix, word = b ^ c ^ d, (3 * step + 5) % 16
            else:
                mix, word = c ^ (b | ~d), (7 * step) % 16
            value = (a + mix + constant + words[word]) & MASK
            shift = MD5_ROTATIONS[step // 16][step % 4]
            rotated = ((value << shift) | (value >> (32 - shift))) & MASK
            a, b, c, d = d, (b + rotated) & MASK, b, c
        state = tuple((old + new) & MASK for old, new in zip(state, (a, b, c, d)))
    return struct.pack("<4I", *state)


def calibrate_shader(shader, native_eye, supersample):
    if hashlib.sha256(shader).hexdigest() != STOCK_SHA256:
        raise ValueError("Expected the original January 2015 Vectors2_gs shader")
    render_width = native_eye[0] * supersample
    # Both measured halo axes follow render width. Height still sets the
    # raster and resolve dimensions, including for portrait-shaped eye buffers.
    factor = REFERENCE_EYE[0] / render_width
    if factor == 1:
        return shader, factor

    # r0.xy holds the two endpoint radii after the endpoint ordering branch.
    # Scale both there so the strip and end caps use the same calibration.
    multiply = struct.pack("<6If", 0x07000038, 0x00100032, 0,
                           0x00100046, 0, 0x00004001, factor)
    radius_ready = 1388
    output = bytearray(shader[:radius_ready] + multiply + shader[radius_ready:])
    size_change = len(multiply)
    struct.pack_into("<I", output, 24, len(output))
    count = struct.unpack_from("<I", shader, 28)[0]
    for index in range(count):
        table_entry = 32 + index * 4
        offset = struct.unpack_from("<I", shader, table_entry)[0]
        if offset > radius_ready:
            struct.pack_into("<I", output, table_entry, offset + size_change)
        elif shader[offset:offset + 4] == b"SHDR":
            chunk_size, version, token_count = struct.unpack_from("<3I", shader, offset + 4)
            struct.pack_into("<3I", output, offset + 4,
                             chunk_size + size_change, version, token_count + size_change // 4)
    output[4:20] = dxbc_checksum(output)
    return output, factor


def eye_size(value):
    try:
        width, height = map(int, value.lower().split("x"))
    except ValueError as error:
        raise argparse.ArgumentTypeError("use WIDTHxHEIGHT") from error
    if not (512 <= width <= 4096 and 512 <= height <= 4096):
        raise argparse.ArgumentTypeError("eye dimensions must be between 512 and 4096")
    return width, height


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original_demo", type=Path)
    parser.add_argument("staged_demo", type=Path)
    parser.add_argument("--native-eye", type=eye_size, required=True)
    parser.add_argument("--ssaa", type=int, choices=(1, 2), default=1)
    args = parser.parse_args()
    source = (args.original_demo / VECTOR_SHADER).resolve()
    stage = args.staged_demo.resolve()
    target = stage / VECTOR_SHADER
    if (not (stage / "TxK-Stereo-Capture.exe").is_file() or target.resolve() != target
            or (target.exists() and source.samefile(target))):
        parser.error("expected an independent, prepared stereo capture folder")
    render_width, render_height = (axis * args.ssaa for axis in args.native_eye)
    if max(render_width, render_height) > 4096:
        parser.error("render dimensions must fit within 4096 per eye")
    shader, factor = calibrate_shader(source.read_bytes(), args.native_eye, args.ssaa)
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as file:
        pending = Path(file.name)
        try:
            file.write(shader)
            file.close()
            pending.replace(target)
        finally:
            pending.unlink(missing_ok=True)
    print(f"{render_width}x{render_height} render eye, vector glow radius multiplier {factor:.4f}")


if __name__ == "__main__":
    main()
