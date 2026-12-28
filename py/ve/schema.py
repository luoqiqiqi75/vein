"""Independent VE Schema layer for cross-language serialization (C++ / Python / JS).

Aligned with C++ cpp/include/ve/core/schema.h:
  - schema.from_data(fmt, node, **opts)
  - schema.from_asset(fmt, node, **opts)
  - schema.from_node(fmt, node, **opts)
  - schema.to_data(fmt, node, raw, copy_flags=COPY_DEFAULT)
  - schema.to_asset(fmt, raw)
  - schema.register(name, format_handler)

Built-in formats (zero third-party dependencies):
  - "json" : aligns with C++ schema::JsonS
  - "bin"  : byte-for-byte unified with C++ schema::BinS and ve::Asset
             (VEBN v1 flat indexed binary tree, optional transparent RFC 1952 GZIP)
  - "xml"  : aligns with C++ schema::XmlS (`@attr` children <-> XML attributes, value <-> text)
  - "md"   : aligns with C++ schema::MdS (ATX headings <-> child hierarchy, `_title` / `_level`)
"""

from __future__ import annotations

import json
from typing import Any, Dict, List, Optional, Protocol, Union

from .asset import Asset
from .bin_format import decode_bin_records, encode_bin_tree
from .data import COPY_DEFAULT, Data
from .text_formats import export_md_tree, export_xml_tree, import_md_tree, import_xml_tree


def _bin_encode_val(node: Union[Data, Asset], auto_ignore: bool) -> Any:
    val = node.get()
    if val is not None or not isinstance(node, Data):
        return val
    for c in node:
        if auto_ignore and c.name().startswith("_"):
            continue
        return None
    cc, nc = node.capacity()
    if nc >= 0:
        return {}
    if cc >= 0:
        return []
    return None


class SchemaFormat(Protocol):
    def from_data(self, node: Data, **opts: Any) -> Any: ...
    def to_data(self, node: Data, raw: Any, copy_flags: int = COPY_DEFAULT) -> bool: ...


class _JsonFormat:
    def _from_node(
        self,
        node: Union[Data, Asset],
        *,
        indent: Optional[int] = 2,
        depth: int = -1,
        auto_ignore: bool = True,
    ) -> str:
        val = node.to_native(depth=depth, auto_ignore=auto_ignore)
        if indent is None or indent <= 0:
            return json.dumps(val, ensure_ascii=False, separators=(",", ":"))
        return json.dumps(val, ensure_ascii=False, indent=indent)

    def from_data(
        self,
        node: Data,
        *,
        indent: Optional[int] = 2,
        depth: int = -1,
        auto_ignore: bool = True,
    ) -> str:
        return self._from_node(node, indent=indent, depth=depth, auto_ignore=auto_ignore)

    def from_asset(
        self,
        node: Asset,
        *,
        indent: Optional[int] = 2,
        depth: int = -1,
        auto_ignore: bool = True,
    ) -> str:
        return self._from_node(node, indent=indent, depth=depth, auto_ignore=auto_ignore)

    def to_data(self, node: Data, raw: Union[str, bytes], copy_flags: int = COPY_DEFAULT) -> bool:
        try:
            text = raw.decode("utf-8") if isinstance(raw, (bytes, bytearray)) else raw
            parsed = json.loads(text)
            node.from_native(parsed, copy_flags)
            return True
        except Exception:
            return False

    def to_asset(self, raw: Union[str, bytes]) -> Optional[Asset]:
        try:
            text = raw.decode("utf-8") if isinstance(raw, (bytes, bytearray)) else raw
            parsed = json.loads(text)
            return Asset.from_native(parsed)
        except Exception:
            return None


class _BinFormat:
    """Unified VEBN v1 binary schema shared by C++ BinS/Asset, Python, and JS (optional GZIP)."""

    def _from_node(
        self,
        node: Union[Data, Asset],
        *,
        auto_ignore: bool = True,
        compress: bool = False,
        checksum: bool = False,
    ) -> bytes:
        return encode_bin_tree(
            node,
            lambda n: n.name(),
            lambda n: _bin_encode_val(n, auto_ignore),
            lambda n: n.children(),
            auto_ignore=auto_ignore,
            compress=compress,
            checksum=checksum,
        )

    def from_data(
        self,
        node: Data,
        *,
        auto_ignore: bool = True,
        compress: bool = False,
        checksum: bool = False,
    ) -> bytes:
        return self._from_node(node, auto_ignore=auto_ignore, compress=compress, checksum=checksum)

    def from_asset(
        self,
        node: Asset,
        *,
        auto_ignore: bool = False,
        compress: bool = False,
        checksum: bool = False,
    ) -> bytes:
        return self._from_node(node, auto_ignore=auto_ignore, compress=compress, checksum=checksum)

    def to_data(
        self,
        node: Data,
        raw: Union[bytes, bytearray, memoryview],
        copy_flags: int = COPY_DEFAULT,
    ) -> bool:
        try:
            records = decode_bin_records(raw)
        except ValueError:
            return False
        if not records:
            return False

        # Bottom-up construction from BFS table (zero recursion)
        built: List[Optional[Data]] = [None] * len(records)
        for idx in range(len(records) - 1, -1, -1):
            nm, val, ch_start, ch_count = records[idx]
            cur = Data(nm)
            if ch_count == 0 and isinstance(val, dict) and not val:
                cur.reserve(0, 0)
                val = None
            elif ch_count == 0 and isinstance(val, list) and not val:
                cur.reserve(0)
                val = None
            if val is not None:
                cur.set(val)
            if ch_count > 0:
                ch_list = [
                    built[ci]
                    for ci in range(ch_start, ch_start + ch_count)
                    if built[ci] is not None
                ]
                cur.insert(ch_list)  # type: ignore[arg-type]
            built[idx] = cur

        root_tmp = built[0]
        if root_tmp is None:
            return False
        node.copy(root_tmp, copy_flags)
        return True

    def to_asset(self, raw: Union[bytes, bytearray, memoryview]) -> Optional[Asset]:
        try:
            return Asset.from_bytes(raw)
        except Exception:
            return None


