"""Read and rebuild shader model 5 DXBC containers, including their native checksum."""

import math
import struct


def words(data):
    return list(struct.unpack(f"<{len(data) // 4}I", data))


def pack_words(values):
    return struct.pack(f"<{len(values)}I", *values)


def read_chunks(raw):
    if len(raw) < 32 or raw[:4] != b"DXBC":
        raise ValueError("expected a DXBC container")
    version, total_size, count = struct.unpack_from("<3I", raw, 20)
    if version != 1 or total_size != len(raw) or 32 + count * 4 > len(raw):
        raise ValueError("invalid DXBC header")
    chunks = {}
    for offset in struct.unpack_from(f"<{count}I", raw, 32):
        if offset + 8 > len(raw):
            raise ValueError("invalid DXBC chunk header")
        tag, size = struct.unpack_from("<4sI", raw, offset)
        if tag in chunks or offset + 8 + size > len(raw):
            raise ValueError("invalid or repeated DXBC chunk")
        chunks[tag] = raw[offset + 8 : offset + 8 + size]
    return chunks


def read_instructions(chunk):
    if len(chunk) % 4 or len(chunk) < 8:
        raise ValueError("invalid shader instruction chunk")
    data = words(chunk)
    if data[1] != len(data) or data[0] != 0x50:
        raise ValueError("expected ps_5_0 with a matching token count")
    result = []
    index = 2
    while index < len(data):
        count = (data[index] >> 24) & 127
        if data[index] & 0x7ff == 53:  # CUSTOMDATA has its own length token.
            if index + 1 == len(data):
                raise ValueError("missing custom instruction length")
            count = data[index + 1]
        if not count or index + count > len(data):
            raise ValueError("invalid native instruction length")
        result.append(data[index : index + count])
        index += count
    return result


def write_instructions(instructions):
    payload = [word for instruction in instructions for word in instruction]
    return pack_words([0x50, 2 + len(payload), *payload])


def checksum(body):
    """DXBC uses the MD5 compression function with different length and padding words."""
    mask = 0xffffffff
    shifts = [(7, 12, 17, 22), (5, 9, 14, 20), (4, 11, 16, 23), (6, 10, 15, 21)]
    constants = [int(abs(math.sin(i + 1)) * 2**32) for i in range(64)]
    state = [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476]
    full = len(body) // 64 * 64
    blocks = bytearray(body[:full])
    tail = body[full:]
    length = (len(body) * 8) & mask
    if len(tail) >= 56:
        blocks.extend((tail + b"\x80").ljust(64, b"\0"))
        final_source = b""
    else:
        final_source = tail + b"\x80"
    blocks.extend(struct.pack("<I", length) + final_source.ljust(56, b"\0"))
    blocks.extend(struct.pack("<I", (length >> 2) | 1))

    for offset in range(0, len(blocks), 64):
        block = struct.unpack_from("<16I", blocks, offset)
        a, b, c, d = state
        for i, constant in enumerate(constants):
            group = i // 16
            if group == 0:
                mix, word = (b & c) | (~b & d), i
            elif group == 1:
                mix, word = (b & d) | (c & ~d), (5 * i + 1) % 16
            elif group == 2:
                mix, word = b ^ c ^ d, (3 * i + 5) % 16
            else:
                mix, word = c ^ (b | ~d), (7 * i) % 16
            n = (a + mix + constant + block[word]) & mask
            shift = shifts[group][i % 4]
            rotated = ((n << shift) | (n >> (32 - shift))) & mask
            a, b, c, d = d, (b + rotated) & mask, b, c
        state = [(old + new) & mask for old, new in zip(state, (a, b, c, d))]
    return pack_words(state)


def write_chunks(chunks):
    payload = bytearray()
    offsets = []
    header_size = 32 + len(chunks) * 4
    for tag, data in chunks.items():
        offsets.append(header_size + len(payload))
        payload += tag + struct.pack("<I", len(data)) + data
    body = pack_words([1, header_size + len(payload), len(chunks), *offsets]) + payload
    return b"DXBC" + checksum(body) + body
