#!/usr/bin/env python3
"""Enable WMV3 Main range reduction in an unstaggered RCV test sequence."""

import argparse
from pathlib import Path
from struct import pack, unpack_from


def insert_flag(coded, offset, reduced):
    bits = ''.join(f'{byte:08b}' for byte in coded)
    bits = bits[:offset] + str(int(reduced)) + bits[offset:] + '0000000'
    return int(bits, 2).to_bytes(len(coded) + 1, 'big')


def skipped_p(index, reduced):
    # SMM0015 uses 36 macroblock rows, implicit quantization and MULTIRES.
    bits = f'{index % 4:02b}{reduced}1'  # FRMCNT, RANGEREDFRM, PTYPE.
    bits += '01001' + '00' + '1'  # PQINDEX, RESPIC and a 1MV picture.
    bits += '1' + '010' + '0' * 36  # Inverted ROWSKIP plane, all skipped.
    bits += '00' + '00' + '0' + '0'  # MVTAB, CBPTAB, TRANSACFRM and TRANSDCTAB.
    bits += '0' * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big')


def signal(source, mode):
    count_flags, extra = unpack_from('<II', source)
    count = count_flags & 0xffffff
    if count_flags >> 24 != 0xc5 or extra < 4 or not count:
        raise ValueError('expected a timestamped RCV Main Profile stream')
    if source[8] >> 6 != 1 or source[11] & 0x80:
        raise ValueError('expected Main Profile with range reduction disabled')
    if source[10] & 1:
        raise ValueError('fixture generator does not shift resync markers')
    offset = 2 + bool(source[11] & 2)  # FRMCNT and optional INTERPFRM.
    has_b = bool(source[11] & 0x70)
    header_length = 32 + extra
    header = bytearray(source[:header_length])
    header[11] |= 0x80

    if mode == 'skip':
        if source[8:12] != bytes.fromhex('41f38001') or unpack_from('<II', source, 12) != (576, 720):
            raise ValueError('the skip oracle expects the SMM0015 source')
        states = (1, 1, 0, 1, 0, 0, 1, 1)
        header[:3] = len(states).to_bytes(3, 'little')
        length = unpack_from('<I', source, header_length)[0] & 0xffffff
        first = insert_flag(source[header_length + 8:header_length + 8 + length], offset, True)
        frames = [first] + [skipped_p(i, state) for i, state in enumerate(states[1:], 1)]
        for index, coded in enumerate(frames):
            header += pack('<II', len(coded) | (0x80000000 if index == 0 else 0), index) + coded
        return header

    anchor = -1
    position = header_length
    for _ in range(count):
        size_flags, timestamp = unpack_from('<II', source, position)
        size = size_flags & 0xffffff
        start = position + 8
        position = start + size
        coded = source[start:position]
        if size <= 1 or len(coded) != size:
            raise ValueError('expected each input picture to have a complete header')
        header_bits = f'{coded[0]:08b}'
        if not has_b or header_bits[offset] == '1' or header_bits[offset + 1] == '1':
            anchor += 1
        if anchor < 0:
            raise ValueError('expected an anchor before B pictures')
        # A B/BI picture has the range state of its following display-order
        # anchor, which has already appeared in the coded stream.
        reduced = mode == 'active' and anchor % 4 < 2
        coded = insert_flag(coded, offset, reduced)
        header += pack('<II', (size_flags & 0xff000000) | len(coded), timestamp) + coded
    if position != len(source):
        raise ValueError('unexpected bytes after the last RCV frame')
    return header


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    parser.add_argument('--mode', choices=('active', 'inactive', 'skip'), required=True)
    args = parser.parse_args()
    args.destination.write_bytes(signal(args.source.read_bytes(), args.mode))


if __name__ == '__main__':
    main()
