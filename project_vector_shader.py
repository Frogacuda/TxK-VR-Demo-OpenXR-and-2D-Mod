"""Expand the stock TxK screen-space vector shader in eye tangent space."""

import hashlib
import math
import struct

from calibrate_vector_shader import STOCK_SHA256, dxbc_checksum


# Default DK2 eye tangents from the captured Oculus runtime descriptor.
DK2_HALF_SPAN = (1.075, 1.33)
STOCK_HORIZONTAL_SCALE = 0.5625


def reference_radius():
    """Preserve the stock DK2 mean perpendicular radius over line directions."""
    x, y = DK2_HALF_SPAN
    total = 0.0
    count = 1024
    for index in range(count):
        angle = (index + 0.5) * math.pi / (2 * count)
        cos, sin = math.cos(angle), math.sin(angle)
        projected_length = math.hypot(cos / x, sin / y)
        total += (y / x * cos**2 + STOCK_HORIZONTAL_SCALE * x / y * sin**2) / projected_length
    return total / count


def temp_dest(register, components):
    mask = sum(1 << "xyzw".index(component) for component in components)
    return (0x00100002 | mask << 4, register)


def temp_source(register, swizzle):
    if len(swizzle) == 1:
        return (0x0010000A | "xyzw".index(swizzle) << 4, register)
    selectors = sum("xyzw".index(component) << (2 * index) for index, component in enumerate(swizzle))
    return (0x00100006 | selectors << 4, register)


def scalar(value):
    return (0x00004001, int.from_bytes(struct.pack("<f", value), "little"))


def instruction(opcode, *operands):
    tokens = [token for operand in operands for token in operand]
    tokens.insert(0, opcode | (len(tokens) + 1) << 24)
    return struct.pack(f"<{len(tokens)}I", *tokens)


def projection_shader(stock):
    if hashlib.sha256(stock).hexdigest() != STOCK_SHA256:
        raise ValueError("Expected the original January 2015 Vectors2_gs shader")

    dst, src = temp_dest, temp_source
    mov, mul, div, dp2, rsq = 54, 56, 14, 15, 68
    # The projection diagonal maps tangent units to NDC. The two endpoint
    # positions and their direction in r6 stay in NDC for clipping and the
    # triangle-strip center. r10.zw holds the tangent basis for both caps.
    normal = b"".join((
        instruction(mul, dst(10, "x"), (0x0020800A, 0, 4), scalar(reference_radius())),
        instruction(mul, dst(10, "y"), (0x0020801A, 0, 5), scalar(reference_radius())),
        instruction(div, dst(9, "xy"), src(6, "xyxx"), src(10, "xyxx")),
        instruction(dp2, dst(0, "w"), src(9, "xyxx"), src(9, "xyxx")),
        instruction(rsq, dst(0, "w"), src(0, "w")),
        instruction(mul, dst(9, "xy"), src(9, "xyxx"), src(0, "w")),
        instruction(mul, dst(10, "zw"), src(9, "xxxy"), src(10, "xxxy")),
        instruction(mul, dst(7, "xy"), src(9, "yxyy"), src(10, "xyxx")),
        instruction(mul, dst(7, "y"), src(7, "y"), scalar(-1)),
    ))
    negative_normal = bytearray(stock[6576:6616])
    struct.pack_into("<f", negative_normal, 32, -1.0)
    positive_normal = bytearray(stock[6768:6808])
    struct.pack_into("<2f", positive_normal, 32, 1.0, 1.0)
    tangent = instruction(mov, dst(0, "zw"), src(10, "zzzw"))

    shader_offset = 616
    shader_end = 9304
    code = (stock[shader_offset:6472] + normal + stock[6572:6576] + negative_normal +
            stock[6616:6768] + positive_normal + stock[6808:8356] + tangent +
            stock[8432:shader_end])
    output = bytearray(stock[:shader_offset] + code + stock[shader_end:])
    change = len(code) - (shader_end - shader_offset)
    struct.pack_into("<I", output, 24, len(output))
    for index in range(struct.unpack_from("<I", stock, 28)[0]):
        pos = 32 + 4 * index
        offset = struct.unpack_from("<I", stock, pos)[0]
        if offset >= shader_end:
            struct.pack_into("<I", output, pos, offset + change)
    struct.pack_into("<I", output, shader_offset + 4, len(code) - 8)
    token_count = struct.unpack_from("<I", stock, shader_offset + 12)[0]
    struct.pack_into("<I", output, shader_offset + 12, token_count + change // 4)
    output[4:20] = dxbc_checksum(output)
    return output
