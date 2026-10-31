"""Pack the decode-benchmark test frames into one binary for the `frames` flash partition.

For every bench/frames/<game>/q<Q>/<name>.jpg it stores two versions:
  - plain: the file exactly as the host's encoder produced it
  - rst:   the same frame with a restart marker every 16-px block row, made losslessly by
           `jpegtran -restart 1` (same DCT coefficients, identical pixels; see docs/restart_markers.md)

Layout (little-endian), read by components/decode_bench/frames.cpp:
  header  : magic "BSFR", u16 version, u16 count
  entries : count x 64 bytes = name[32] (NUL-padded), u8 quality, 3 pad, u32 plain_off, u32 plain_len,
            u32 rst_off, u32 rst_len, 12 reserved          (offsets are from the start of the file)
  data    : the JPEGs, each starting on a 4-byte boundary

Usage: python tools/pack_frames.py [--frames bench/frames] [--out bench/frames.bin] [--jpegtran PATH]
"""
import argparse
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

MAGIC, VERSION = b"BSFR", 1
ENTRY = struct.Struct("<32sB3xIIII12x")
DEFAULT_JPEGTRAN = r"D:\Working\C++\Libraries\libjpeg-turbo\build\Release\jpegtran-static.exe"
PARTITION_SIZE = 8 * 1024 * 1024  # must fit the `frames` partition in partitions.csv


def add_restart_markers(jpegtran, src):
    with tempfile.TemporaryDirectory() as tmp:
        out = pathlib.Path(tmp) / "rst.jpg"
        subprocess.run([jpegtran, "-restart", "1", "-outfile", str(out), str(src)], check=True)
        data = out.read_bytes()
    if b"\xff\xdd" not in data:  # DRI marker = restart interval is set
        sys.exit(f"jpegtran produced no restart interval for {src}")
    return data


def main():
    root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--frames", type=pathlib.Path, default=root / "bench" / "frames")
    parser.add_argument("--out", type=pathlib.Path, default=root / "bench" / "frames.bin")
    parser.add_argument("--jpegtran", default=os.environ.get("JPEGTRAN", DEFAULT_JPEGTRAN),
                        help="libjpeg-turbo's jpegtran (default: $JPEGTRAN or the libjpeg-turbo build in LIBS_DIR)")
    args = parser.parse_args()

    files = sorted(args.frames.glob("*/q*/*.jpg"))
    if not files:
        sys.exit(f"no frames found under {args.frames}/<game>/q<Q>/*.jpg")

    table, blobs = [], []
    offset = 8 + ENTRY.size * len(files)
    for f in files:
        name = f.relative_to(args.frames).with_suffix("").as_posix()  # e.g. tekken8/q60/frame_1
        quality = int(f.parent.name[1:])
        plain, rst = f.read_bytes(), add_restart_markers(args.jpegtran, f)
        offsets = []
        for data in (plain, rst):
            offset += -offset % 4
            offsets.append((offset, len(data)))
            blobs.append((offset, data))
            offset += len(data)
        table.append(ENTRY.pack(name.encode()[:31], quality, *offsets[0], *offsets[1]))

    if offset > PARTITION_SIZE:
        sys.exit(f"{offset} bytes doesn't fit the {PARTITION_SIZE}-byte frames partition")

    out = bytearray(offset)
    out[0:8] = MAGIC + struct.pack("<HH", VERSION, len(files))
    out[8:8 + ENTRY.size * len(files)] = b"".join(table)
    for off, data in blobs:
        out[off:off + len(data)] = data
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out)
    print(f"packed {len(files)} frames (plain + restart markers) into {args.out}: {offset / 1024:.0f} KB")


if __name__ == "__main__":
    main()
