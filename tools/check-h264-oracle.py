"""Compare the 1280x720 H.264 acceptance fixture against planar frame digests."""

from hashlib import md5
from pathlib import Path
import sys


def frame_hashes(path):
    return [line.rsplit(",", 1)[1].strip() for line in path.read_text().splitlines()
            if line and not line.startswith("#")]


def main():
    nv12, software, vendor = map(Path, sys.argv[1:])
    expected = frame_hashes(software)
    if len(expected) != 12 or expected != frame_hashes(vendor):
        raise SystemExit("Pinned software and vendor records do not agree on 12 frames")
    luma = 1280 * 720
    frame_size = luma * 3 // 2
    with nv12.open("rb") as stream:
        for index, checksum in enumerate(expected, 1):
            frame = stream.read(frame_size)
            if len(frame) != frame_size:
                raise SystemExit(f"{nv12}: incomplete frame {index}")
            chroma = frame[luma:]
            if md5(frame[:luma] + chroma[::2] + chroma[1::2]).hexdigest() != checksum:
                raise SystemExit(f"{nv12}: frame {index} differs from both pinned decoders")
        if stream.read(1):
            raise SystemExit(f"{nv12}: unexpected trailing data")
    print(f"{nv12}: all 12 frames match pinned software and vendor reference")


if __name__ == "__main__":
    main()
