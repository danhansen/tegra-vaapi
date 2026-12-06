#!/usr/bin/env python3
"""Set Advanced VC-1 entry-point range maps without changing coded pictures."""

import argparse
import re
from pathlib import Path


def unescape_bits(payload):
    payload = re.sub(rb'\x00\x00\x03(?=[\x00-\x03])', b'\0\0', payload)
    return ''.join(f'{byte:08b}' for byte in payload)


def escape_bits(bits):
    bits += '0' * (-len(bits) % 8)
    payload = int(bits, 2).to_bytes(len(bits) // 8, 'big')
    output = bytearray()
    zeros = 0
    for byte in payload:
        if zeros == 2 and byte <= 3:
            output.append(3)
            zeros = 0
        output.append(byte)
        zeros = zeros + 1 if byte == 0 else 0
    return output


def hrd_buckets(sequence):
    if sequence[:2] != '11':
        raise ValueError('fixture must use Advanced Profile')
    offset = 46  # PROFILE through PSF, inclusive.
    display = sequence[offset] == '1'
    offset += 1
    if display:
        offset += 28  # Visible width and height.
        if sequence[offset] == '1':
            offset += 5
            if sequence[offset - 4:offset] == '1111':
                offset += 16
        else:
            offset += 1
        if sequence[offset] == '1':
            offset += 18 if sequence[offset + 1] == '1' else 14
        else:
            offset += 1
        offset += 25 if sequence[offset] == '1' else 1
    return int(sequence[offset + 1:offset + 6], 2) if sequence[offset] == '1' else 0


def signal(source, luma, chroma):
    starts = list(re.finditer(rb'\x00\x00\x01[\x0a-\x1f]', source))
    output = bytearray()
    buckets = None
    entries = 0
    for index, start in enumerate(starts):
        end = starts[index + 1].start() if index + 1 < len(starts) else len(source)
        payload = source[start.end():end]
        if start[0][-1] == 0x0f:
            buckets = hrd_buckets(unescape_bits(payload))
        elif start[0][-1] == 0x0e:
            if buckets is None:
                raise ValueError('expected a sequence header before each entry-point region')
            bits = unescape_bits(payload)
            offset = 13 + 8 * buckets
            offset += 25 if bits[offset] == '1' else 1
            offset += int(bits[6])  # EXTENDED_DMV follows CODED_SIZE when EXTENDED_MV is set.
            if bits[offset:offset + 2] != '00' or len(bits) - offset - 2 > 8:
                raise ValueError('expected two disabled range maps and byte alignment')
            mapping = ''.join('0' if value is None else f'1{value:03b}' for value in (luma, chroma))
            payload = escape_bits(bits[:offset] + mapping + bits[offset + 2:])
            entries += 1
        output.extend(start[0])
        output.extend(payload)
    if not entries or starts[0].start() != 0:
        raise ValueError('expected an Annex B stream with entry points')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    parser.add_argument('--luma', type=int, choices=range(8))
    parser.add_argument('--chroma', type=int, choices=range(8))
    args = parser.parse_args()
    if args.luma is None and args.chroma is None:
        parser.error('specify at least one plane range map')
    args.destination.write_bytes(signal(args.source.read_bytes(), args.luma, args.chroma))


if __name__ == '__main__':
    main()
