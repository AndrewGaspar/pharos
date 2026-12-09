#!/usr/bin/env python3
"""Rebuild the qualified private GI writer from an original Origins shader dump."""
import argparse
from hashlib import sha256
from pathlib import Path
import struct

ORIGINAL = '85f225fa4e23ded66538e423caeeeb84e68cfe042661c53937074413fd7017b1'
QUALIFIED = 'a43c6a376bef532cf20dfefab1116e0c5141df1adf49326707766a4136b00b0f'
# DXBC's nonstandard MD5 digest of the one qualified transform, checked again by full SHA-256.
CHECKSUM = bytes.fromhex('870b462510064adc1e250bd82d76d64f')

def pack(words):
    return struct.pack(f'<{len(words)}I', *words)

def rebuild(source):
    if sha256(source).hexdigest() != ORIGINAL:
        raise ValueError('Unrecognized native GPU writer')
    nchunks, = struct.unpack_from('<I', source, 28)
    chunks = {}
    for off in struct.unpack_from(f'<{nchunks}I', source, 32):
        key, length = struct.unpack_from('<4sI', source, off)
        chunks[key] = source[off+8:off+8+length]

    shader = chunks[b'SHEX']
    words = struct.unpack(f'<{len(shader)//4}I', shader)
    pos, ops = 2, []
    while pos < len(words):
        size = (words[pos] >> 24) & 127
        if size == 0 or pos+size > len(words):
            raise ValueError('Invalid native instruction length')
        ops.append(list(words[pos:pos+size]))
        pos += size

    def locate(instruction):
        found = [i for i, op in enumerate(ops) if op == instruction]
        if len(found) != 1:
            raise ValueError('Native instruction is absent or ambiguous')
        return found[0]

    # instrument only a fifth private output and a new private scalar register
    ops[locate([0x02000068, 13])][1] = 14
    ops[locate([0x0400289c, 0x11e000, 3, 0x5555])].extend(
        [0x0400289c, 0x11e000, 4, 0x4444])  # dcl_uav_typed_texture3d (uint) u4
    ops[locate([0x0400009b, 4, 4, 4])].extend(
        [0x05000036, 0x100012, 13, 0x4001, 0])  # mov r13.x, 0
    i = locate([0x0700004f, 0x100042, 6, 0x10003a, 0, 0x4001, 0xfffe])
    if ops[i-1] != [0x07000031, 0x100022, 6, 0x4001, 0, 0x10000a, 6] or ops[i+1:i+3] != [
            [0x07000001, 0x100022, 6, 0x10002a, 6, 0x10001a, 6], [0x0304001f, 0x10001a, 6]]:
        raise ValueError('Missing native nonzero weight and eligible-index branch')
    ops[i+2].extend([0x0700001e, 0x100012, 13, 0x10000a, 13, 0x4001, 1])
    for coord, reg in ((0x100a46, 2), (0x100e46, 6), (0x100e46, 0)):
        i = locate([0x070000a4, 0x11e0f2, 3, coord, reg, 0x100e46, 5])
        ops[i].extend([0x070000a4, 0x11e0f2, 4, coord, reg, 0x100006, 13])
    tokens = [value for op in ops for value in op]
    chunks[b'SHEX'] = pack([words[0], len(tokens)+2, *tokens])

    # Native reflection/statistics describe the original outputs and cannot be retained.
    offsets, body = [], bytearray()
    for key in (b'ISGN', b'OSGN', b'SHEX'):
        value = chunks[key]
        offsets.append(44 + len(body))
        body.extend(key + pack([len(value)]) + value)
    result = b'DXBC' + CHECKSUM + pack([1, 44+len(body), 3, *offsets]) + body
    if sha256(result).hexdigest() != QUALIFIED:
        raise ValueError('Modified bytecode differs from the qualified writer')
    return result

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native_dxbc', type=Path)
    parser.add_argument('output_inc', type=Path)
    parser.add_argument('--dxbc', type=Path)
    args = parser.parse_args()
    blob = rebuild(args.native_dxbc.read_bytes())
    args.output_inc.write_text(','.join(f'0x{byte:02x}' for byte in blob)+'\n')
    if args.dxbc:
        args.dxbc.write_bytes(blob)
