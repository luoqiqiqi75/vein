"""Unified cross-language VE Binary Tree format ("bin" / magic "VEIN" v1).

Shared identically by C++ (ve::schema::BinS & ve::Asset), Python (ve.schema "bin" & ve.Asset),
and TypeScript/JS (ve.schema "bin" & ve.Asset), with optional transparent RFC 1952 GZIP
outer compression and automatic magic-byte detection on import.

Layout (little-endian, 8-byte aligned, zero pointers):
  - BinHeader (128 B): magic="VEIN", version=1, header_size=128, endian=1, record_size=40, ...
  - BinNodeRecord[node_count] (40 B each, BFS order -> contiguous direct children)
  - BinHashEntry[hash_entry_count] (8 B each, FNV-1a32 open addressing for >12 children)
  - StringPool (deduplicated UTF-8 node names, 8-byte aligned)
  - PayloadPool (UTF-8 strings, raw bytes, MessagePack LIST/DICT payloads, 8-byte aligned)
"""

from __future__ import annotations

from collections import deque
import gzip
import zlib
import struct
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple, Union

from veservice._msgpack import mp_pack, mp_unpack

from .tree_util import native_value

BIN_MAGIC = b"VEIN"
BIN_VERSION = 1
BIN_HEADER_SIZE = 128
BIN_ENDIAN_LE = 1
BIN_RECORD_SIZE = 40
BIN_FLAG_CHECKSUM = 0x0001
BIN_NODE_LIST = 0x01
BIN_NODE_DICT = 0x02
BIN_INVALID_IDX = 0xFFFFFFFF
BIN_HASH_THRESHOLD = 12

BIN_NONE = 0
BIN_BOOL = 1
BIN_INT = 2
BIN_DOUBLE = 3
BIN_STRING = 4
BIN_BYTES = 5
BIN_LIST = 6
BIN_DICT = 7

_HDR_STRUCT = struct.Struct("<4sHHBBHIQIIQQQQQ56s")
_REC_STRUCT = struct.Struct("<IIIIIIIBBHQ")
_HASH_STRUCT = struct.Struct("<II")
_U32_STRUCT = struct.Struct("<I")
_I64_AS_U64 = struct.Struct("<q")
_U64_STRUCT = struct.Struct("<Q")
_F64_STRUCT = struct.Struct("<d")

_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1


def is_gzip(raw: Union[bytes, bytearray, memoryview]) -> bool:
    return len(raw) >= 18 and raw[0] == 0x1F and raw[1] == 0x8B and raw[2] == 0x08


def align_up8(v: int) -> int:
    return (v + 7) & ~7


def fnv1a32(data: Union[bytes, bytearray, memoryview]) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def hash_name_non_zero(name_bytes: bytes) -> int:
    h = fnv1a32(name_bytes)
    return 1 if h == 0 else h


# ============================================================================
# Unified VE bin v1 Encoder & Decoder
# ============================================================================


