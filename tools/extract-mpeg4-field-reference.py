#!/usr/bin/env python3
"""Convert fenced NVIDIA split-field reconstruction captures into woven NV12."""

import argparse
from collections import defaultdict
from pathlib import Path
from struct import unpack_from


EVENTS = {'config.before', 'status.after', 'mpeg4.luma.after', 'mpeg4.chroma.after'}


def records(path):
    jobs = defaultdict(dict)
    with path.open() as trace:
        for line in trace:
            _, _, job, _, kind, *fields = line.split(maxsplit=5)
            if kind not in EVENTS:
                continue
            header, raw = fields[0].split(' data ', 1)
            metadata = dict(item.split('=', 1) for item in header.split())
            if kind == 'config.before' and metadata['method'] != '0x404':
                continue
            chunk = bytes.fromhex(raw)
            if len(chunk) != int(metadata['size']):
                raise ValueError(f'{job}: incomplete {kind}')
            jobs[job].setdefault(kind, {})[int(metadata['offset'])] = chunk
    return jobs.values()


def joined(chunks):
    result = bytearray()
    for offset in sorted(chunks):
        if offset != len(result):
            raise ValueError('noncontiguous plane capture')
        result += chunks[offset]
    return result


def woven(payload, width, height, pitch, gobs, top, bottom):
    plane = bytearray()
    for row in range(height):
        y = row // 2
        base = (bottom if row % 2 else top) + y // (8 * gobs) * pitch * 8 * gobs
        base += (y % (8 * gobs) // 8) * 512
        # The archived vendor DMA-BUFs use the documented XBAR sector order.
        base += (y % 8 // 4) * 128 + (y % 4) * 16
        for x in range(0, width, 16):
            address = base + x // 64 * gobs * 512 + (x % 64 // 32) * 256 + (x % 32 // 16) * 64
            count = min(16, width - x)
            if address + count > len(payload):
                raise ValueError('captured plane does not span the visible surface')
            plane += payload[address:address + count]
    return plane


def frames(trace, width, height):
    for job in records(trace):
        config = job.get('config.before', {}).get(0)
        if config is None or not config[0xa4] or config[0xa8] != 1:
            continue
        status = job['status.after'][0]
        macroblocks, errors = unpack_from('<2I', status)
        if (macroblocks != ((width + 15) // 16) * ((height + 15) // 16) or
                errors or unpack_from('<I', status, 12)[0] or unpack_from('<I', status, 52)[0]):
            raise ValueError('vendor firmware did not complete the picture cleanly')
        luma_pitch, chroma_pitch = unpack_from('<2I', config, 0x68)
        luma_top, luma_bottom, _, chroma_top, chroma_bottom, _ = unpack_from('<6I', config, 0x70)
        gobs = 2 << (config[0x5e] >> 2 & 7)
        yield (
            woven(joined(job['mpeg4.luma.after']), width, height, luma_pitch, gobs,
                  256 * luma_top, 256 * luma_bottom)
            + woven(joined(job['mpeg4.chroma.after']), width, height // 2, chroma_pitch, gobs,
                    256 * chroma_top, 256 * chroma_bottom)
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('pts', type=Path, help='ffprobe packet PTS, one integer per coded picture')
    parser.add_argument('size', help='visible WIDTHxHEIGHT')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    width, height = map(int, args.size.split('x'))
    if width <= 0 or height <= 0 or width % 2 or height % 2:
        parser.error('expected even positive NV12 dimensions')
    pts = [int(value) for value in args.pts.read_text().split()]
    pictures = list(frames(args.trace, width, height))
    if len(pictures) != len(pts) or len(set(pts)) != len(pts) or not pts:
        parser.error('expected a unique PTS for each captured picture')
    with args.output.open('wb') as result:
        for _, picture in sorted(zip(pts, pictures)):
            result.write(picture)


if __name__ == '__main__':
    main()
