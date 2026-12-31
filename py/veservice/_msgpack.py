"""Shared MessagePack codec for binary requests and VE bin values."""

import struct
from typing import Any, Tuple

_INT64_MIN = -(1 << 63)


def mp_pack(val: Any, out: bytearray) -> None:
    if val is None:
        out.append(0xC0)
    elif type(val) is bool:
        out.append(0xC3 if val else 0xC2)
    elif isinstance(val, int):
        if 0 <= val <= 0x7F:
            out.append(val)
        elif -32 <= val < 0:
            out.append(val & 0xFF)
        elif 0 <= val <= 0xFF:
            out.extend(struct.pack(">BB", 0xCC, val))
        elif 0 <= val <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xCD, val))
        elif 0 <= val <= 0xFFFFFFFF:
            out.extend(struct.pack(">BI", 0xCE, val))
        elif 0 <= val <= 0xFFFFFFFFFFFFFFFF:
            out.extend(struct.pack(">BQ", 0xCF, val))
        elif -128 <= val < 0:
            out.extend(struct.pack(">Bb", 0xD0, val))
        elif -32768 <= val < 0:
            out.extend(struct.pack(">Bh", 0xD1, val))
        elif -2147483648 <= val < 0:
            out.extend(struct.pack(">Bi", 0xD2, val))
        elif _INT64_MIN <= val < 0:
            out.extend(struct.pack(">Bq", 0xD3, val))
        else:
            mp_pack(str(val), out)
    elif isinstance(val, float):
        out.extend(struct.pack(">Bd", 0xCB, val))
    elif isinstance(val, str):
        b = val.encode("utf-8")
        n = len(b)
        if n <= 31:
            out.append(0xA0 | n)
        elif n <= 0xFF:
            out.extend(struct.pack(">BB", 0xD9, n))
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDA, n))
        else:
            out.extend(struct.pack(">BI", 0xDB, n))
        out.extend(b)
    elif isinstance(val, (bytes, bytearray, memoryview)):
        b = bytes(val)
        n = len(b)
        if n <= 0xFF:
            out.extend(struct.pack(">BB", 0xC4, n))
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xC5, n))
        else:
            out.extend(struct.pack(">BI", 0xC6, n))
        out.extend(b)
    elif isinstance(val, (list, tuple)):
        n = len(val)
        if n <= 15:
            out.append(0x90 | n)
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDC, n))
        else:
            out.extend(struct.pack(">BI", 0xDD, n))
        for item in val:
            mp_pack(item, out)
    elif isinstance(val, dict):
        n = len(val)
        if n <= 15:
            out.append(0x80 | n)
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDE, n))
        else:
            out.extend(struct.pack(">BI", 0xDF, n))
        for k, v in val.items():
            mp_pack(str(k), out)
            mp_pack(v, out)
    else:
        mp_pack(str(val), out)


_SCALARS = {
    0xCA: ">f", 0xCB: ">d",
    0xCC: ">B", 0xCD: ">H", 0xCE: ">I", 0xCF: ">Q",
    0xD0: ">b", 0xD1: ">h", 0xD2: ">i", 0xD3: ">q",
}


def mp_unpack(buf: memoryview, pos: int) -> Tuple[Any, int]:
    """Decode one value and return its end offset, or raise ValueError."""
    def take(size: int) -> memoryview:
        nonlocal pos
        if pos < 0 or size > len(buf) - pos:
            raise ValueError("Truncated MessagePack value")
        start = pos
        pos += size
        return buf[start:pos]

    def length(width: int) -> int:
        return int.from_bytes(take(width), "big")

    def read(depth: int) -> Any:
        if depth > 128:
            raise ValueError("MessagePack nesting limit")
        b = take(1)[0]
        if b <= 0x7F:
            return b
        if b >= 0xE0:
            return b - 256
        if b == 0xC0:
            return None
        if b in (0xC2, 0xC3):
            return b == 0xC3
        if b in _SCALARS:
            fmt = _SCALARS[b]
            return struct.unpack(fmt, take(struct.calcsize(fmt)))[0]
        if 0xC4 <= b <= 0xC6:
            return bytes(take(length(1 << (b - 0xC4))))
        if 0xA0 <= b <= 0xBF or 0xD9 <= b <= 0xDB:
            size = b & 31 if b <= 0xBF else length(1 << (b - 0xD9))
            return bytes(take(size)).decode("utf-8")
        if 0x90 <= b <= 0x9F or b in (0xDC, 0xDD):
            count = b & 15 if b <= 0x9F else length(2 if b == 0xDC else 4)
            if count > len(buf) - pos:
                raise ValueError("Truncated MessagePack array")
            return [read(depth + 1) for _ in range(count)]
        if 0x80 <= b <= 0x8F or b in (0xDE, 0xDF):
            count = b & 15 if b <= 0x8F else length(2 if b == 0xDE else 4)
            if 2 * count > len(buf) - pos:
                raise ValueError("Truncated MessagePack map")
            return {str(read(depth + 1)): read(depth + 1) for _ in range(count)}
        raise ValueError(f"Unsupported MessagePack tag: 0x{b:02x}")

    return read(0), pos