class _XmlFormat:
    def from_data(
        self,
        node: Data,
        *,
        indent: int = 2,
        auto_ignore: bool = True,
        newline: str = "\n",
        tail: str = "\n",
        depth: int = -1,
    ) -> str:
        return export_xml_tree(
            node,
            indent=indent,
            auto_ignore=auto_ignore,
            newline=newline,
            tail=tail,
            depth=depth,
        )

    def from_asset(
        self,
        node: Asset,
        *,
        indent: int = 2,
        auto_ignore: bool = True,
        newline: str = "\n",
        tail: str = "\n",
        depth: int = -1,
    ) -> str:
        return export_xml_tree(
            node,
            indent=indent,
            auto_ignore=auto_ignore,
            newline=newline,
            tail=tail,
            depth=depth,
        )

    def to_data(self, node: Data, raw: Union[str, bytes], copy_flags: int = COPY_DEFAULT) -> bool:
        text = raw.decode("utf-8") if isinstance(raw, (bytes, bytearray)) else str(raw)
        return import_xml_tree(node, text, copy_flags)

    def to_asset(self, raw: Union[str, bytes]) -> Optional[Asset]:
        tmp = Data("")
        if not self.to_data(tmp, raw):
            return None
        return Asset.from_data(tmp)


class _MdFormat:
    def from_data(
        self,
        node: Data,
        *,
        auto_ignore: bool = True,
        depth: int = -1,
    ) -> str:
        return export_md_tree(node, auto_ignore=auto_ignore, depth=depth)

    def from_asset(
        self,
        node: Asset,
        *,
        auto_ignore: bool = True,
        depth: int = -1,
    ) -> str:
        return export_md_tree(node, auto_ignore=auto_ignore, depth=depth)

    def to_data(self, node: Data, raw: Union[str, bytes], copy_flags: int = COPY_DEFAULT) -> bool:
        text = raw.decode("utf-8") if isinstance(raw, (bytes, bytearray)) else str(raw)
        return import_md_tree(node, text, copy_flags)

    def to_asset(self, raw: Union[str, bytes]) -> Optional[Asset]:
        tmp = Data("")
        if not self.to_data(tmp, raw):
            return None
        return Asset.from_data(tmp)


class SchemaRegistry:
    def __init__(self) -> None:
        self._formats: Dict[str, Any] = {}
        self.register("json", _JsonFormat())
        self.register("bin", _BinFormat())
        self.register("xml", _XmlFormat())
        self.register("md", _MdFormat())

    def register(self, name: str, fmt: SchemaFormat) -> None:
        self._formats[name.lower()] = fmt

    def has(self, name: str) -> bool:
        return name.lower() in self._formats

    def formats(self) -> List[str]:
        return sorted(self._formats.keys())

    def from_data(self, name: str, node: Data, **opts: Any) -> Any:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        return fmt.from_data(node, **opts)

    def from_asset(self, name: str, node: Asset, **opts: Any) -> Any:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        fn = getattr(fmt, "from_asset", None)
        if fn is not None:
            return fn(node, **opts)
        return fmt.from_data(node.to_data(), **opts)

    def from_node(self, name: str, node: Union[Data, Asset], **opts: Any) -> Any:
        if isinstance(node, Asset):
            return self.from_asset(name, node, **opts)
        return self.from_data(name, node, **opts)

    def to_data(self, name: str, node: Data, raw: Any, copy_flags: int = COPY_DEFAULT) -> bool:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        return fmt.to_data(node, raw, copy_flags)

    def to_asset(self, name: str, raw: Any) -> Optional[Asset]:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        fn = getattr(fmt, "to_asset", None)
        if fn is not None:
            return fn(raw)
        tmp = Data("")
        if not fmt.to_data(tmp, raw):
            return None
        return Asset.from_data(tmp)


schema = SchemaRegistry()
