"""Command handlers live on Data nodes. Mounted Assets supply default instructions."""

from __future__ import annotations

import inspect
from dataclasses import dataclass
from typing import Any, Awaitable, Callable, Dict, Iterator, List, Optional, Set, Tuple, Union

from .asset import Asset, AssetMountTable, asset as global_asset
from .data import COPY_STRICT, Data, data as global_data

CMD_SEP = "."
_CMD_ROOT = "ve/factory/cmd"
_REMOTE_ROOT = f"{_CMD_ROOT}/_remote"


@dataclass
class Result:
    code: int = 0
    message: str = ""
    data: Any = None

    SUCCESS = 0
    FAILED = -1
    ACCEPTED = 1

    def is_success(self) -> bool:
        return self.code == self.SUCCESS

    def is_error(self) -> bool:
        return self.code < 0

    def is_accepted(self) -> bool:
        return self.code > 0

    def __bool__(self) -> bool:
        return self.is_success()

    @classmethod
    def ok(cls, data: Any = None, message: str = "") -> "Result":
        return cls(cls.SUCCESS, message, data)

    @classmethod
    def fail(
        cls,
        message: str = "",
        code: int = FAILED,
        data: Any = None,
    ) -> "Result":
        c = code if isinstance(code, int) and not isinstance(code, bool) and code < 0 else cls.FAILED
        return cls(c, message, data)

    @classmethod
    def accept(
        cls,
        message: str = "",
        code: int = ACCEPTED,
        data: Any = None,
    ) -> "Result":
        c = code if isinstance(code, int) and not isinstance(code, bool) and code > 0 else cls.ACCEPTED
        return cls(c, message, data)

    def to_dict(self) -> Dict[str, Any]:
        out: Dict[str, Any] = {"code": self.code}
        if self.message:
            out["message"] = self.message
        if self.data is not None:
            out["data"] = self.data
        return out


def _py_type_to_json_type(annotation: Any) -> Dict[str, Any]:
    if annotation is inspect._empty or annotation is Any:
        return {}
    if isinstance(annotation, str):
        norm = annotation.strip()
        if norm in ("bool",):
            return {"type": "boolean"}
        if norm in ("int",):
            return {"type": "integer"}
        if norm in ("float",):
            return {"type": "number"}
        if norm in ("str",):
            return {"type": "string"}
        if norm == "list" or norm.startswith(("list[", "List[")):
            return {"type": "array"}
        if norm == "dict" or norm.startswith(("dict[", "Dict[")):
            return {"type": "object"}
        return {}
    if annotation is bool:
        return {"type": "boolean"}
    if annotation is int:
        return {"type": "integer"}
    if annotation is float:
        return {"type": "number"}
    if annotation is str:
        return {"type": "string"}
    if annotation is list or getattr(annotation, "__origin__", None) is list:
        return {"type": "array"}
    if annotation is dict or getattr(annotation, "__origin__", None) is dict:
        return {"type": "object"}
    return {}


def _infer_input_schema(fn: Callable[..., Any]) -> Dict[str, Any]:
    sig = inspect.signature(fn)
    props: Dict[str, Any] = {}
    required: List[str] = []
    for name, param in sig.parameters.items():
        if param.kind in (inspect.Parameter.VAR_POSITIONAL, inspect.Parameter.VAR_KEYWORD):
            continue
        prop = _py_type_to_json_type(param.annotation)
        if param.default is not inspect._empty:
            prop["default"] = param.default
        else:
            required.append(name)
        props[name] = prop
    return {"type": "object", "properties": props, "required": required}


def _key_to_path(key: str) -> str:
    return "/".join(seg for seg in key.replace(CMD_SEP, "/").split("/") if seg)


def _resolve_asset_schema(
    schema_node: Optional[Asset],
    shard_root: Optional[Asset],
    depth: int = 8,
) -> Optional[Asset]:
    if schema_node is None or depth <= 0:
        return schema_node
    if schema_node.find("properties") is not None:
        return schema_node
    ref = schema_node.get("$ref")
    if not isinstance(ref, str) or not ref.startswith("#/") or shard_root is None:
        return schema_node
    target = shard_root.find(ref[2:])
    if target is None:
        return schema_node
    return _resolve_asset_schema(target, shard_root, depth - 1)


def _collect_local_refs(node: Any, queue: List[str], seen: Set[str]) -> None:
    if isinstance(node, list):
        for item in node:
            _collect_local_refs(item, queue, seen)
        return
    if not isinstance(node, dict):
        return
    ref = node.get("$ref")
    if isinstance(ref, str) and ref.startswith("#/") and len(ref) > 2:
        p = ref[2:]
        if p not in seen:
            seen.add(p)
            queue.append(p)
    for k, v in node.items():
        if k != "$ref":
            _collect_local_refs(v, queue, seen)


