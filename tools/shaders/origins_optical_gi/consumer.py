"""Rebuild the Origins optical GI pixel shader from an explicitly supplied retail shader."""

import argparse
import hashlib
from pathlib import Path
import struct

from dxbc import checksum, read_chunks, read_instructions, write_chunks, write_instructions


RETAIL_SHA256 = '2c394fad4de20cf343599183d71f90a9956d5706ce02e3e5a85b08e45a5f05dc'
OPTICAL_SHA256 = 'cb366929c1dcfaa9b73431ce47aa9f8537448760a596f61f0ad083ca93f4bb9c'
RETAIL_ID = 0xe948a59a388e3249

# SM5 opcode numbers used by the extension. The native sampler instructions themselves
# are copied so their resource dimension, sampler, interpolation and swizzles survive.
ADD, AND, BREAK, BREAKC, CONTINUE = 0, 1, 2, 3, 7
DIV, ENDIF, ENDLOOP, FTOI, GE, IADD, IF, IEQ, ILT = 14, 21, 22, 27, 29, 30, 31, 32, 34
IMAD, ISHL, ITOF, LOOP, LT, MAD, MOV, MOVC, MUL = 35, 41, 43, 48, 49, 50, 54, 55, 56
NOT, OR, ROUND_NI, ULT, UGE, USHR, UTOF, XOR = 59, 60, 65, 79, 80, 85, 86, 87


def inst(opcode, *operands):
    return [opcode | ((1 + len(operands)) << 24), *operands]


def dst(reg, mask):
    lanes = sum(1 << 'xyzw'.index(k) for k in mask)
    return [(1 << 20) | (lanes << 4) | 2, reg]


def src(reg, swizzle):
    if len(swizzle) != 4:
        raise ValueError('expected four swizzle components')
    lanes = sum('xyzw'.index(k) << (2*i) for i, k in enumerate(swizzle))
    return [(1 << 20) | (lanes << 4) | 6, reg]


def cb(slot, row, swizzle):
    base = src(0, swizzle)[0] & ~(1 << 20)
    return [base | (2 << 20) | (8 << 12), slot, row]


def retail_sample(resource):
    """sample_l r14..17.xyzw, r13.xywx, t35..38.{wxyz,xyzw,xyzw,wxyz}, s3, 0"""
    swizzle = 0x107936 if resource in (35, 38) else 0x107e46
    return [0x8d000048, 0x80000142, 0x155543, 0x1000f2, resource-21, 0x100346, 13,
            swizzle, resource, 0x106000, 3, 0x4001, 0]


def find_native_sites(instructions):
    """Require each whole native operand sequence exactly once before editing any tokens."""
    def match(expected):
        positions = [i for i, instruction in enumerate(instructions) if instruction == expected]
        if len(positions) != 1:
            raise ValueError(f'expected one native opcode/operand match for {expected}, got {len(positions)}')
        return positions[0]

    sites = {
        'world': match([0x08000024, 0x100012, 4, 0x4001, 0, 0x20801a, 0, 148]),
        'miss': match([0x07000022, 0x100012, 4, 0x10001a, 4, 0x4001, 0]),
        'temp': match([0x02000068, 23]),
        'descriptor': match([0x04000859, 0x208e46, 0, 509]),
        'gate': match([0x04000059, 0x208e46, 6, 3]),
    }
    for slot in range(35, 39):
        sites['volume', slot] = match([0x04002858, 0x107000, slot, 0x5555])
        sites['sample', slot] = match(retail_sample(slot))
    return sites


