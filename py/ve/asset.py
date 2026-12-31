"""Pure Python VE Asset layer — immutable read-only tree shards and mount table.

Mirrors C++ ve::Asset BIN_HASH_THRESHOLD = 12 and unified VE bin v1 format:
  - Leaf nodes (0 children): zero dict (_named = None, _children = ()).
  - Small nodes (1..12 children): zero dict (_named = None), linear scan over tuple.
  - Large nodes (> 12 children): dict mapping name -> child Asset (or tuple on overlap).
  - Pure longest-prefix AssetMountTable matching C++ ``ve::asset`` (no virtual mount dirs).
  - Direct ``from_native`` / ``from_asset`` / ``to_native`` with zero temporary Data allocation.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional, Tuple, Union, overload

from .bin_format import BIN_HASH_THRESHOLD, BIN_NODE_DICT, BIN_NODE_LIST, decode_bin_records, encode_bin_tree
from .data import Data, KEY_SEP, PATH_SEP, parse_key, split_path, to_key
from .tree_util import (
    format_tree_dump,
    node_cd,
    node_is_ancestor_of,
    node_parent,
    node_path,
    node_repr,
    node_root,
    node_to_native,
    search_node_tree,
)

AssetNameSlot = Union["Asset", Tuple["Asset", ...]]
ASSET_HASH_THRESHOLD = BIN_HASH_THRESHOLD


class Asset:
    """Immutable read-only tree node matching the read surface of ve::Asset / ve::Data."""

    __slots__ = ("_name", "_value", "_flags", "_parent", "_children", "_named")

    def __init__(
        self,
        name: str,
        value: Any,
        children: Tuple["Asset", ...],
        parent: Optional["Asset"] = None,
        flags: int = 0,
    ) -> None:
        self._name: str = name
        self._value: Any = value
        self._parent: Optional[Asset] = parent
        self._children: Tuple[Asset, ...] = children
        node_flags = flags
        n = len(children)
        if n == 0:
            if node_flags & BIN_NODE_DICT:
                node_flags |= BIN_NODE_LIST
            self._flags: int = node_flags
            self._named: Optional[Dict[str, AssetNameSlot]] = None
            return
        node_flags |= BIN_NODE_LIST
        if n <= ASSET_HASH_THRESHOLD:
            for ch in children:
                ch._parent = self
                if ch._name:
                    node_flags |= BIN_NODE_DICT
            self._flags = node_flags
            self._named = None
            return
        idx: Dict[str, Any] = {}
        for ch in children:
            ch._parent = self
            nm = ch._name
            if nm:
                existing = idx.get(nm)
                if existing is None:
                    idx[nm] = ch
                elif type(existing) is list:
                    existing.append(ch)
                else:
                    idx[nm] = [existing, ch]
        for k, v in idx.items():
            if type(v) is list:
                idx[k] = tuple(v)
        if idx:
            node_flags |= BIN_NODE_DICT
        self._flags = node_flags
        self._named = idx if idx else None

    # --- factories ---

    @classmethod
    def from_data(cls, root: Data, *, auto_ignore: bool = False) -> "Asset":
        def _build(node: Data) -> Asset:
            ch = tuple(
                _build(c)
                for c in node
                if not (auto_ignore and c.name().startswith("_"))
            )
            cc, nc = node.capacity()
            flags = (BIN_NODE_LIST if (cc >= 0 or nc >= 0) else 0) | (BIN_NODE_DICT if nc >= 0 else 0)
            return cls(node.name(), node.get(), ch, flags=flags)

        return _build(root)

    @classmethod
    def from_asset(cls, root: "Asset", *, auto_ignore: bool = False) -> "Asset":
        def _build(node: Asset) -> Asset:
            ch = tuple(
                _build(c)
                for c in node._children
                if not (auto_ignore and c._name.startswith("_"))
            )
            return cls(node._name, node._value, ch, flags=node._flags)

        return _build(root)

    @classmethod
    def from_native(cls, obj: Any, name: str = "") -> "Asset":
        if isinstance(obj, dict):
            own_val: Any = None
            ch_list: List[Asset] = []
            for k, v in obj.items():
                ks = str(k)
                if ks == "_value":
                    own_val = v
                elif ks == "":
                    if isinstance(v, list):
                        for elem in v:
                            ch_list.append(cls.from_native(elem, ""))
                else:
                    ch_list.append(cls.from_native(v, ks))
            return cls(name, own_val, tuple(ch_list), flags=BIN_NODE_LIST | BIN_NODE_DICT)
        if isinstance(obj, list):
            ch_list = [cls.from_native(elem, "") for elem in obj]
            return cls(name, None, tuple(ch_list), flags=BIN_NODE_LIST)
        return cls(name, obj, ())

    @classmethod
    def from_bytes(cls, raw: Union[bytes, bytearray, memoryview]) -> "Asset":
        records = decode_bin_records(raw)
        if not records:
            return cls("", None, ())
        built: List[Optional[Asset]] = [None] * len(records)
        for idx in range(len(records) - 1, -1, -1):
            nm, val, ch_start, ch_count, rec_flags = records[idx]
            if ch_count > 0:
                ch = tuple(built[ci] for ci in range(ch_start, ch_start + ch_count))  # type: ignore[misc]
            else:
                ch = ()
            built[idx] = cls(nm, val, ch, flags=rec_flags)
        return built[0]  # type: ignore[return-value]

    @classmethod
    def open(cls, filepath: Union[str, Path]) -> "Asset":
        return cls.from_bytes(Path(filepath).read_bytes())

    def to_bytes(self, *, compress: bool = False, checksum: bool = False) -> bytes:
        return encode_bin_tree(
            self,
            lambda n: n._name,
            lambda n: n._value,
            lambda n: n._children,
            get_flags=lambda n: n._flags,
            auto_ignore=False,
            compress=compress,
            checksum=checksum,
        )

    def save(
        self,
        filepath: Union[str, Path],
        *,
        compress: bool = False,
        checksum: bool = False,
    ) -> None:
        Path(filepath).write_bytes(self.to_bytes(compress=compress, checksum=checksum))

    def to_data(self, depth: int = -1) -> Data:
        return Data(self._name).from_asset(self, depth=depth)

    # --- read-only navigation & value access ---

    def name(self) -> str:
        return self._name

    def root(self) -> "Asset":
        return node_root(self)

    def parent(self, level: int = 1) -> Optional["Asset"]:
        return node_parent(self, level)

    def is_ancestor_of(self, other: Optional["Asset"]) -> bool:
        return node_is_ancestor_of(self, other)

    def first(self) -> Optional["Asset"]:
        return self._children[0] if self._children else None

    def last(self) -> Optional["Asset"]:
        return self._children[-1] if self._children else None

    def sibling(self, offset: int) -> Optional["Asset"]:
        p = self._parent
        if p is None or not p._children:
            return None
        try:
            idx = p._children.index(self)
        except ValueError:
            return None
        target = idx + offset
        return p._children[target] if 0 <= target < len(p._children) else None

    def prev(self) -> Optional["Asset"]:
        return self.sibling(-1)

    def next(self) -> Optional["Asset"]:
        return self.sibling(1)

    def path(self, ancestor: Optional["Asset"] = None, path_sep: str = PATH_SEP) -> str:
        return node_path(self, ancestor, path_sep)

    def index_of(self, child: "Asset") -> int:
        try:
            return self._children.index(child)
        except ValueError:
            return -1

    def key_of(self, child: "Asset", key_sep: str = KEY_SEP) -> str:
        pos = self.index_of(child)
        if pos < 0:
            return ""
        nm = child._name
        if not nm:
            return to_key("", pos, key_sep)
        named = self._named
        if named is not None:
            slot = named.get(nm)
            if slot is None or type(slot) is Asset:
                return nm
            overlap = slot.index(child) if child in slot else 0
            return to_key(nm, overlap, key_sep)
        total = 0
        rank = 0
        for i, ch in enumerate(self._children):
            if ch._name == nm:
                if i == pos:
                    rank = total
                total += 1
        return nm if total <= 1 else to_key(nm, rank, key_sep)

    def capacity(self) -> Tuple[int, int]:
        n = len(self._children)
        cc = n if (n > 0 or (self._flags & (BIN_NODE_LIST | BIN_NODE_DICT))) else -1
        nc = len(self._named) if self._named is not None else (n if (self._flags & BIN_NODE_DICT) else -1)
        return cc, nc

    def count(self, name: Optional[str] = None) -> int:
        children = self._children
        if name is None:
            return len(children)
        if name == "" or self._named is None:
            return sum(1 for c in children if c._name == name)
        slot = self._named.get(name)
        if slot is None:
            return 0
        return 1 if type(slot) is Asset else len(slot)

    def size(self) -> int:
        return len(self._children)

    def empty(self) -> bool:
        return not self._children

    def child(self, key: Union[int, str], overlap: int = 0) -> Optional["Asset"]:
        children = self._children
        if not children:
            return None
        if isinstance(key, int) and not isinstance(key, bool):
            idx = key
            if idx < 0:
                idx += len(children)
            if 0 <= idx < len(children):
                return children[idx]
            return None
        if key == "":
            return self.child(overlap)
        if overlap < 0:
            return None
        named = self._named
        if named is not None:
            slot = named.get(key)
            if slot is None:
                return None
            if type(slot) is Asset:
                return slot if overlap == 0 else None
            if overlap < len(slot):
                return slot[overlap]
            return None
        if overlap == 0:
            for ch in children:
                if ch._name == key:
                    return ch
            return None
        seen = 0
        for ch in children:
            if ch._name == key:
                if seen == overlap:
                    return ch
                seen += 1
        return None

    @overload
    def children(self, name: str) -> List["Asset"]: ...

    @overload
    def children(self, offset: int = 0, limit: int = -1) -> List["Asset"]: ...

    def children(
        self,
        *args: Any,
        name: Optional[str] = None,
        offset: int = 0,
        limit: int = -1,
    ) -> List["Asset"]:
        children = self._children
        if not children:
            return []
        if args:
            if len(args) == 1 and isinstance(args[0], str):
                name = args[0]
            elif len(args) == 1:
                offset = args[0]
            elif len(args) == 2:
                offset, limit = args
            else:
                raise TypeError(f"children() takes 0 to 2 positional arguments ({len(args)} given)")
        if name is not None:
            if name == "" or self._named is None:
                return [c for c in children if c._name == name]
            slot = self._named.get(name)
            if slot is None:
                return []
            return [slot] if type(slot) is Asset else list(slot)
        if limit == 0:
            return []
        n = len(children)
        start = offset + n if offset < 0 else offset
        if start < 0 or start >= n:
            return []
        if limit < 0:
            return list(children[start:])
        return list(children[start : start + limit])

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Asset"]]:
        children = self._children
        if not children or limit == 0:
            return []
        n = len(children)
        start = offset + n if offset < 0 else offset
        if start < 0 or start >= n:
            return []
        end = n if limit < 0 else min(n, start + limit)
        seen: Dict[str, int] = {}
        out: List[Tuple[str, Asset]] = []
        for i in range(end):
            ch = children[i]
            nm = ch._name
            if nm:
                ov = seen.get(nm, 0)
                seen[nm] = ov + 1
                key = f"{nm}#{ov}" if self.count(nm) > 1 else nm
            else:
                key = f"#{i}"
            if i >= start:
                out.append((key, ch))
        return out

    def child_names(self) -> List[str]:
        seen = set()
        out: List[str] = []
        for ch in self._children:
            nm = ch._name
            if nm and nm not in seen:
                seen.add(nm)
                out.append(nm)
        return out

    def children_names(self) -> List[str]:
        return self.child_names()

    def ls(self, offset: int = 0, limit: int = -1) -> List[str]:
        return [k for k, _ in self.child_entries(offset, limit)]

    def keys(self, offset: int = 0, limit: int = -1) -> List[str]:
        return self.ls(offset, limit)

    def _find_key(self, key: str, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        if key_sep not in key:
            named = self._named
            if named is not None:
                slot = named.get(key)
                if slot is None:
                    return None
                return slot if type(slot) is Asset else slot[0]
            for ch in self._children:
                if ch._name == key:
                    return ch
            return None
        parsed = parse_key(key, key_sep)
        if parsed is None:
            return None
        name, idx = parsed
        return self.child(idx) if not name else self.child(name, idx)

    def find(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        if not path:
            return self
        cur: Asset = self
        for seg in path.split(path_sep):
            if not seg:
                continue
            if key_sep not in seg:
                named = cur._named
                if named is not None:
                    slot = named.get(seg)
                    if slot is None:
                        return None
                    cur = slot if type(slot) is Asset else slot[0]
                else:
                    for ch in cur._children:
                        if ch._name == seg:
                            cur = ch
                            break
                    else:
                        return None
            else:
                nxt = cur._find_key(seg, key_sep)
                if nxt is None:
                    return None
                cur = nxt
        return cur

    def at(
        self,
        path: Union[str, int],
        overlap: int = 0,
        path_sep: str = PATH_SEP,
        key_sep: str = KEY_SEP,
    ) -> Optional["Asset"]:
        if isinstance(path, int) and not isinstance(path, bool):
            return self.child(path)
        if overlap != 0:
            return self.child(path, overlap)
        return self.find(path, path_sep, key_sep)

    def has(self, target: Union[str, int, "Asset"], overlap: int = 0) -> bool:
        if isinstance(target, Asset):
            return self.index_of(target) >= 0
        if isinstance(target, int) and not isinstance(target, bool):
            return self.child(target) is not None
        if overlap != 0:
            return self.child(target, overlap) is not None
        return self._find_key(target) is not None

    def get(
        self,
        path: Optional[Union[str, int]] = None,
        default: Any = None,
        *,
        overlap: int = 0,
    ) -> Any:
        if path is None:
            return default if self._value is None else self._value
        if isinstance(path, int) and not isinstance(path, bool):
            ch = self.child(path)
        elif overlap != 0:
            ch = self.child(path, overlap)
        else:
            ch = self.find(path)
        if ch is None or ch._value is None:
            return default
        return ch.get()

    def to_native(self, depth: int = -1, auto_ignore: bool = True) -> Any:
        return node_to_native(self, depth, auto_ignore)

    # --- search & debug / REPL navigation ---

    def search(
        self,
        pattern: str,
        *,
        mode: str = "contains",
        target: str = "key",
        case_sensitive: bool = False,
        top: int = 100,
    ) -> List[str]:
        return search_node_tree(
            self,
            lambda n: n._name,
            lambda n: n.get(),
            lambda n: n.child_entries(),
            pattern,
            mode=mode,
            target=target,
            case_sensitive=case_sensitive,
            top=top,
        )

    def dump(self, depth: int = -1, indent: int = 2) -> str:
        root_label = self._parent.key_of(self) if self._parent is not None else (self._name or "/")
        return format_tree_dump(
            self,
            root_label,
            lambda n: n.get(),
            lambda n: n.count(),
            lambda n: n.child_entries(),
            depth,
            indent,
        )

    def tree(self, depth: int = -1, indent: int = 2) -> str:
        return self.dump(depth, indent)

    def pwd(self) -> str:
        return self.path()

    def cd(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        return node_cd(self, path, path_sep, key_sep)

    def up(self, levels: int = 1) -> Optional["Asset"]:
        return self if levels <= 0 else self.parent(levels)

    def __iter__(self) -> Iterator["Asset"]:
        return iter(self._children)

    def __len__(self) -> int:
        return len(self._children)

    def __getitem__(self, key: Union[int, str]) -> Optional["Asset"]:
        if isinstance(key, int):
            return self.child(key)
        return self._find_key(key)

    def __repr__(self) -> str:
        return node_repr("Asset", self)

    def __str__(self) -> str:
        return self.dump(depth=2)


class AssetMountTable:
    """Global read-only Asset mount table with pure longest-prefix lookup (aligned with C++ ve::asset)."""

    def __init__(self) -> None:
        self._mounts: Dict[str, Asset] = {}

    @staticmethod
    def _norm(path: str) -> str:
        return "/".join(split_path(path))

    def mount(self, mount_path: str, shard: Asset) -> bool:
        norm = self._norm(mount_path)
        self._mounts[norm] = shard
        return True

    def unmount(self, mount_path: str) -> bool:
        norm = self._norm(mount_path)
        if norm not in self._mounts:
            return False
        del self._mounts[norm]
        return True

    def unmount_all(self) -> None:
        self._mounts.clear()

    def mounted(self, mount_path: str) -> bool:
        return self._norm(mount_path) in self._mounts

    def mounts(self) -> List[str]:
        return list(self._mounts.keys())

    def find(self, path: str = "", path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional[Asset]:
        norm = "/".join(split_path(path, path_sep))
        best_prefix: Optional[str] = None
        best_rel = ""
        for prefix in self._mounts:
            if prefix == "":
                if best_prefix is None:
                    best_prefix = ""
                    best_rel = norm
            elif norm == prefix:
                best_prefix = prefix
                best_rel = ""
                break
            elif norm.startswith(prefix + "/"):
                if best_prefix is None or len(prefix) > len(best_prefix):
                    best_prefix = prefix
                    best_rel = norm[len(prefix) + 1 :]
        if best_prefix is None:
            return None
        shard = self._mounts[best_prefix]
        return shard if not best_rel else shard.find(best_rel, "/", key_sep)


asset = AssetMountTable()


def a(path: str = "") -> Optional[Asset]:
    """Global read-only Asset lookup (longest-prefix mount match), symmetric with ve::a(path)."""
    return asset.find(path)