def _set_nested_path(target: Dict[str, Any], path: str, value: Any) -> None:
    parts = [seg for seg in path.split("/") if seg]
    if not parts:
        return
    cur = target
    for seg in parts[:-1]:
        nxt = cur.get(seg)
        if not isinstance(nxt, dict):
            nxt = {}
            cur[seg] = nxt
        cur = nxt
    cur[parts[-1]] = value


def _write_instruction(
    node: Data,
    description: Optional[str],
    usage: Optional[str],
    input_schema: Optional[Dict[str, Any]],
    output_schema: Optional[Dict[str, Any]],
) -> None:
    if description is not None:
        node.update("_instruction/description", description)
    if usage is not None:
        node.update("_instruction/usage", usage)
    if input_schema is not None:
        node.at("_instruction/input_schema").from_native(input_schema, COPY_STRICT)
    if output_schema is not None:
        node.at("_instruction/output_schema").from_native(output_schema, COPY_STRICT)


def _command_keys(root: Data, prefix: str = "") -> Iterator[str]:
    for segment, node in root.child_entries():
        name = node.name()
        if not prefix and name == "_remote":
            continue
        if name in ("_instruction", "_loop"):
            continue
        if CMD_SEP in segment:
            continue
        key = prefix + segment
        if callable(node.get()):
            yield key
        if not node.empty():
            yield from _command_keys(node, key + CMD_SEP)


CommandParams = Union[Dict[str, Any], List[Any]]
_RemoteRunner = Callable[[str, CommandParams], Awaitable[Result]]


