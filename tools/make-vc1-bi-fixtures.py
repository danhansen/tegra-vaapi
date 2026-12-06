#!/usr/bin/env python3
"""Build BI pictures from the intra payloads of the FATE VC-1 fixtures."""

import argparse
from pathlib import Path
import re
from struct import pack, unpack_from


FRAME = b'\x00\x00\x01\x0d'
FIELD = b'\x00\x00\x01\x0c'


def unpack_bits(payload, escaped=False):
    if escaped:
        payload = re.sub(rb'\x00\x00\x03(?=[\x00-\x03])', b'\0\0', payload)
    return ''.join(f'{byte:08b}' for byte in payload)


def pack_bits(bits, escape=False):
    bits += '0' * (-len(bits) % 8)
    body = int(bits, 2).to_bytes(len(bits) // 8, 'big')
    if not escape:
        return body
    result = bytearray()
    zeros = 0
    for byte in body:
        if zeros == 2 and byte <= 3:
            result.append(3)
            zeros = 0
        result.append(byte)
        zeros = zeros + 1 if byte == 0 else 0
    return result


def advanced(source):
    units = source.split(FRAME)
    intra = unpack_bits(units[1], escaped=True)
    if intra[:3] != '110':
        raise ValueError('expected SA00040 to start with a progressive I picture')
    # BI shares the I picture payload after the PTYPE code.
    units.insert(3, pack_bits('1110' + intra[3:], escape=True))
    return FRAME.join(units)


def interlaced(source):
    units = source.split(FRAME)
    first_i, _ = units[1].split(FIELD)
    first_b, second_b = units[3].split(FIELD)
    intra = unpack_bits(first_i, escaped=True)
    predicted = unpack_bits(first_b, escaped=True)
    # SA10143 has no TFCNTR or pan scan. After FCM, FPTYPE, TFF,
    # RFF, RND and UVSAMP it uses a two-bit REFDIST for I/P and a
    # three-bit BFRACTION for the original B/B pair.
    if not (intra.startswith('11001') and intra[9:11] != '11' and
            predicted.startswith('11100') and predicted[9:12] != '111'):
        raise ValueError('expected the SA10143 I/P and B/B fixtures')
    intra_payload = intra[11:]
    for pair in (5, 6, 7):
        first = intra_payload if pair & 2 else predicted[12:]
        header = predicted[:2] + f'{pair:03b}' + predicted[5:12]
        second = pack_bits(intra_payload, escape=True) if pair & 1 else second_b
        units[3] = pack_bits(header + first, escape=True) + FIELD + second
        yield pair, FRAME.join(units)


def main_profile(source):
    if source[8:12] != bytes.fromhex('4df10a11'):
        raise ValueError('expected the normalized SMM0005 RCV fixture')
    position = 32 + unpack_from('<I', source, 4)[0]
    count = unpack_from('<I', source)[0] & 0xffffff
    result = bytearray(source[:position])
    bi = None
    replaced = False
    for _ in range(count):
        flags, timestamp = unpack_from('<II', source, position)
        size = flags & 0xffffff
        frame = source[position + 8:position + 8 + size]
        position += 8 + size
        if bi is None:
            intra = unpack_bits(frame)
            if intra[2:4] != '01':
                raise ValueError('expected the initial Main I picture')
            # FRMCNT precedes PTYPE. The Main BI escape is encoded as
            # a B PTYPE followed by a seven-bit BFRACTION of all ones.
            bi = pack_bits(intra[:2] + '00' + '1111111' + intra[4:])
        elif not replaced and (frame[0] & 0x30) == 0:
            frame = bi
            replaced = True
        result += pack('<II', (flags & 0xff000000) | len(frame), timestamp) + frame
    if not replaced or position != len(source):
        raise ValueError('expected a complete RCV stream with a B picture')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fixture_dir', type=Path)
    parser.add_argument('output_dir', type=Path)
    args = parser.parse_args()
    fixtures, output = args.fixture_dir, args.output_dir
    (output / 'advanced-bi.vc1').write_bytes(advanced((fixtures / 'SA00040.vc1').read_bytes()))
    (output / 'main-bi.rcv').write_bytes(main_profile((fixtures / 'SMM0005-clean.rcv').read_bytes()))
    for pair, value in interlaced((fixtures / 'SA10143.vc1').read_bytes()):
        (args.output_dir / f'pair{pair}.vc1').write_bytes(value)


if __name__ == '__main__':
    main()
