"""Shared read-only tree navigation, native projection, iterative DFS search,
and readable tree formatting helpers for Python VE Data and Asset.

Aligned with C++ ``Node<DerivedT>`` and ``cmd::search``.
"""

from __future__ import annotations

import json
from typing import Any, Callable, Dict, List, Optional, Sequence, Set, Tuple, TypeVar

N = TypeVar("N")


def node_root(node: Any) -> Any:
    cur = node
    while cur._parent is not None:
        cur = cur._parent
    return cur


def node_parent(node: Any, level: int = 1) -> Optional[Any]:
    if level < 0:
        return None
    cur: Optional[Any] = node
    for _ in range(level):
        if cur is None:
            return None
        cur = cur._parent
    return cur


def node_is_ancestor_of(ancestor: Any, other: Optional[Any]) -> bool:
    cur = other._parent if other is not None else None
    while cur is not None:
        if cur is ancestor:
            return True
        cur = cur._parent
    return False


def node_path(node: Any, ancestor: Optional[Any] = None, path_sep: str = "/") -> str:
    parts: List[str] = []
    cur: Optional[Any] = node
    while cur is not None and cur is not ancestor and cur._parent is not None:
        parts.append(cur._parent.key_of(cur))
        cur = cur._parent
    parts.reverse()
    return path_sep.join(parts)


def node_cd(node: Any, path: str, path_sep: str = "/", key_sep: str = "#") -> Optional[Any]:
    if not path or path == ".":
        return node
    cur: Optional[Any] = node_root(node) if path.startswith(path_sep) else node
    rel = path[len(path_sep) :] if path.startswith(path_sep) else path
    for seg in rel.split(path_sep):
        if not seg or seg == ".":
            continue
        if cur is None:
            return None
        if seg == "..":
            cur = cur._parent if cur._parent is not None else cur
        else:
            cur = cur._find_key(seg, key_sep)
    return cur


def node_repr(kind: str, node: Any) -> str:
    p = node.path()
    label = f"/{p}" if p else (node.name() or "/")
    val = format_value_preview(node.get())
    cnt = node.count()
    if cnt == 0:
        return f"{kind}({label}{f' = {val}' if val else ''})"
    preview = ", ".join(node.ls(0, 5))
    more = f", +{cnt - 5} more" if cnt > 5 else ""
    return f"{kind}({label}{f' = {val}' if val else ''}) [{cnt}: {preview}{more}]"


def native_value(value: Any) -> Any:
    return "<callable>" if callable(value) else value


def node_to_native(node: Any, depth: int = -1, auto_ignore: bool = True) -> Any:
    """Direct native projection for both Data and Asset (zero temporary Data allocation)."""
    def _leaf_value(truncated: bool) -> Any:
        val = native_value(node.get())
        if val is not None:
            if isinstance(val, dict) and not val:
                return {}
            if isinstance(val, list) and not val:
                return []
            return val
        if truncated and node.count() > 0:
            for c in node:
                nm = c.name()
                if auto_ignore and nm.startswith("_"):
                    continue
                return [] if nm == "" else {}
        cap_fn = getattr(node, "capacity", None)
        if cap_fn is not None:
            cc, nc = cap_fn()
            if nc >= 0:
                return {}
            if cc >= 0:
                return []
        return None

    if depth == 0 or node.count() == 0:
        return _leaf_value(depth == 0)

    visible = [c for c in node if not (auto_ignore and c.name().startswith("_"))]
    if not visible:
        return _leaf_value(False)

    next_depth = -1 if depth < 0 else depth - 1
    # First visible child anonymous => pure list (matches C++ JsonS / VarS)
    if visible[0].name() == "":
        return [node_to_native(c, next_depth, auto_ignore) for c in visible]

    out: Dict[str, Any] = {}
    self_val = native_value(node.get())
    if self_val is not None:
        out["_value"] = self_val
    seen: Set[str] = set()
    anon_tail: List[Any] = []
    for c in visible:
        nm = c.name()
        if not nm:
            anon_tail.append(node_to_native(c, next_depth, auto_ignore))
        elif nm not in seen:
            seen.add(nm)
            out[nm] = node_to_native(c, next_depth, auto_ignore)
    if anon_tail:
        out[""] = anon_tail
    return out


