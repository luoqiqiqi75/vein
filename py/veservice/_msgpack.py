"""Shared MessagePack codec for binary requests and VEBN values."""

import struct
from typing import Any, Dict, List, Tuple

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


def mp_unpack(buf: memoryview, pos: int) -> Tuple[Any, int]:
    b = buf[pos]
    pos += 1
    if b <= 0x7F:
        return b, pos
    if b >= 0xE0:
        return b - 256, pos
    if 0x80 <= b <= 0x8F:
        return _mp_unpack_map(buf, pos, b & 0x0F)
    if 0x90 <= b <= 0x9F:
        return _mp_unpack_array(buf, pos, b & 0x0F)
    if 0xA0 <= b <= 0xBF:
        n = b & 0x1F
        return bytes(buf[pos : pos + n]).decode("utf-8"), pos + n
    if b == 0xC0:
        return None, pos
    if b == 0xC2:
        return False, pos
    if b == 0xC3:
        return True, pos
    if b == 0xC4:
        n = buf[pos]
        return bytes(buf[pos + 1 : pos + 1 + n]), pos + 1 + n
    if b == 0xC5:
        (n,) = struct.unpack_from(">H", buf, pos)
        return bytes(buf[pos + 2 : pos + 2 + n]), pos + 2 + n
    if b == 0xC6:
        (n,) = struct.unpack_from(">I", buf, pos)
        return bytes(buf[pos + 4 : pos + 4 + n]), pos + 4 + n
    if b == 0xCA:
        (v,) = struct.unpack_from(">f", buf, pos)
        return v, pos + 4
    if b == 0xCB:
        (v,) = struct.unpack_from(">d", buf, pos)
        return v, pos + 8
    if b == 0xCC:
        return buf[pos], pos + 1
    if b == 0xCD:
        (v,) = struct.unpack_from(">H", buf, pos)
        return v, pos + 2
    if b == 0xCE:
        (v,) = struct.unpack_from(">I", buf, pos)
        return v, pos + 4
    if b == 0xCF:
        (v,) = struct.unpack_from(">Q", buf, pos)
        return v, pos + 8
    if b == 0xD0:
        (v,) = struct.unpack_from(">b", buf, pos)
        return v, pos + 1
    if b == 0xD1:
        (v,) = struct.unpack_from(">h", buf, pos)
        return v, pos + 2
    if b == 0xD2:
        (v,) = struct.unpack_from(">i", buf, pos)
        return v, pos + 4
    if b == 0xD3:
        (v,) = struct.unpack_from(">q", buf, pos)
        return v, pos + 8
    if b == 0xD9:
        n = buf[pos]
        return bytes(buf[pos + 1 : pos + 1 + n]).decode("utf-8"), pos + 1 + n
    if b == 0xDA:
        (n,) = struct.unpack_from(">H", buf, pos)
        return bytes(buf[pos + 2 : pos + 2 + n]).decode("utf-8"), pos + 2 + n
    if b == 0xDB:
        (n,) = struct.unpack_from(">I", buf, pos)
        return bytes(buf[pos + 4 : pos + 4 + n]).decode("utf-8"), pos + 4 + n
    if b == 0xDC:
        (n,) = struct.unpack_from(">H", buf, pos)
        return _mp_unpack_array(buf, pos + 2, n)
    if b == 0xDD:
        (n,) = struct.unpack_from(">I", buf, pos)
        return _mp_unpack_array(buf, pos + 4, n)
    if b == 0xDE:
        (n,) = struct.unpack_from(">H", buf, pos)
        return _mp_unpack_map(buf, pos + 2, n)
    if b == 0xDF:
        (n,) = struct.unpack_from(">I", buf, pos)
        return _mp_unpack_map(buf, pos + 4, n)
    raise ValueError(f"Unsupported MessagePack tag: 0x{b:02x}")


def _mp_unpack_array(buf: memoryview, pos: int, count: int) -> Tuple[List[Any], int]:
    out: List[Any] = []
    for _ in range(count):
        v, pos = mp_unpack(buf, pos)
        out.append(v)
    return out, pos


def _mp_unpack_map(buf: memoryview, pos: int, count: int) -> Tuple[Dict[str, Any], int]:
    out: Dict[str, Any] = {}
    for _ in range(count):
        k, pos = mp_unpack(buf, pos)
        v, pos = mp_unpack(buf, pos)
        out[str(k)] = v
    return out, pos