class CommandRegistry:
    """Command registry backed by immutable Asset instructions + mutable Data overlay."""

    def __init__(
        self,
        root_getter: Callable[[], Data] = global_data.root,
        assets: AssetMountTable = global_asset,
    ) -> None:
        self._root_getter = root_getter
        self._assets = assets

    def root(self) -> Data:
        return self._root_getter()

    def asset_path(self, key: str = "") -> str:
        path = _key_to_path(key)
        return f"{_CMD_ROOT}/{path}" if path else _CMD_ROOT

    def mount(self, pack_or_key: Union[Asset, str], pack: Optional[Asset] = None) -> bool:
        if isinstance(pack_or_key, Asset):
            return self._assets.mount(self.asset_path(), pack_or_key)
        if pack is None:
            return False
        return self._assets.mount(self.asset_path(pack_or_key), pack)

    def unmount(self, key: str = "") -> bool:
        return self._assets.unmount(self.asset_path(key))

    def _read_asset_instruction(self, key: str) -> Optional[Dict[str, Any]]:
        instr = self._assets.find(f"{self.asset_path(key)}/instruction")
        if instr is None:
            return None
        shard_root = instr.root()
        raw = instr.to_native(-1, False)
        out: Dict[str, Any] = dict(raw) if isinstance(raw, dict) else {}

        for slot in ("input_schema", "output_schema"):
            slot_node = instr.find(slot)
            if slot_node is not None:
                resolved = _resolve_asset_schema(slot_node, shard_root)
                if resolved is not None:
                    out[slot] = resolved.to_native(-1, False)

        queue: List[str] = []
        seen: Set[str] = set()
        _collect_local_refs(out.get("input_schema"), queue, seen)
        _collect_local_refs(out.get("output_schema"), queue, seen)
        i = 0
        while i < len(queue):
            p = queue[i]
            i += 1
            target = shard_root.find(p)
            if target is None:
                continue
            val = target.to_native(-1, False)
            _set_nested_path(out, p, val)
            _collect_local_refs(val, queue, seen)
        return out

    def reg(
        self,
        key: str,
        fn: Optional[Callable[..., Any]] = None,
        *,
        desc: Optional[str] = None,
        description: Optional[str] = None,
        usage: Optional[str] = None,
        input_schema: Optional[Dict[str, Any]] = None,
        output_schema: Optional[Dict[str, Any]] = None,
        raw: bool = False,
    ) -> Any:
        def _attach(func: Callable[..., Any]) -> Callable[..., Any]:
            node = self.root().at(_CMD_ROOT).at(_key_to_path(key))
            if callable(node.get()):
                node.erase("_instruction")
            if raw:
                node.set("_raw", True)
            else:
                node.erase("_raw")
            desc_text = description if description is not None else desc
            _write_instruction(node, desc_text or None, usage or None, input_schema, output_schema)
            node.set(func)
            return func

        return _attach(fn) if fn is not None else _attach

    def update(
        self,
        key: str,
        fn: Optional[Callable[..., Any]] = None,
        *,
        desc: Optional[str] = None,
        description: Optional[str] = None,
        usage: Optional[str] = None,
        input_schema: Optional[Dict[str, Any]] = None,
        output_schema: Optional[Dict[str, Any]] = None,
        raw: Optional[bool] = None,
    ) -> bool:
        entry = self._resolve(key, local_only=True)
        if entry is None:
            if fn is None:
                return False
            self.reg(key, fn, desc=desc, description=description, usage=usage,
                     input_schema=input_schema, output_schema=output_schema, raw=bool(raw))
            return True
        node, _ = entry
        if raw:
            node.set("_raw", True)
        elif raw is False:
            node.erase("_raw")
        desc_text = description if description is not None else desc
        _write_instruction(node, desc_text, usage, input_schema, output_schema)
        if fn is not None:
            node.set(fn)
        return True

    def unreg(self, key: str) -> bool:
        entry = self._resolve(key, local_only=True)
        if entry is None:
            return False
        node, _ = entry
        node.erase("_raw")
        node.erase("_instruction")
        node.set(None)
        self._prune(node)
        return True

    def _prune(self, node: Data) -> None:
        root = self.root().find(_CMD_ROOT)
        while node is not root and node.empty() and node.get() is None:
            parent = node.parent()
            parent.take(node)
            node = parent

    def _peer(self, origin: str) -> Data:
        peers = self.root().at(_REMOTE_ROOT)
        peer = peers.child(origin)
        return peer if peer is not None else peers.append(origin)

    def _reg_remote(self, meta: Dict[str, Any], origin: str, runner: _RemoteRunner) -> None:
        node = self._peer(origin).at(_key_to_path(meta["name"]))
        node.erase("_instruction")
        _write_instruction(node, meta.get("description"), meta.get("usage"),
                           meta.get("input_schema"), meta.get("output_schema"))
        node.set(runner)

    def _set_remote_fallback(self, origin: str, runner: _RemoteRunner) -> None:
        self._peer(origin).set(runner)

    def _clear_remote_origin(self, origin: str) -> None:
        peers = self.root().find(_REMOTE_ROOT)
        if peers is not None:
            peers.take(origin)

    def _resolve(self, key: str, local_only: bool = False) -> Optional[Tuple[Data, str]]:
        root = self.root().find(_CMD_ROOT)
        path = _key_to_path(key)
        if root is None or not path:
            return None
        peers = root.child("_remote")
        local = root.find(path)
        if local is not None and callable(local.get()) and (peers is None or not peers.is_ancestor_of(local)):
            return local, "local"
        if not local_only and peers is not None:
            for peer in peers:
                node = peer.find(path)
                if node is not None and callable(node.get()):
                    return node, peer.name()
        return None

    def _list_meta(self, local_only: bool = False) -> List[Dict[str, Any]]:
        return [self.describe(key) for key in self.keys(local_only=local_only)]

    def has(self, key: str, local_only: bool = False) -> bool:
        return self._resolve(key, local_only) is not None

    def keys(self, prefix: str = "", local_only: bool = False) -> List[str]:
        root = self.root().find(_CMD_ROOT)
        if root is None:
            return []
        keys = dict.fromkeys(_command_keys(root))
        peers = root.child("_remote")
        if not local_only and peers is not None:
            for peer in peers:
                for key in _command_keys(peer):
                    keys[key] = None
        return [key for key in keys if key.startswith(prefix)]

    def describe(self, key: str, local_only: bool = False) -> Optional[Dict[str, Any]]:
        entry = self._resolve(key, local_only)
        if entry is None:
            return None
        node, origin = entry

        asset = self._read_asset_instruction(key) or {}
        instruction = node.child("_instruction")

        def field(name: str) -> Any:
            child = instruction.child(name) if instruction is not None else None
            return child.to_native() if child is not None else asset.get(name)

        fn = node.get()
        description = field("description")
        if not isinstance(description, str):
            doc = inspect.getdoc(fn) if origin == "local" else None
            description = doc.splitlines()[0] if doc else ""
        input_schema = field("input_schema")
        if not isinstance(input_schema, dict):
            if origin == "local" and not node.get("_raw"):
                input_schema = _infer_input_schema(fn)
            else:
                input_schema = {"type": "object", "properties": {}}
        output_schema = field("output_schema")
        out = {
            "name": key,
            "description": description,
            "input_schema": input_schema,
            "output_schema": output_schema if isinstance(output_schema, dict) else {"type": "object"},
            "origin": origin,
        }
        usage = field("usage")
        if isinstance(usage, str) and usage:
            out["usage"] = usage
        definitions = field("definitions")
        if isinstance(definitions, dict):
            out["definitions"] = definitions
        return out

    def clear(self) -> None:
        self.root().erase(_CMD_ROOT)

    async def run_local(self, key: str, params: Optional[CommandParams] = None, **kwargs: Any) -> Result:
        return await self._run(key, params, kwargs, local_only=True)

    async def run(self, key: str, params: Optional[CommandParams] = None, **kwargs: Any) -> Result:
        return await self._run(key, params, kwargs, local_only=False)

    async def _run(
        self, key: str, params: Optional[CommandParams], kwargs: Dict[str, Any], local_only: bool
    ) -> Result:
        if isinstance(params, list) and kwargs:
            return Result.fail("cannot mix positional and named params", -2)
        merged = params if isinstance(params, list) else {**(params or {}), **kwargs}

        local = self._resolve(key, local_only=True)
        if local is not None:
            return await self._run_local(local[0], merged)
        result = Result.fail(f"command not found: {key}", -3)
        if local_only:
            return result

        peers = self.root().find(_REMOTE_ROOT)
        if peers is None:
            return result
        path = _key_to_path(key)
        runners = []
        fallbacks = []
        for peer in peers:
            runner = peer.get(path)
            if callable(runner):
                runners.append(runner)
            elif callable(peer.get()):
                fallbacks.append(peer.get())
        for runner in runners + fallbacks:
            result = await runner(key, merged)
            if result.code != -3:
                break
        return result

    async def batch(
        self,
        items: List[Union[Dict[str, Any], Tuple[str, Optional[CommandParams]]]],
    ) -> List[Result]:
        results: List[Result] = []
        for item in items:
            if isinstance(item, tuple):
                k = item[0]
                p = item[1] if len(item) > 1 and item[1] is not None else {}
            else:
                k = str(item.get("cmd", ""))
                p = item.get("params", {})
            results.append(await self.run(k, p))
        return results

    async def _run_local(self, node: Data, params: CommandParams) -> Result:
        fn = node.get()
        try:
            if node.get("_raw"):
                ctx = Data("_ctx")
                in_d = Data("_in")
                in_d.from_native(params)
                out_d = Data("_out")
                ret = fn(ctx, in_d, out_d)
                if inspect.isawaitable(ret):
                    ret = await ret
                if isinstance(ret, Result):
                    if ret.data is None and (out_d.get() is not None or out_d.count() > 0):
                        ret.data = out_d.to_native()
                    return ret
                return Result.ok(out_d.to_native() if ret is None else ret)

            if isinstance(params, list):
                ret = fn(*params)
            elif not params:
                ret = fn()
            else:
                signature = inspect.signature(fn).parameters
                if not any(p.kind == inspect.Parameter.VAR_KEYWORD for p in signature.values()):
                    params = {k: v for k, v in params.items() if k in signature}
                ret = fn(**params)
            if inspect.isawaitable(ret):
                ret = await ret
            if isinstance(ret, Result):
                return ret
            return Result.ok(ret)
        except Exception as exc:
            return Result.fail(str(exc))