def _glob_match(pat: str, text: str) -> bool:
    p = 0
    t = 0
    star = -1
    ts = 0
    pn = len(pat)
    tn = len(text)
    while t < tn:
        if p < pn and (pat[p] == "?" or pat[p] == text[t]):
            p += 1
            t += 1
        elif p < pn and pat[p] == "*":
            star = p
            p += 1
            ts = t
        elif star != -1:
            p = star + 1
            ts += 1
            t = ts
        else:
            return False
    while p < pn and pat[p] == "*":
        p += 1
    return p == pn


def _stringify_search_value(val: Any) -> Optional[str]:
    val = native_value(val)
    if val is None:
        return None
    if isinstance(val, str):
        return val
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, (int, float)):
        return str(val)
    if isinstance(val, (bytes, bytearray, memoryview)):
        return f"<bytes({len(val)})>"
    try:
        return json.dumps(val, ensure_ascii=False)
    except Exception:
        return str(val)


def search_node_tree(
    start: N,
    get_name: Callable[[N], str],
    get_value: Callable[[N], Any],
    get_entries: Callable[[N], Sequence[Tuple[str, N]]],
    pattern: str,
    *,
    mode: str = "contains",
    target: str = "key",
    case_sensitive: bool = False,
    top: int = 100,
) -> List[str]:
    if not pattern:
        raise ValueError("pattern required")
    if top <= 0:
        raise ValueError("top must be > 0")
    if mode not in ("contains", "glob", "exact"):
        raise ValueError(f"unknown mode: {mode}")
    if target not in ("key", "value"):
        raise ValueError(f"unknown target: {target}")

    pat = pattern if case_sensitive else pattern.lower()

    def _match(raw: str) -> bool:
        hay = raw if case_sensitive else raw.lower()
        if mode == "contains":
            return pat in hay
        if mode == "exact":
            return hay == pat
        return _glob_match(pat, hay)

    out: List[str] = []
    # Stack frame: [entries, idx, prefix]
    stack: List[List[Any]] = [[get_entries(start), 0, ""]]

    while stack and len(out) < top:
        frame = stack[-1]
        entries, idx, prefix = frame
        if idx >= len(entries):
            stack.pop()
            continue
        key, child = entries[idx]
        frame[1] = idx + 1
        cur_path = f"{prefix}/{key}" if prefix else key

        hit = False
        if target == "key":
            hit = _match(get_name(child))
        else:
            s = _stringify_search_value(get_value(child))
            if s is not None:
                hit = _match(s)
        if hit:
            out.append(cur_path)
            if len(out) >= top:
                break

        sub_entries = get_entries(child)
        if sub_entries:
            stack.append([sub_entries, 0, cur_path])

    return out


def format_value_preview(val: Any) -> str:
    val = native_value(val)
    if val is None:
        return ""
    if isinstance(val, (bytes, bytearray, memoryview)):
        return f"<bytes({len(val)})>"
    if isinstance(val, str):
        s = val[:77] + "..." if len(val) > 80 else val
        return repr(s)
    s = repr(val)
    return s[:77] + "..." if len(s) > 80 else s


def format_tree_dump(
    root: N,
    root_label: str,
    get_value: Callable[[N], Any],
    get_count: Callable[[N], int],
    get_entries: Callable[[N], Sequence[Tuple[str, N]]],
    depth: int = -1,
    indent: int = 2,
) -> str:
    lines: List[str] = []
    root_val = format_value_preview(get_value(root))
    root_cnt = get_count(root)
    root_trunc = f"  … ({root_cnt} children)" if depth == 0 and root_cnt > 0 else ""
    lines.append(f"{root_label}{f' = {root_val}' if root_val else ''}{root_trunc}")
    if depth == 0 or root_cnt == 0:
        return "\n".join(lines)

    pad_unit = " " * max(0, indent - 1)

    def _walk(node: N, prefix: str, level: int) -> None:
        entries = get_entries(node)
        total = len(entries)
        for i, (key, child) in enumerate(entries):
            is_last = i == total - 1
            branch = f"{pad_unit}└─ " if is_last else f"{pad_unit}├─ "
            val_str = format_value_preview(get_value(child))
            ch_cnt = get_count(child)
            stop_here = 0 <= depth <= level
            trunc = f"  … ({ch_cnt} children)" if stop_here and ch_cnt > 0 else ""
            lines.append(f"{prefix}{branch}{key}{f' = {val_str}' if val_str else ''}{trunc}")
            if not stop_here and ch_cnt > 0:
                next_prefix = prefix + (f"{pad_unit}   " if is_last else f"{pad_unit}│  ")
                _walk(child, next_prefix, level + 1)

    _walk(root, "", 1)
    return "\n".join(lines)