def add_optical_lookup(tokens):
    sites = find_native_sites(tokens)

    def declaration(site, slot, last=None):
        copy = tokens[site][:4]
        copy[2] = slot
        if last is not None:
            copy[3] = last
        tokens[site].extend(copy)

    for slot in range(35, 39):
        declaration(sites['volume', slot], slot + 85)
    declaration(sites['volume', 35], 119, 0x4444)  # stencil texture3d<uint>
    declaration(sites['descriptor'], 12)
    declaration(sites['gate'], 13, 1)
    tokens[sites['temp']][1] = 38

    def lit(value):
        return [0x4001, value & 0xffffffff]

    def fl(value):
        return lit(struct.unpack('<I', struct.pack('<f', value))[0])

    def r(reg, swizzle='x'):
        return src(reg, swizzle * 4 if len(swizzle) == 1 else swizzle)

    def op(opcode, reg, mask, *operands):
        return inst(opcode, *dst(reg, mask), *(word for operand in operands for word in operand))

    def b(row, swizzle):
        return cb(12, row, swizzle * 4 if len(swizzle) == 1 else swizzle)

    def d(row, index, swizzle):
        operand = b(row, swizzle)
        operand[0] |= 3 << 25  # immediate plus relative constant-buffer row
        return operand + [0x10000a, index]

    def neg(operand):
        return [operand[0] | 0x80000000, 0x41, *operand[1:]]

    def iff(operand):
        return inst(IF | (1 << 18), *operand)

    def brif(operand):
        return inst(BREAKC | (1 << 18), *operand)

    end = inst(ENDIF)
    brk = inst(BREAK)
    (world, level, position, lo, hi, margin, delta, key, hashreg, index,
     cell, valid, coords, aux) = range(23, 37)

    def all3(reg):
        return op(AND, valid, 'w', r(reg, 'x'), r(reg, 'y')) + op(AND, valid, 'w', r(valid, 'w'), r(reg, 'z'))

    def any3(reg):
        return op(OR, valid, 'w', r(reg, 'x'), r(reg, 'y')) + op(OR, valid, 'w', r(valid, 'w'), r(reg, 'z'))

    def guard(condition):
        return op(NOT, valid, 'w', condition) + brif(r(valid, 'w'))

    # r5 carries the native world receiver before the stock cascade-selection loop.
    world_site = sites['world']
    tokens[world_site] = op(MOV, world, 'xyz', r(5, 'xyzx')) + tokens[world_site]
    code = []
    code += op(ILT, valid, 'w', r(4, 'y'), lit(0))
    code += iff(r(valid, 'w'))
    code += iff(cb(13, 0, 'xxxx'))

    # Qualify both the published descriptor and the actual mask view. Smaller private allocations keep
    # the same hash table; physical slots >=128 are never valid against a single X bank.
    # resinfo_uint(texture3d) r.valid.xyz, mip 0, t119
    code += inst(0x8000103d, 0x80000142, 0x111103, *dst(valid, 'xyz'), *lit(0), 0x107e46, 119)
    code += op(IEQ, valid, 'xyz', r(valid, 'xyzx'), b(425, 'xyzx'))
    code += all3(valid)
    code += op(IEQ, delta, 'x', b(425, 'w'), lit(0x47494c32))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(IEQ, delta, 'x', b(425, 'x'), lit(8))
    code += op(IEQ, delta, 'y', b(425, 'x'), lit(16))
    code += op(OR, delta, 'x', r(delta, 'x'), r(delta, 'y'))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(IEQ, delta, 'x', b(425, 'y'), lit(8))
    code += op(IEQ, delta, 'y', b(425, 'z'), lit(1280))
    code += op(AND, delta, 'x', r(delta, 'x'), r(delta, 'y'))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(ISHL, delta, 'x', b(425, 'x'), lit(4))
    code += op(UGE, delta, 'x', r(delta), b(0, 'x'))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(IEQ, delta, 'x', b(0, 'y'), lit(511))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(ULT, delta, 'x', b(0, 'w'), lit(9))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += op(ULT, delta, 'x', b(0, 'z'), b(0, 'w'))
    code += op(AND, valid, 'w', r(valid, 'w'), r(delta))

    # Atlas inputs and the actual deferred-light draw must describe the same live lighting source.
    for i, native_row in enumerate((11, 12, 91, 92, 93, 145, 146, 147, 148)):
        code += op(IEQ, delta, 'xyzw', cb(0, native_row, 'xyzw'), b(431 + i, 'xyzw'))
        code += op(AND, delta, 'x', r(delta, 'x'), r(delta, 'y'))
        code += op(AND, delta, 'x', r(delta, 'x'), r(delta, 'z'))
        code += op(AND, delta, 'x', r(delta, 'x'), r(delta, 'w'))
        code += op(AND, valid, 'w', r(valid, 'w'), r(delta))
    code += iff(r(valid, 'w'))
    code += op(MOV, level, 'x', b(0, 'z'))
    code += inst(LOOP)
    code += op(UGE, valid, 'w', r(level), b(0, 'w'))
    code += brif(r(valid, 'w'))

    # Require finite ordered native coverage. A malformed fine level cannot grant a coarse page.
    code += op(MOV, lo, 'xyz', d(17, level, 'xyzx'))
    code += op(MOV, hi, 'xyz', d(25, level, 'xyzx'))
    code += op(MOV, margin, 'xyz', d(33, level, 'xyzx'))
    for lower, upper in [(r(lo, 'xyzx'), r(hi, 'xyzx')), (fl(-1e20), r(lo, 'xyzx')),
                         (r(hi, 'xyzx'), fl(1e20)), (r(margin, 'xyzx'), fl(1e20)),
                         (fl(0), d(1, level, 'xyzx')), (d(1, level, 'xyzx'), fl(1e20))]:
        code += op(LT, valid, 'xyz', lower, upper)
        code += all3(valid)
        code += guard(r(valid, 'w'))
    code += op(GE, valid, 'xyz', r(margin, 'xyzx'), fl(0))
    code += all3(valid)
    code += guard(r(valid, 'w'))
    code += op(MAD, position, 'xyz', r(9, 'xyzx'), d(1, level, 'w'), r(world, 'xyzx'))

    # Only a definite miss can consult the next coarser optical footprint.
    code += op(ADD, delta, 'xyz', r(lo, 'xyzx'), neg(r(margin, 'xyzx')))
    code += op(LT, valid, 'xyz', r(position, 'xyzx'), r(delta, 'xyzx'))
    code += any3(valid)
    code += op(MOV, aux, 'x', r(valid, 'w'))
    code += op(ADD, delta, 'xyz', r(hi, 'xyzx'), r(margin, 'xyzx'))
    code += op(GE, valid, 'xyz', r(position, 'xyzx'), r(delta, 'xyzx'))
    code += any3(valid)
    code += op(OR, valid, 'w', r(valid, 'w'), r(aux))
    code += iff(r(valid, 'w'))
    code += op(IADD, level, 'x', r(level), lit(1))
    code += inst(CONTINUE)
    code += end
    code += op(ADD, delta, 'xyz', r(lo, 'xyzx'), r(margin, 'xyzx'))
    code += op(LT, valid, 'xyz', r(delta, 'xyzx'), r(position, 'xyzx'))
    code += all3(valid)
    code += guard(r(valid, 'w'))
    code += op(ADD, delta, 'xyz', r(hi, 'xyzx'), neg(r(margin, 'xyzx')))
    code += op(LT, valid, 'xyz', r(position, 'xyzx'), r(delta, 'xyzx'))
    code += all3(valid)
    code += guard(r(valid, 'w'))

    # Cell coordinates use floor for signed world keys, matching the producer on negative axes.
    code += op(ADD, delta, 'xyz', r(position, 'xyzx'), neg(d(9, level, 'xyzx')))
    code += op(DIV, delta, 'xyz', r(delta, 'xyzx'), d(1, level, 'xyzx'))
    code += op(DIV, coords, 'xyz', r(delta, 'xyzx'), fl(6))
    code += op(LT, valid, 'xyz', fl(-1048576), r(coords, 'xyzx'))
    code += all3(valid)
    code += guard(r(valid, 'w'))
    code += op(LT, valid, 'xyz', r(coords, 'xyzx'), fl(1048576))
    code += all3(valid)
    code += guard(r(valid, 'w'))
    code += op(ROUND_NI, key, 'xyz', r(coords, 'xyzx'))
    code += op(FTOI, key, 'xyz', r(key, 'xyzx'))
    code += op(MOV, key, 'w', r(level))
    code += op(MOV, hashreg, 'x', lit(2166136261))
    for sw in 'wxyz':
        code += op(XOR, hashreg, 'x', r(hashreg), r(key, sw))
        code += op(IMAD, hashreg, 'x', r(hashreg), lit(16777619), lit(0))
    code += op(MOV, hashreg, 'y', lit(0))
    code += inst(LOOP)
    code += op(UGE, valid, 'w', r(hashreg, 'y'), lit(16))
    code += brif(r(valid, 'w'))
    code += op(IADD, index, 'x', r(hashreg), r(hashreg, 'y'))
    code += op(AND, index, 'x', r(index), lit(511))
    code += op(AND, index, 'y', r(index), lit(3))
    code += op(USHR, index, 'x', r(index), lit(2))
    code += op(MOV, aux, 'xyzw', d(297, index, 'xyzw'))
    code += op(MOV, index, 'z', r(aux, 'x'))
    for lane, sw in enumerate('yzw', 1):
        code += op(IEQ, valid, 'w', r(index, 'y'), lit(lane))
        code += op(MOVC, index, 'z', r(valid, 'w'), r(aux, sw), r(index, 'z'))
    code += op(IEQ, valid, 'w', r(index, 'z'), lit(0))
    code += brif(r(valid, 'w'))
    code += op(IADD, index, 'x', r(index, 'z'), lit(-1))
    code += op(UGE, valid, 'w', r(index), b(0, 'x'))
    code += brif(r(valid, 'w'))
    code += op(IEQ, valid, 'xyzw', d(41, index, 'xyzw'), r(key, 'xyzw'))
    code += op(AND, aux, 'x', r(valid, 'x'), r(valid, 'y'))
    code += op(AND, aux, 'x', r(aux), r(valid, 'z'))
    code += op(AND, aux, 'x', r(aux), r(valid, 'w'))
    code += iff(r(aux))

    # Build the native per-page scale/bias and use its fused world-to-unit mapping.
    code += op(DIV, lo, 'xyz', fl(0.125), d(1, level, 'xyzx'))
    code += op(DIV, margin, 'xyz', d(9, level, 'xyzx'), d(1, level, 'xyzx'))
    code += op(ITOF, coords, 'xyz', r(key, 'xyzx'))
    code += op(MAD, margin, 'xyz', r(coords, 'xyzx'), fl(-6), neg(r(margin, 'xyzx')))
    code += op(ADD, margin, 'xyz', r(margin, 'xyzx'), fl(1.5))
    code += op(MUL, margin, 'xyz', r(margin, 'xyzx'), fl(0.125))
    code += op(MAD, hi, 'xyz', r(position, 'xyzx'), r(lo, 'xyzx'), r(margin, 'xyzx'))
    code += op(MAD, coords, 'xyz', r(hi, 'xyzx'), fl(8), fl(-0.5))
    code += op(GE, valid, 'xyz', r(coords, 'xyzx'), fl(1))
    code += all3(valid)
    code += guard(r(valid, 'w'))
    code += op(LT, valid, 'xyz', r(coords, 'xyzx'), fl(7))
    code += all3(valid)
    code += guard(r(valid, 'w'))

    # All owned coordinates are positive and strictly bounded; form the integer stencil once.
    code += op(ROUND_NI, cell, 'xyz', r(coords, 'xyzx'))
    code += op(FTOI, cell, 'xyz', r(cell, 'xyzx'))
    code += op(USHR, hashreg, 'z', r(index), lit(7))
    code += op(AND, hashreg, 'w', r(index), lit(127))
    code += op(IMAD, cell, 'x', r(hashreg, 'z'), lit(8), r(cell, 'x'))
    code += op(IMAD, cell, 'z', r(hashreg, 'w'), lit(10), r(cell, 'z'))
    code += op(IADD, cell, 'z', r(cell, 'z'), lit(1))
    code += op(MOV, cell, 'w', lit(0))
    # ld_indexable(texture3d)(uint,uint,uint,uint) r.valid.x, r.cell.xyzw, t119.x
    code += inst(0x8000002d, 0x80000142, 0x111103, *dst(valid, 'x'), *r(cell, 'xyzw'), 0x107006, 119)
    code += op(IEQ, valid, 'x', r(valid, 'x'), lit(1))
    code += iff(r(valid, 'x'))

    # Same fused unit-to-atlas mapping as a native resident descriptor.
    code += op(UTOF, aux, 'y', b(425, 'x'))
    code += op(DIV, aux, 'y', fl(8), r(aux, 'y'))
    code += op(UTOF, aux, 'z', r(hashreg, 'z'))
    code += op(MUL, aux, 'z', r(aux, 'z'), r(aux, 'y'))
    code += op(MAD, 13, 'x', r(hi, 'x'), r(aux, 'y'), r(aux, 'z'))
    code += op(MOV, 13, 'y', r(hi, 'y'))
    code += op(IMAD, cell, 'z', r(hashreg, 'w'), lit(10), lit(1))
    code += op(UTOF, cell, 'z', r(cell, 'z'))
    code += op(DIV, cell, 'z', r(cell, 'z'), fl(1280))
    code += op(MAD, 13, 'w', r(hi, 'z'), fl(8 / 1280), r(cell, 'z'))
    for tex in range(35, 39):
        sample = tokens[sites['sample', tex]].copy()
        sample[8] = tex + 85
        code.extend(sample)
    code += op(MOV, 4, 'y', r(level))
    code += end
    code += brk
    code += end
    code += op(IADD, hashreg, 'y', r(hashreg, 'y'), lit(1))
    code += inst(ENDLOOP)
    code += brk
    code += inst(ENDLOOP)
    code += end
    code += end
    code += end
    miss = sites['miss']
    tokens[miss] = code + tokens[miss]


