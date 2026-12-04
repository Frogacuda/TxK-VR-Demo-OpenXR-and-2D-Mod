"""Generate local-install patches and launcher resources."""

import argparse
from difflib import SequenceMatcher
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from prepare_stereo_capture import DEMO_SHA256, DESKTOP_MANIFEST, VECTOR_SHADER, patch
from project_vector_shader import projection_shader


def executable_edits(source, patched):
    start = None
    for i, (old, new) in enumerate(zip(source, patched)):
        if old != new:
            if start is None:
                start = i
        elif start is not None:
            yield start, i, patched[start:i]
            start = None
    if start is not None:
        yield start, len(source), patched[start:]
    elif len(patched) > len(source):
        yield len(source), len(source), patched[len(source):]


def write_patch(path, source, patched, edits):
    data = bytearray(struct.pack("<I", len(patched)))
    data.extend(hashlib.sha256(source).digest())
    data.extend(hashlib.sha256(patched).digest())
    for start, end, replacement in edits:
        data.extend(struct.pack("<III", start, end - start, len(replacement)))
        data.extend(replacement)
    path.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("demo", type=Path)
    parser.add_argument("bridge", type=Path)
    parser.add_argument("host", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)

    source = (args.demo / "TxK-DK2.exe").read_bytes()
    if hashlib.sha256(source).hexdigest() != DEMO_SHA256:
        raise ValueError("The launcher requires the verified January 2015 demo")
    for desktop in (True, False):
        executable = bytearray(source)
        patch(executable, desktop=desktop, full_game=True, independent_gameplay=True,
              vr_controls=True, vr_audio=not desktop)
        path = output / ("desktop.patch" if desktop else "vr.patch")
        write_patch(path, source, executable, executable_edits(source, executable))

    shader = (args.demo / VECTOR_SHADER).read_bytes()
    projected = projection_shader(shader)
    matcher = SequenceMatcher(None, shader, projected, autojunk=False)
    write_patch(output / "vectors.patch", shader, projected, (
        (a, b, projected[c:d]) for kind, a, b, c, d in matcher.get_opcodes() if kind != "equal"
    ))
    (output / "desktop.manifest").write_text(DESKTOP_MANIFEST, encoding="utf-8")
    resources = {
        "IDR_DESKTOP_PATCH": output / "desktop.patch",
        "IDR_VR_PATCH": output / "vr.patch",
        "IDR_VECTOR_PATCH": output / "vectors.patch",
        "IDR_DESKTOP_MANIFEST": output / "desktop.manifest",
        "IDR_GAME_BRIDGE": args.bridge.resolve(),
        "IDR_OPENXR_HOST": args.host.resolve(),
    }
    with (output / "payload.rc").open("w", encoding="utf-8") as rc:
        rc.write('#include "resource_ids.h"\n')
        for name, path in resources.items():
            rc.write(f'{name} RCDATA "{path.as_posix()}"\n')


if __name__ == "__main__":
    main()