def encode_bin_tree(
    root: Any,
    get_name: Callable[[Any], str],
    get_val: Callable[[Any], Any],
    get_children: Callable[[Any], Sequence[Any]],
    *,
    get_flags: Optional[Callable[[Any], int]] = None,
    auto_ignore: bool = False,
    compress: bool = False,
    checksum: bool = False,
) -> bytes:
    """Encode any VE node tree (Data or Asset) into a bit-exact VE bin v1 image."""
    string_pool = bytearray()
    payload_pool = bytearray()
    # name -> (offset, byte_len, non_zero_fnv1a32)
    name_cache: Dict[str, Tuple[int, int, int]] = {"": (0, 0, 1)}

    def intern_name(nm: str) -> Tuple[int, int, int]:
        cached = name_cache.get(nm)
        if cached is not None:
            return cached
        enc = nm.encode("utf-8")
        off = len(string_pool)
        string_pool.extend(enc)
        entry = (off, len(enc), hash_name_non_zero(enc))
        name_cache[nm] = entry
        return entry

    def encode_val(v: Any) -> Tuple[int, int]:
        if v is None:
            return BIN_NONE, 0
        if type(v) is bool:
            return BIN_BOOL, (1 if v else 0)
        if isinstance(v, int):
            if _INT64_MIN <= v <= _INT64_MAX:
                return BIN_INT, (v & 0xFFFFFFFFFFFFFFFF)
            s_bytes = str(v).encode("utf-8")
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
            payload_pool.extend(s_bytes)
            return BIN_STRING, off
        if isinstance(v, float):
            (bits,) = _U64_STRUCT.unpack(_F64_STRUCT.pack(v))
            return BIN_DOUBLE, bits
        if isinstance(v, str):
            s_bytes = v.encode("utf-8")
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
            payload_pool.extend(s_bytes)
            return BIN_STRING, off
        if isinstance(v, (bytes, bytearray, memoryview)):
            b = bytes(v)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(b)))
            payload_pool.extend(b)
            return BIN_BYTES, off
        if isinstance(v, (list, tuple)):
            mp = bytearray()
            mp_pack(v, mp)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(mp)))
            payload_pool.extend(mp)
            return BIN_LIST, off
        if isinstance(v, dict):
            mp = bytearray()
            mp_pack(v, mp)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(mp)))
            payload_pool.extend(mp)
            return BIN_DICT, off
        s_bytes = str(v).encode("utf-8")
        off = len(payload_pool)
        payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
        payload_pool.extend(s_bytes)
        return BIN_STRING, off

    # BFS allocation guarantees contiguous direct children in nodes[]
    bfs_nodes: List[Tuple[Any, int]] = [(root, BIN_INVALID_IDX)]
    child_ranges: List[Tuple[int, List[Any]]] = []
    q: deque[int] = deque([0])

    while q:
        cur_id = q.popleft()
        cur_node, _ = bfs_nodes[cur_id]
        raw_ch = get_children(cur_node)
        if auto_ignore:
            ch = [c for c in raw_ch if not get_name(c).startswith("_")]
        else:
            ch = list(raw_ch)
        ch_count = len(ch)
        ch_start = len(bfs_nodes) if ch_count > 0 else 0
        # Ensure child_ranges is indexed by cur_id (BFS processes 0, 1, 2... strictly in order)
        child_ranges.append((ch_start, ch))
        for c in ch:
            cid = len(bfs_nodes)
            bfs_nodes.append((c, cur_id))
            q.append(cid)

    node_count = len(bfs_nodes)
    records_buf = bytearray(node_count * BIN_RECORD_SIZE)
    hash_entries: List[Tuple[int, int]] = []

    for nid in range(node_count):
        node_obj, parent_id = bfs_nodes[nid]
        ch_start, ch = child_ranges[nid]
        ch_count = len(ch)
        nm = get_name(node_obj)
        name_off, name_len, _ = intern_name(nm)
        val_type, val_payload = encode_val(native_value(get_val(node_obj)))

        hash_off = BIN_INVALID_IDX
        hash_pow2 = 0

        if ch_count > BIN_HASH_THRESHOLD:
            named_children: List[Tuple[int, int]] = []
            for i, c in enumerate(ch):
                cnm = get_name(c)
                if cnm:
                    _, _, ch_hash = intern_name(cnm)
                    named_children.append((ch_hash, ch_start + i))
            named_count = len(named_children)
            if named_count > 0:
                pow2 = 5
                while pow2 < 30 and (1 << pow2) < named_count * 2:
                    pow2 += 1
                cap = 1 << pow2
                mask = cap - 1
                table_off = len(hash_entries)
                table: List[Tuple[int, int]] = [(0, 0)] * cap
                for ch_hash, target_idx in named_children:
                    slot = ch_hash & mask
                    while table[slot][0] != 0:
                        slot = (slot + 1) & mask
                    table[slot] = (ch_hash, target_idx)
                hash_entries.extend(table)
                hash_off = table_off
                hash_pow2 = pow2

        node_flags = get_flags(node_obj) if get_flags is not None else 0
        if ch_count > 0 or (node_flags & BIN_NODE_DICT):
            node_flags |= BIN_NODE_LIST
        if not (node_flags & BIN_NODE_DICT):
            for c in ch:
                if get_name(c):
                    node_flags |= BIN_NODE_DICT
                    break

        _REC_STRUCT.pack_into(
            records_buf,
            nid * BIN_RECORD_SIZE,
            nid,
            parent_id,
            name_off,
            name_len,
            ch_start,
            ch_count,
            hash_off,
            val_type,
            node_flags,
            hash_pow2,
            val_payload,
        )

    nodes_bytes = len(records_buf)
    hash_table_off = align_up8(BIN_HEADER_SIZE + nodes_bytes)
    hash_entry_count = len(hash_entries)
    hash_bytes = hash_entry_count * 8
    str_off = align_up8(hash_table_off + hash_bytes)
    str_size = len(string_pool)
    pay_off = align_up8(str_off + str_size)
    pay_size = len(payload_pool)
    total_size = align_up8(pay_off + pay_size)

    image = bytearray(total_size)
    image[BIN_HEADER_SIZE : BIN_HEADER_SIZE + nodes_bytes] = records_buf

    if hash_entry_count > 0:
        pos = hash_table_off
        for h_val, c_idx in hash_entries:
            _HASH_STRUCT.pack_into(image, pos, h_val, c_idx)
            pos += 8

    if str_size > 0:
        image[str_off : str_off + str_size] = string_pool

    if pay_size > 0:
        image[pay_off : pay_off + pay_size] = payload_pool

    flags = BIN_FLAG_CHECKSUM if checksum else 0
    csum = fnv1a32(memoryview(image)[BIN_HEADER_SIZE:total_size]) if checksum else 0

    _HDR_STRUCT.pack_into(
        image,
        0,
        BIN_MAGIC,
        BIN_VERSION,
        BIN_HEADER_SIZE,
        BIN_ENDIAN_LE,
        BIN_RECORD_SIZE,
        flags,
        csum,
        total_size,
        node_count,
        hash_entry_count,
        hash_table_off,
        str_off,
        str_size,
        pay_off,
        pay_size,
        b"\x00" * 56,
    )

    out_bytes = bytes(image)
    if compress:
        return gzip.compress(out_bytes, compresslevel=6, mtime=0)
    return out_bytes


