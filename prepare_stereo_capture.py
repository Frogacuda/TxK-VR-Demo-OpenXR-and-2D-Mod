"""Stage a local stereo capture copy of the January 2015 TxK demo."""

import argparse
import hashlib
import shutil
import struct
from pathlib import Path

from calibrate_vector_shader import REFERENCE_EYE, VECTOR_SHADER, eye_size
from prepare_desktop_probe import DEMO_SHA256, enable_desktop_startup, replace, retain_allocator_only
from project_vector_shader import projection_shader


HALO_TEXTURE = Path("Assets") / "TheDot64.dds"
DESKTOP_MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="Llamasoft.TxK.Desktop" version="1.0.0.0" />
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"""


DETOURS = (
    (0x482DC0, "55 8b ec 83 ec", "TxkCreateHmd"),
    (0x482250, "55 8b ec 8b 45", "TxkEyeSize"),
    (0x481CC0, "55 8b ec 8b 45", "TxkConfigure"),
    (0x482970, "55 8b ec 81 ec", "TxkEyePoses"),
    (0x482170, "55 8b ec 81 ec", "TxkTrackingState"),
    (0x4822B0, "55 8b ec 83 ec", "TxkBeginFrame"),
    (0x482800, "55 8b ec 83 ec", "TxkSubmit"),
)


def align(value, boundary):
    return (value + boundary - 1) & -boundary


class PeLayout:
    def __init__(self, binary):
        self.binary = binary
        self.pe, = struct.unpack_from("<I", binary, 0x3C)
        self.optional = self.pe + 24
        self.sections, = struct.unpack_from("<H", binary, self.pe + 6)
        optional_size, = struct.unpack_from("<H", binary, self.pe + 20)
        self.table = self.optional + optional_size
        self.base, self.section_align, self.file_align = struct.unpack_from("<III", binary, self.optional + 28)
        self.headers, = struct.unpack_from("<I", binary, self.optional + 60)
        self.next_rva, = struct.unpack_from("<I", binary, self.optional + 56)

    def offset(self, address):
        for i in range(self.sections):
            _, _, rva, size, raw = struct.unpack_from("<8sIIII", self.binary, self.table + 40 * i)
            if 0 <= address - rva < size:
                return raw + address - rva
        raise ValueError(f"File offset unavailable for RVA {address:#x}")

    def append_section(self, name, data, characteristics):
        header = self.table + self.sections * 40
        if header + 40 > self.headers or any(self.binary[header:header + 40]):
            raise ValueError("The PE has no free section header")
        rva = self.next_rva
        raw = align(len(self.binary), self.file_align)
        raw_size = align(len(data), self.file_align)
        self.binary.extend(bytes(raw - len(self.binary)))
        self.binary.extend(data)
        self.binary.extend(bytes(raw_size - len(data)))
        struct.pack_into("<8sIIIIIIHHI", self.binary, header, name, len(data), rva, raw_size, raw,
                         0, 0, 0, 0, characteristics)
        self.sections += 1
        self.next_rva = align(rva + len(data), self.section_align)
        struct.pack_into("<H", self.binary, self.pe + 6, self.sections)
        struct.pack_into("<I", self.binary, self.optional + 56, self.next_rva)
        return rva


def add_bridge_imports(pe, names_to_import):
    directory = pe.optional + 104
    old_rva, _ = struct.unpack_from("<II", pe.binary, directory)
    start = pe.offset(old_rva)
    stop = start
    while any(pe.binary[stop:stop + 20]):
        stop += 20
    descriptors = bytes(pe.binary[start:stop])
    rva = pe.next_rva
    imports = bytearray(descriptors + bytes(40))

    def add(data):
        address = rva + len(imports)
        imports.extend(data)
        return address

    dll = add(b"txk_game_capture.dll\0")
    names = []
    for name in names_to_import:
        if len(imports) % 2:
            imports.append(0)
        names.append(add(b"\0\0" + name.encode("ascii") + b"\0"))
    imports.extend(bytes(-len(imports) % 4))
    entries = struct.pack(f"<{len(names) + 1}I", *names, 0)
    lookup = add(entries)
    iat = add(entries)
    struct.pack_into("<IIIII", imports, len(descriptors), lookup, 0, 0, dll, iat)
    pe.append_section(b".txkimp", imports, 0xC0000040)
    struct.pack_into("<II", pe.binary, directory, rva, len(descriptors) + 40)
    return iat


def add_score_capture_hook(binary, pe, iat, code):
    # Replace only the call into the floating-score draw. The original call
    # receives nine doubles on the stack and the material arguments in registers.
    draw_site = 0x46E990
    hook = pe.base + pe.next_rva + len(code)
    replace(binary, draw_site, bytes.fromhex("e8 bb 40 fd ff"),
            b"\xe9" + struct.pack("<i", hook - draw_site - 5))

    def observer(index):
        # Save registers and flags, then resolve the imported callback relative
        # to the call/pop address so this remains valid after image rebasing.
        code.extend(bytes.fromhex("9c 60 e8 00 00 00 00"))
        here = pe.next_rva + len(code)
        code.extend(bytes.fromhex("58 ff 90") + struct.pack("<i", iat + 4 * index - here))
        code.extend(bytes.fromhex("61 9d"))

    observer(len(DETOURS))
    address = pe.base + pe.next_rva + len(code)
    code.extend(b"\xe8" + struct.pack("<i", 0x442A50 - address - 5))
    observer(len(DETOURS) + 1)
    address = pe.base + pe.next_rva + len(code)
    code.extend(b"\xe9" + struct.pack("<i", draw_site + 5 - address - 5))


def add_controller_hook(binary, pe, iat, index, code, *, install_call=True):
    poll_site = 0x480C55
    hook = pe.base + pe.next_rva + len(code)
    if install_call:
        replace(binary, poll_site, bytes.fromhex("e8 86 ee ff ff"),
                b"\xe8" + struct.pack("<i", hook - poll_site - 5))

    # ECX points to the legacy controller wrapper, which stores XINPUT_STATE at
    # offset 8. Filter the button bits before the original input mapper consumes them.
    code.extend(bytes.fromhex("9c 60 8d 41 08 50 e8 00 00 00 00"))
    here = pe.next_rva + len(code)
    code.extend(bytes.fromhex("58 ff 90") + struct.pack("<i", iat + 4 * index - here))
    code.extend(bytes.fromhex("83 c4 04 61 9d"))
    address = pe.base + pe.next_rva + len(code)
    code.extend(b"\xe9" + struct.pack("<i", 0x47FAE0 - address - 5))

    prompt = b"_?PRESS ~7779BACK_? FOR OPTIONS\0"
    offset = pe.offset(0x512C00 - pe.base)
    if binary[offset:offset + len(prompt)] != prompt:
        raise ValueError("Unexpected title screen options prompt")
    binary[offset:offset + len(prompt)] = b"BACK: OPTIONS  Y: QUIT".ljust(len(prompt), b"\0")


def restore_full_game(binary, pe, code):
    # December checks the zero-based stage for 99 before the normal increment,
    # then caps the result at 99. January added a second, lower demo limit.
    replace(binary, 0x431657, bytes.fromhex("83 bb 70 6f 00 00 11 56 57 7c 04"),
            bytes.fromhex("83 bb 70 6f 00 00 63 56 57 75 04"))
    replace(binary, 0x431863, b"\x11", b"\x63")

    # Keep the January ending, including the lives bonus. Its demo page forced
    # index 3, which selected the sales copy on the next page. Use the game's
    # existing Classic, Pure, or Survival index instead.
    site = 0x4378b5
    hook = pe.base + pe.next_rva + len(code)
    replace(binary, site, bytes.fromhex("c7 43 18 03 00 00 00"),
            b"\xe9" + struct.pack("<i", hook - site - 5) + b"\x90\x90")
    code.extend(bytes.fromhex("51 8b 8b 84 78 00 00 89 4b 18 59"))
    jump = pe.base + pe.next_rva + len(code)
    code.extend(b"\xe9" + struct.pack("<i", site + 7 - jump - 5))

    for address, old, new in (
        (0x512b40, b"~9704++FREE LIMITED DEMO VR ONLY VERSION++", b""),
        (0x513204, b"_0DEMO LEVELS FINISHED", b"_0YOU HAVE BEATEN"),
        (0x51321c, b"_2FULL GAME AVAILABLE SOON", b"_2WELL DONE*"),
    ):
        offset = pe.offset(address - pe.base)
        if binary[offset:offset + len(old) + 1] != old + b"\0":
            raise ValueError(f"Unexpected demo text at {address:#x}")
        binary[offset:offset + len(old)] = new.ljust(len(old), b"\0")


def add_independent_render_hooks(binary, pe, iat, imports, code, controller_hook, gameplay, desktop):
    """Allow additional draws between legacy simulation ticks."""
    def address():
        return pe.base + pe.next_rva + len(code)

    def jump(target):
        code.extend(b"\xe9" + struct.pack("<i", target - address() - 5))

    def branch(opcode, target):
        code.extend(bytes((0x0f, opcode)) + struct.pack("<i", target - address() - 6))

    def begin(site, expected, callback, *, check=True, argument=b""):
        hook = address()
        replace(binary, site, expected,
                b"\xe9" + struct.pack("<i", hook - site - 5) + b"\x90" * (len(expected) - 5))
        # Preserve the native renderer's implicit register arguments and flags.
        code.extend(bytes.fromhex("9c 60 e8 00 00 00 00"))
        here = pe.next_rva + len(code)
        code.extend(b"\x58")
        has_game_argument = callback.startswith("TxkStart")
        if has_game_argument:
            code.extend(bytes.fromhex("ff b0") + struct.pack("<i", 0x59381c - pe.base - here))
        else:
            code.extend(argument)
        index = imports.index(callback)
        code.extend(bytes.fromhex("ff 90") + struct.pack("<i", iat + 4 * index - here))
        if has_game_argument or argument:
            code.extend(bytes((0x83, 0xc4, 4 if has_game_argument else 4 * len(argument))))
        if check:
            code.extend(bytes.fromhex("85 c0"))

    def guarded_call(site, original_target, *, target=None, callback="TxkIsSimulation", pop_bytes=0):
        expected = b"\xe8" + struct.pack("<i", original_target - site - 5)
        begin(site, expected, callback)
        code.extend(bytes.fromhex("74 0c 61 9d"))
        code.extend(b"\xe8" + struct.pack("<i", (target or original_target) - address() - 5))
        jump(site + 5)
        code.extend(bytes.fromhex("61 9d"))
        if pop_bytes:
            code.extend(bytes.fromhex("8d 64 24") + bytes((pop_bytes,)))
        jump(site + 5)

    def guarded_eye_branch(site, test, target, expected, callback="TxkIsSimulation"):
        begin(site, expected, callback)
        # Skip only the state advance. Eye selection for the actual draw is unchanged.
        code.extend(bytes.fromhex("75 07 61 9d"))
        jump(target)
        code.extend(bytes.fromhex("61 9d") + test)
        branch(0x85, target)
        jump(site + len(expected))

    def guarded_store(site, expected, callback="TxkIsSimulation"):
        begin(site, expected, callback)
        code.extend(bytes((0x74, len(expected) + 7, 0x61, 0x9d)) + expected)
        jump(site + len(expected))
        code.extend(bytes.fromhex("61 9d"))
        jump(site + len(expected))

    def first_eye_update(site, expected, update, skip, second_test_offset):
        begin(site, expected, "TxkIsSimulation")
        code.extend(bytes.fromhex("75 07 61 9d"))
        jump(skip)
        code.extend(bytes.fromhex("61 9d") + expected[:second_test_offset - 2])
        branch(0x84, update)
        code.extend(expected[second_test_offset:-2])
        branch(0x85, skip)
        jump(update)

    display = "Desktop" if desktop else ""
    start_callback = f"TxkStartAdaptive{display}GameplayPass" if gameplay else f"TxkStart{display}Pass"
    guarded_call(0x480a81, 0x431e80, callback=start_callback)
    if desktop and gameplay:
        site, target = 0x480a8e, 0x47ec80
        begin(site, b"\xe8" + struct.pack("<i", target - site - 5), "TxkPrepareDesktopDraw", check=False)
        code.extend(bytes.fromhex("61 9d"))
        code.extend(b"\xe8" + struct.pack("<i", target - address() - 5))
        jump(site + 5)
    def background_update(site, target, name):
        expected = b"\xe8" + struct.pack("<i", target - site - 5)
        begin(site, expected, name, check=False, argument=b"\x56")  # ESI is the object.
        code.extend(bytes.fromhex("61 9d"))
        jump(site + 5)

    for site in (0x4362ee, 0x4362f9):
        if gameplay:
            background_update(site, 0x438890, "TxkBackgroundVectors")
        else:
            guarded_call(site, 0x438890)
    guarded_call(0x436ecc, 0x437270)  # title clock, input and transitions
    guarded_call(0x480c55, 0x47fae0, target=controller_hook)
    guarded_eye_branch(0x4339e3, bytes.fromhex("85 c9"), 0x433c06,
                       bytes.fromhex("85 c9 0f 85 1b 02 00 00"))  # camera smoothing
    guarded_eye_branch(0x433cb5, bytes.fromhex("33 d2 39 55 08"), 0x433d15,
                       bytes.fromhex("33 d2 39 55 08 75 59"))  # fade advance
    if not gameplay:
        return

    guarded_call(0x4320d3, 0x431d20, callback="TxkUseStockBackgroundUpdate", pop_bytes=4)
    background_update(0x44f020, 0x451840, "TxkBackgroundOscillators")
    guarded_eye_branch(0x44f05d, bytes.fromhex("f6 41 64 01"), 0x44f0ce,
                       bytes.fromhex("f6 41 64 01 75 6b"), callback="TxkBackgroundReferenceSample")

    # Substitute just the address of the trail endpoint. The native draw still
    # converts and submits the original geometry, with live XYZ in the particle.
    site = 0x44f23d
    expected = bytes.fromhex("8d 44 76 2a dd 04 c7 8d 04 c7")
    begin(site, expected, "TxkBackgroundTrail", check=False, argument=b"\x56\x57")
    code.extend(bytes.fromhex("89 44 24 1c 61 9d dd 00"))  # Return pointer in saved EAX, then FLD [EAX].
    jump(site + len(expected))

    # The procedural layer's random sway is sampled on the same reference
    # boundaries as particle trails. Its continuously integrated motion starts at 438923.
    site = 0x4388a3
    expected = bytes.fromhex("e8 1c c4 07 00")
    begin(site, expected, "TxkBackgroundReferenceSample")
    code.extend(bytes.fromhex("75 07 61 9d"))
    jump(0x438923)
    code.extend(bytes.fromhex("61 9d"))
    code.extend(b"\xe8" + struct.pack("<i", 0x4b4cc4 - address() - 5))
    jump(site + 5)

    guarded_call(0x43446c, 0x414500, pop_bytes=4)  # Generate the player's effect geometry once.
    guarded_call(0x434eba, 0x4052c0)  # Advance HUD events before drawing them.
    guarded_store(0x434252, bytes.fromhex("49 89 8b 88 73 00 00"))  # World effect countdown.
    guarded_store(0x434ecb, bytes.fromhex("66 c7 83 ce 02 00 00 00 00"))  # HUD event flags.
    # The particle update (0044cc30) already unlinks and rebuilds these draw lists.
    guarded_store(0x44cd55, bytes.fromhex("c7 47 14 00 00 00 00"), "TxkEndParticleLists")
    guarded_store(0x44cddb, bytes.fromhex("c7 47 08 00 00 00 00"), "TxkEndParticleLists")

    begin(0x417f18, bytes.fromhex("80 7d 08 00 75 44"), "TxkRetainPlayerDraw", argument=b"\x56")
    code.extend(bytes.fromhex("74 07 61 9d"))
    jump(0x417f62)  # Keep the list until the next simulation tick.
    code.extend(bytes.fromhex("61 9d 80 7d 08 00"))
    branch(0x85, 0x417f62)
    jump(0x417f1e)

    for site, condition, update, skip in (
        (0x4054c4, "3b cb 74 04 3a d3 75 49", 0x4054cc, 0x405515),
        (0x4055cc, "39 5d 08 74 05 38 5d 80 75 71", 0x4055d6, 0x405647),
        (0x405647, "39 5d 08 74 05 38 5d 80 75 30", 0x405651, 0x405681),
        (0x4058a7, "39 5d 08 74 05 38 5d 80 75 19", 0x4058b1, 0x4058ca),
        (0x40595a, "39 5d 08 74 05 38 5d 80 75 06", 0x405964, 0x40596a),
        (0x4059fd, "39 5d 08 74 05 38 5d 80 75 06", 0x405a07, 0x405a0d),
    ):
        first_eye_update(site, bytes.fromhex(condition), update, skip, 4 if site == 0x4054c4 else 5)


def patch(binary, isolate_score=False, *, stock_widths=False, vr_controls=False, vr_audio=False,
          independent_render=False, independent_gameplay=False, full_game=False, desktop=False):
    pe = PeLayout(binary)
    detours = () if desktop else DETOURS
    imports = [name for _, _, name in detours]
    factory = "_TxkCreateGraphicsFactory@8"
    if not desktop:
        imports.append(factory)
    if isolate_score:
        imports.extend(("TxkScoreDrawBegin", "TxkScoreDrawEnd"))
    if vr_controls:
        imports.append("TxkFilterController")
    audio_init = "_TxkInitAudio@16"
    if vr_audio:
        imports.append(audio_init)
    desktop_rect = "_TxkDesktopRect@8"
    desktop_present = "_TxkDesktopPresent@4"
    if desktop:
        imports.extend((desktop_rect, desktop_present))
    independent_render = independent_render or independent_gameplay
    if independent_render:
        imports.extend(("TxkStartDesktopPass" if desktop else "TxkStartPass", "TxkIsSimulation"))
    if independent_gameplay:
        imports.extend(("TxkStartAdaptiveDesktopGameplayPass" if desktop else "TxkStartAdaptiveGameplayPass",
                        "TxkRetainPlayerDraw", "TxkEndParticleLists",
                        "TxkUseStockBackgroundUpdate", "TxkBackgroundReferenceSample",
                        "TxkBackgroundVectors", "TxkBackgroundOscillators", "TxkBackgroundTrail"))
        if desktop:
            imports.append("TxkPrepareDesktopDraw")
    iat = add_bridge_imports(pe, imports) if imports else None
    code = bytearray()
    for i, (address, expected, _) in enumerate(detours):
        stub = pe.next_rva + len(code)
        # call/pop gets a position-independent pointer even when Windows rebases the image.
        code.extend(b"\xe8\0\0\0\0\x58\xff\xa0" + struct.pack("<i", iat + 4 * i - (stub + 5)))
        displacement = pe.base + stub - (address + 5)
        replace(binary, address, bytes.fromhex(expected), b"\xe9" + struct.pack("<i", displacement))
    if not desktop:
        factory_iat = pe.base + iat + 4 * imports.index(factory)
        replace(binary, 0x4784ee, bytes.fromhex("ff 15 78 23 4d 00"),
                b"\xff\x15" + struct.pack("<I", factory_iat))
    if isolate_score:
        add_score_capture_hook(binary, pe, iat, code)
    controller_hook = None
    if vr_controls:
        controller_hook = pe.base + pe.next_rva + len(code)
        add_controller_hook(binary, pe, iat, imports.index("TxkFilterController"), code,
                            install_call=not independent_render)
    if vr_audio:
        # Preserve CALL [absolute address] and its existing PE relocation.
        # The bridge chooses an output before forwarding to the original FMOD init.
        audio_iat = pe.base + iat + 4 * imports.index(audio_init)
        replace(binary, 0x476D0F, bytes.fromhex("ff 15 9c 23 4d 00"),
                b"\xff\x15" + struct.pack("<I", audio_iat))
    if independent_render:
        add_independent_render_hooks(binary, pe, iat, imports, code, controller_hook, independent_gameplay, desktop)
    if full_game:
        restore_full_game(binary, pe, code)
    if desktop:
        site = 0x480c0f
        hook = pe.base + pe.next_rva + len(code)
        replace(binary, site, bytes.fromhex("53 6a 01 50 8b 42 20 ff d0"),
                b"\xe8" + struct.pack("<i", hook - site - 5) + b"\x90" * 4)
        # EAX carries the native swap chain. The bridge takes its single
        # stdcall argument and replaces the original COM Present call.
        code.extend(bytes.fromhex("50 e8 00 00 00 00"))
        here = pe.next_rva + len(code)
        code.extend(bytes.fromhex("58 ff 90") +
                    struct.pack("<i", iat + 4 * imports.index(desktop_present) - here) + b"\xc3")
    if code:
        pe.append_section(b".txkcode", code, 0x60000020)

    if desktop:
        enable_desktop_startup(binary)
        # Use the primary output's pixel dimensions for the native fullscreen path.
        replace(binary, 0x47e88d, bytes.fromhex("ff 15 84 22 4d 00"),
                b"\xff\x15" + struct.pack("<I", pe.base + iat + 4 * imports.index(desktop_rect)))
    else:
        # The shim owns the descriptor, so skip entry points that consume legacy Oculus state.
        retain_allocator_only(binary)
        for address, expected in ((0x4820D0, "55 8b ec"), (0x481C50, "55 8b ec"),
                                  (0x481C30, "55 8b ec"), (0x481C90, "55 8b ec"),
                                  (0x482480, "55 8b ec"), (0x482120, "55 8b ec"),
                                  (0x481BE0, "53 e8 5a")):
            replace(binary, address, bytes.fromhex(expected), b"\x31\xc0\xc3")

    if not stock_widths:
        # Sequence initialization divides its eye width by 1182, then also
        # stores 0.4 times that scale. Both values are used for effect sizing.
        # Replace only the width input to those calculations. The real render
        # dimensions still control allocation, viewports, and projection.
        reference_width = struct.pack("<I", REFERENCE_EYE[0])
        replace(binary, 0x430AA3, bytes.fromhex("74 08 99 2b c2 d1 f8 89 45 f0"),
                b"\xc7\x45\xf0" + reference_width + b"\x90" * 3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("demo_folder", type=Path)
    parser.add_argument("--audit-transition", choices=("control", "stage19", "level100"))
    parser.add_argument("--isolate-score", action="store_true")
    parser.add_argument("--output-folder", type=Path)
    parser.add_argument("--stock-widths", action="store_true",
                        help="keep the original resolution-dependent sizing for comparison")
    parser.add_argument("--projection-vectors", action="store_true",
                        help="expand screen-space vectors using each eye's projection")
    parser.add_argument("--vr-controls", action="store_true",
                        help="use LB to recenter in VR and Y to quit on the title screen")
    parser.add_argument("--vr-audio", action="store_true",
                        help="route FMOD to the OpenXR runtime's headset output")
    parser.add_argument("--independent-render", action="store_true",
                        help="try independent rendering in the title scene")
    parser.add_argument("--independent-gameplay", action="store_true",
                        help="run title and gameplay rendering independently of gameplay ticks")
    parser.add_argument("--halo-texture", type=Path, help="use this DDS for the shared halo mask")
    parser.add_argument("--full-game", action="store_true", help="enable progression and completion across all 100 stages")
    parser.add_argument("--desktop", action="store_true", help="stage a native fullscreen executable")
    # Accept the old staging options for existing callers. Width calibration
    # now happens at the source and needs no render-size-specific shader.
    parser.add_argument("--calibrate-eye", type=eye_size, help=argparse.SUPPRESS)
    parser.add_argument("--ssaa", type=int, choices=(1, 2), help=argparse.SUPPRESS)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    source = args.demo_folder.resolve()
    target = root / "build" / "stereo-game"
    binary = bytearray((source / "TxK-DK2.exe").read_bytes())
    if hashlib.sha256(binary).hexdigest() != DEMO_SHA256:
        raise ValueError("This patch requires the verified January 2015 TxK demo")
    if args.isolate_score and not args.audit_transition:
        parser.error("--isolate-score requires the audit bridge")
    if args.desktop and (args.audit_transition or args.vr_audio):
        parser.error("--desktop uses the native fullscreen path and Windows audio")
    if args.full_game and args.audit_transition:
        parser.error("--full-game and --audit-transition select different progression builds")
    patch(binary, args.isolate_score, stock_widths=args.stock_widths, vr_controls=args.vr_controls,
          vr_audio=args.vr_audio, independent_render=args.independent_render,
          independent_gameplay=args.independent_gameplay, full_game=args.full_game, desktop=args.desktop)
    if args.audit_transition:
        target = root / "build" / f"stage-audit-{args.audit_transition}"
        limits = {"stage19": 18, "level100": 99}
        if args.audit_transition in limits:
            limit = bytes([limits[args.audit_transition]])
            replace(binary, 0x43165D, b"\x11", limit)
            replace(binary, 0x431863, b"\x11", limit)
    if args.output_folder:
        target = args.output_folder.resolve()
    if target == source or source in target.parents:
        parser.error("choose an output folder outside the original demo")
    halo_path = args.halo_texture
    if halo_path is None and (args.independent_render or args.independent_gameplay or args.full_game):
        halo_path = root / "build" / "quest-link-t4k-glow" / HALO_TEXTURE
    halo_data = None
    if halo_path is not None:
        try:
            halo_data = halo_path.read_bytes()
        except OSError as error:
            parser.error(f"could not read the halo texture at {halo_path}: {error.strerror}")
        if not halo_data.startswith(b"DDS "):
            parser.error(f"expected a DDS halo texture at {halo_path}")
    target.mkdir(parents=True, exist_ok=True)
    for directory in ("Assets", "Graphics"):
        shutil.copytree(source / directory, target / directory, dirs_exist_ok=True)
    if halo_data is not None:
        (target / HALO_TEXTURE).write_bytes(halo_data)
    if args.projection_vectors:
        (target / VECTOR_SHADER).write_bytes(projection_shader((source / VECTOR_SHADER).read_bytes()))
    shutil.copy2(source / "fmod.dll", target / "fmod.dll")
    bridge = "txk_stage_audit.dll" if args.audit_transition else "txk_game_capture.dll"
    shutil.copy2(root / "build" / "Release" / bridge, target / "txk_game_capture.dll")
    output = target / ("TxK-Desktop.exe" if args.desktop else "TxK-Stereo-Capture.exe")
    output.write_bytes(binary)
    if args.desktop:
        output.with_suffix(".exe.manifest").write_text(DESKTOP_MANIFEST, encoding="utf-8")
    print(output)


if __name__ == "__main__":
    main()