def transform(raw):
    if hashlib.sha256(raw).hexdigest() != RETAIL_SHA256:
        raise ValueError(f'unsupported retail shader, expected SHA-256 {RETAIL_SHA256}')
    if struct.unpack_from('<Q', raw, 4)[0] != RETAIL_ID or raw[4:20] != checksum(raw[20:]):
        raise ValueError('incorrect retail DXBC checksum')
    chunks = read_chunks(raw)
    tokens = read_instructions(chunks[b'SHEX'])
    add_optical_lookup(tokens)
    chunks[b'SHEX'] = write_instructions(tokens)
    output = write_chunks(chunks)
    if hashlib.sha256(output).hexdigest() != OPTICAL_SHA256:
        raise ValueError('output differs from the qualified optical shader')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('retail', type=Path, help='original e948 pixel shader DXBC')
    parser.add_argument('include', type=Path, help='destination C++ byte initializer')
    parser.add_argument('--dxbc', type=Path, help='also save the standalone optical shader')
    args = parser.parse_args()
    destinations = [args.include] + ([args.dxbc] if args.dxbc else [])
    paths = {path.resolve() for path in [args.retail, *destinations]}
    if len(paths) != 1 + len(destinations):
        parser.error('input and output paths must be distinct')
    try:
        result = transform(args.retail.read_bytes())
        args.include.write_text(','.join(map(hex, result)) + chr(10), encoding='ascii')
        if args.dxbc:
            args.dxbc.write_bytes(result)
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')
    print(f'{len(result)} bytes; SHA-256 {OPTICAL_SHA256}')


if __name__ == '__main__':
    main()