def decode_bin_records(
    raw: Union[bytes, bytearray, memoryview],
) -> List[Tuple[str, Any, int, int, int]]:
    """Validate and decode a VE bin v1 (or GZIP-wrapped) buffer into flat BFS tuples:
    returns [(name, value, child_start, child_count, flags), ...].
    Raises ValueError on corrupt/invalid input.
    """
    if len(raw) == 0:
        raise ValueError("Empty VE bin buffer")
    if is_gzip(raw):
        expected = int.from_bytes(raw[-4:], "little")
        if expected > 256 * 1024 * 1024:
            raise ValueError("GZIP output exceeds limit")
        inflater = zlib.decompressobj(16 + zlib.MAX_WBITS)
        try:
            raw = inflater.decompress(raw, expected + 1)
        except zlib.error as exc:
            raise ValueError(f"Invalid GZIP VE bin stream: {exc}") from exc
        if not inflater.eof or inflater.unused_data or len(raw) != expected:
            raise ValueError("Invalid GZIP length or trailing bytes")

    mv = memoryview(raw)
    size = len(mv)
    if size < BIN_HEADER_SIZE:
        raise ValueError("Invalid bin buffer: smaller than 128-byte header")

    (
        magic,
        version,
        header_size,
        endian,
        record_size,
        flags,
        expected_checksum,
        file_size,
        node_count,
        hash_entry_count,
        hash_table_off,
        str_off,
        str_size,
        pay_off,
        pay_size,
        _reserved,
    ) = _HDR_STRUCT.unpack_from(mv, 0)

    if magic != BIN_MAGIC:
        raise ValueError(f"Invalid bin magic: {magic!r}")
    if version != BIN_VERSION or header_size != BIN_HEADER_SIZE:
        raise ValueError(f"Unsupported bin version/header: v{version} ({header_size}B)")
    if endian != BIN_ENDIAN_LE or record_size != BIN_RECORD_SIZE:
        raise ValueError(f"Unsupported bin endian/record_size: endian={endian} rec={record_size}")
    if file_size != size or node_count == 0:
        raise ValueError("Truncated or mismatched bin file_size / node_count")

    nodes_end = BIN_HEADER_SIZE + node_count * BIN_RECORD_SIZE
    if nodes_end > file_size:
        raise ValueError("bin node records exceed file bounds")
    if (hash_table_off & 7) != 0 or hash_table_off < nodes_end or hash_table_off > file_size:
        raise ValueError("Invalid bin hash_table_off")
    hash_end = hash_table_off + hash_entry_count * 8
    if hash_end > file_size:
        raise ValueError("bin hash table exceeds file bounds")
    if (str_off & 7) != 0 or str_off < hash_end or str_off + str_size > file_size:
        raise ValueError("Invalid bin string pool bounds")
    if (pay_off & 7) != 0 or pay_off < str_off + str_size or pay_off + pay_size > file_size:
        raise ValueError("Invalid bin payload pool bounds")

    if flags & BIN_FLAG_CHECKSUM:
        actual_csum = fnv1a32(mv[BIN_HEADER_SIZE:file_size])
        if actual_csum != expected_checksum:
            raise ValueError("bin FNV-1a checksum mismatch")

    str_pool = mv[str_off : str_off + str_size]
    pay_pool = mv[pay_off : pay_off + pay_size]
    name_decode_cache: Dict[Tuple[int, int], str] = {}

    nodes: List[Tuple[str, Any, int, int, int]] = []
    rec_pos = BIN_HEADER_SIZE

    for expected_id in range(node_count):
        (
            self_id,
            parent_id,
            name_off,
            name_len,
            ch_start,
            ch_count,
            _hash_off,
            val_type,
            rec_flags,
            _hash_pow2,
            val_payload,
        ) = _REC_STRUCT.unpack_from(mv, rec_pos)
        rec_pos += BIN_RECORD_SIZE

        if self_id != expected_id:
            raise ValueError("Corrupt bin record self_id")
        if expected_id == 0 and parent_id != BIN_INVALID_IDX:
            raise ValueError("Corrupt bin root parent_id")
        if ch_count > 0 and (ch_start <= expected_id or ch_start + ch_count > node_count):
            raise ValueError("Corrupt bin child range")

        if name_len == 0:
            name = ""
        else:
            if name_off + name_len > str_size:
                raise ValueError("Corrupt bin name offset")
            key = (name_off, name_len)
            cached_nm = name_decode_cache.get(key)
            if cached_nm is None:
                cached_nm = bytes(str_pool[name_off : name_off + name_len]).decode("utf-8")
                name_decode_cache[key] = cached_nm
            name = cached_nm

        if val_type == BIN_NONE:
            val: Any = None
        elif val_type == BIN_BOOL:
            val = val_payload != 0
        elif val_type == BIN_INT:
            (val,) = _I64_AS_U64.unpack(_U64_STRUCT.pack(val_payload))
        elif val_type == BIN_DOUBLE:
            (val,) = _F64_STRUCT.unpack(_U64_STRUCT.pack(val_payload))
        elif val_type == BIN_STRING:
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt bin string payload")
            (slen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            s_start = val_payload + 4
            if s_start + slen > pay_size:
                raise ValueError("Truncated bin string payload")
            val = bytes(pay_pool[s_start : s_start + slen]).decode("utf-8")
        elif val_type == BIN_BYTES:
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt bin bytes payload")
            (blen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            b_start = val_payload + 4
            if b_start + blen > pay_size:
                raise ValueError("Truncated bin bytes payload")
            val = bytes(pay_pool[b_start : b_start + blen])
        elif val_type in (BIN_LIST, BIN_DICT):
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt bin container payload")
            (mlen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            m_start = val_payload + 4
            if m_start + mlen > pay_size:
                raise ValueError("Truncated bin container payload")
            val, end = mp_unpack(pay_pool[m_start : m_start + mlen], 0)
            if end != mlen:
                raise ValueError("Trailing bin container bytes")
        else:
            raise ValueError(f"Unknown bin value type: {val_type}")

        nodes.append((name, val, ch_start, ch_count, rec_flags))

    return nodes