class _VersionNamespace:
    """Named version registry stored under ``ve/factory/version/<key>`` (aligned with C++ ``ve::version``)."""

    @staticmethod
    def reg(key: str, ver: int, root_getter: Callable[[], Data] = global_data.root) -> None:
        root_getter().at(f"ve/factory/version/{_key_to_path(key)}").set(int(ver))

    @staticmethod
    def number(key: str, root_getter: Callable[[], Data] = global_data.root) -> int:
        node = root_getter().find(f"ve/factory/version/{_key_to_path(key)}")
        v = node.get() if node is not None else None
        return int(v) if isinstance(v, int) and not isinstance(v, bool) else 0

    @classmethod
    def check(cls, key: str, min_api: int, root_getter: Callable[[], Data] = global_data.root) -> bool:
        return cls.number(key, root_getter) >= min_api


version = _VersionNamespace()
command = CommandRegistry()
cmd = command


def register_builtins(registry: CommandRegistry = command) -> None:
    """Register service commands without replacing existing local handlers."""
    if registry.has("search", local_only=True):
        return

    @registry.reg("search", description="Search the data tree")
    def search(*args: Any, **params: Any) -> Result:
        if args:
            return Result.fail("search requires named params", -2)
        pattern = str(params.get("pattern", ""))
        root_path = str(params.get("root", ""))
        base_root = registry.root()
        start_node = base_root if not root_path else base_root.find(root_path)
        if start_node is None:
            return Result.fail(f"not found: {root_path}", -3)
        try:
            matches = start_node.search(
                pattern,
                mode=str(params.get("mode", "contains")),
                target=str(params.get("target", "key")),
                case_sensitive=bool(params.get("case_sensitive", params.get("caseSensitive", False))),
                top=int(params.get("top", 100)),
            )
            return Result.ok({"matches": matches, "count": len(matches)})
        except ValueError as exc:
            return Result.fail(str(exc), -2)
