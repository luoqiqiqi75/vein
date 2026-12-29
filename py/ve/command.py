"""Pure Python VE Command & Version Factory layer — aligned with C++ ``ve/factory/*``:
  - Static command instructions live in immutable Asset shards under ``asset:/ve/factory/cmd/...``
    (mounted via ``cmd.mount(pack)`` / ``cmd.mount(key, pack)``).
  - Ad-hoc metadata passed to ``reg``/``update`` or edited live lives on ``Data``
    (``d("ve/factory/cmd/<path>/instruction/...")``) and overlays on top of Asset.
  - ``unreg`` cleans Data only and never mutates Asset.
  - Registered versions live on ``d("ve/factory/version/<path>")``.
"""

from __future__ import annotations

import inspect
from dataclasses import dataclass, field
from typing import Any, Awaitable, Callable, Dict, FrozenSet, List, Optional, Set, Tuple, Union

from .asset import Asset, AssetMountTable, asset as global_asset
from .data import COPY_STRICT, Data, batch, data as global_data

CMD_SEP = "."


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


def _analyze_fn(fn: Callable[..., Any]) -> Tuple[Optional[FrozenSet[str]], bool]:
    sig = inspect.signature(fn)
    has_var_kw = any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values())
    param_names = None if has_var_kw else frozenset(sig.parameters.keys())
    return param_names, inspect.iscoroutinefunction(fn)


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


@dataclass
class _LocalEntry:
    name: str
    fn: Callable[..., Any]
    raw: bool = False
    param_names: Optional[FrozenSet[str]] = field(default=None, repr=False)
    is_async: bool = field(default=False, repr=False)
    docstring: str = ""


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
        self._local: Dict[str, _LocalEntry] = {}
        self._remote: Dict[str, Dict[str, Tuple[Dict[str, Any], _RemoteRunner]]] = {}
        self._fallbacks: Dict[str, _RemoteRunner] = {}

    def root(self) -> Data:
        return self._root_getter()

    # --- Immutable Asset instruction namespace (`asset:/ve/factory/cmd/...`) ---

    def asset_path(self, key: str = "") -> str:
        if not key:
            return "ve/factory/cmd"
        sub = _key_to_path(key)
        return f"ve/factory/cmd/{sub}" if sub else "ve/factory/cmd"

    def mount(self, pack_or_key: Union[Asset, str], pack: Optional[Asset] = None) -> bool:
        if isinstance(pack_or_key, Asset):
            return self._assets.mount(self.asset_path(), pack_or_key)
        if pack is None:
            return False
        return self._assets.mount(self.asset_path(pack_or_key), pack)

    def unmount(self, key: str = "") -> bool:
        return self._assets.unmount(self.asset_path(key))

    def _factory_root(self, create: bool = True) -> Optional[Data]:
        root = self.root()
        return root.at("ve/factory/cmd") if create else root.find("ve/factory/cmd")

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

    def _sync_data_node(
        self,
        key: str,
        origin: str,
        *,
        description: Optional[str] = None,
        usage: Optional[str] = None,
        input_schema: Optional[Dict[str, Any]] = None,
        output_schema: Optional[Dict[str, Any]] = None,
        reset_instruction: bool = False,
    ) -> None:
        f_root = self._factory_root(True)
        assert f_root is not None
        rel_path = _key_to_path(key)
        has_fields = (
            description is not None
            or usage is not None
            or input_schema is not None
            or output_schema is not None
        )
        with batch():
            node = f_root.at(rel_path)
            node.update(origin)
            if reset_instruction and not has_fields:
                node.erase("instruction")
                return
            if not has_fields:
                return
            if reset_instruction:
                node.erase("instruction")
            inst = node.at("instruction")
            if description is not None:
                inst.update("description", description)
            if usage is not None:
                inst.update("usage", usage)
            if input_schema is not None:
                inst.at("input_schema").from_native(input_schema, COPY_STRICT)
            if output_schema is not None:
                inst.at("output_schema").from_native(output_schema, COPY_STRICT)

    def _remove_from_data(self, name: str) -> None:
        f_root = self._factory_root(False)
        if f_root is None:
            return
        rel_path = _key_to_path(name)
        target = f_root.find(rel_path)
        if target is None:
            return
        with batch():
            target.update(None)
            target.erase("instruction")
            parent = target
            while parent is not None and parent is not f_root and parent.empty() and parent.get() is None:
                up = parent.parent()
                if up is not None:
                    up.take(parent)
                parent = up

    # --- CRUD ---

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
        """Register a command. Usable directly or as ``@cmd.reg('robot.move', desc='...')``.

        Static instructions live on Asset (``cmd.mount(...)``); explicit ad-hoc options passed here
        are stored on Data and overlay on top of Asset.
        """
        explicit_desc = description if description is not None else desc
        if explicit_desc == "":
            explicit_desc = None
        explicit_usage = usage if (usage is not None and usage != "") else None

        def _attach(func: Callable[..., Any]) -> Callable[..., Any]:
            existed = key in self._local
            param_names, is_async = (None, inspect.iscoroutinefunction(func)) if raw else _analyze_fn(func)
            doc = inspect.getdoc(func)
            first_doc = doc.splitlines()[0] if doc else ""
            entry = _LocalEntry(
                name=key,
                fn=func,
                raw=raw,
                param_names=param_names,
                is_async=is_async,
                docstring=first_doc,
            )
            self._local[key] = entry
            self._sync_data_node(
                key,
                "local",
                description=explicit_desc,
                usage=explicit_usage,
                input_schema=input_schema,
                output_schema=output_schema,
                reset_instruction=existed,
            )
            return func

        if fn is not None:
            return _attach(fn)
        return _attach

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
        existing = self._local.get(key)
        if existing is None:
            if fn is None:
                return False
            self.reg(
                key,
                fn,
                desc=desc,
                description=description,
                usage=usage,
                input_schema=input_schema,
                output_schema=output_schema,
                raw=bool(raw),
            )
            return True
        new_fn = fn if fn is not None else existing.fn
        new_raw = existing.raw if raw is None else raw
        param_names, is_async = (
            (None, inspect.iscoroutinefunction(new_fn)) if new_raw else _analyze_fn(new_fn)
        )
        doc = inspect.getdoc(new_fn)
        first_doc = doc.splitlines()[0] if doc else ""
        self._local[key] = _LocalEntry(
            name=key,
            fn=new_fn,
            raw=new_raw,
            param_names=param_names,
            is_async=is_async,
            docstring=first_doc,
        )
        explicit_desc = description if description is not None else desc
        self._sync_data_node(
            key,
            "local",
            description=explicit_desc,
            usage=usage,
            input_schema=input_schema,
            output_schema=output_schema,
            reset_instruction=False,
        )
        return True

    def unreg(self, key: str) -> bool:
        """Unregister local command and clean Data only (never touches Asset)."""
        if key not in self._local:
            return False
        del self._local[key]
        picked = self._pick_remote(key)
        if picked is not None:
            meta, _ = picked
            self._sync_data_node(
                key,
                str(meta.get("origin", "remote")),
                description=meta.get("description"),
                usage=meta.get("usage"),
                input_schema=meta.get("input_schema"),
                output_schema=meta.get("output_schema"),
                reset_instruction=True,
            )
        else:
            self._remove_from_data(key)
        return True

    # --- internal remote peer command mirroring ---

    def _pick_remote(self, key: str) -> Optional[Tuple[Dict[str, Any], _RemoteRunner]]:
        by_origin = self._remote.get(key)
        if not by_origin:
            return None
        return next(iter(by_origin.values()))

    def _reg_remote(self, meta: Dict[str, Any], origin: str, runner: _RemoteRunner) -> None:
        name = meta["name"]
        stored: Dict[str, Any] = {"name": name, "origin": origin}
        if meta.get("description") is not None:
            stored["description"] = str(meta["description"])
        if meta.get("usage") is not None:
            stored["usage"] = str(meta["usage"])
        if isinstance(meta.get("input_schema"), dict):
            stored["input_schema"] = meta["input_schema"]
        if isinstance(meta.get("output_schema"), dict):
            stored["output_schema"] = meta["output_schema"]
        by_origin = self._remote.get(name)
        if by_origin is None:
            by_origin = {}
            self._remote[name] = by_origin
        by_origin[origin] = (stored, runner)
        if name not in self._local:
            self._sync_data_node(
                name,
                origin,
                description=stored.get("description"),
                usage=stored.get("usage"),
                input_schema=stored.get("input_schema"),
                output_schema=stored.get("output_schema"),
                reset_instruction=True,
            )

    def _unreg_remote(self, name: str, origin: Optional[str] = None) -> None:
        by_origin = self._remote.get(name)
        if not by_origin:
            return
        if origin is not None:
            if origin not in by_origin:
                return
            del by_origin[origin]
            if by_origin:
                if name not in self._local:
                    nxt = self._pick_remote(name)
                    if nxt is not None:
                        m, _ = nxt
                        self._sync_data_node(
                            name,
                            str(m.get("origin", "remote")),
                            description=m.get("description"),
                            usage=m.get("usage"),
                            input_schema=m.get("input_schema"),
                            output_schema=m.get("output_schema"),
                            reset_instruction=True,
                        )
                return
        del self._remote[name]
        if name not in self._local:
            self._remove_from_data(name)

    def _set_remote_fallback(self, origin: str, runner: _RemoteRunner) -> None:
        self._fallbacks[origin] = runner

    def _clear_remote_origin(self, origin: str) -> None:
        self._fallbacks.pop(origin, None)
        names = [k for k, by_origin in list(self._remote.items()) if origin in by_origin]
        for name in names:
            self._unreg_remote(name, origin)

    def _list_meta(self, local_only: bool = False) -> List[Dict[str, Any]]:
        out: List[Dict[str, Any]] = []
        for k in self.keys(local_only=local_only):
            meta = self.describe(k, local_only=local_only)
            if meta is not None:
                out.append(meta)
        return out

    # --- introspection ---

    def has(self, key: str, local_only: bool = False) -> bool:
        return key in self._local or (not local_only and self._pick_remote(key) is not None)

    def keys(self, prefix: str = "", local_only: bool = False) -> List[str]:
        all_keys = set(self._local.keys())
        if not local_only:
            for k, by_origin in self._remote.items():
                if by_origin:
                    all_keys.add(k)
        out = sorted(all_keys)
        if prefix:
            out = [k for k in out if k.startswith(prefix)]
        return out

    def describe(self, key: str, local_only: bool = False) -> Optional[Dict[str, Any]]:
        """Read effective command metadata:
          1. Static immutable Asset instruction at ``asset:/ve/factory/cmd/<path>/instruction``
             (with local ``#/definitions/...`` ``$ref`` expanded) as base.
          2. Ad-hoc Data fields at ``d("ve/factory/cmd/<path>/instruction")`` overlaid on top.
          3. Fallback to Python function docstring / signature inference when neither sets a field.
        """
        local = self._local.get(key)
        rem = None if (local is not None or local_only) else self._pick_remote(key)
        if local is None and rem is None:
            return None

        asset_inst = self._read_asset_instruction(key)
        f_root = self._factory_root(False)
        node = f_root.find(_key_to_path(key)) if f_root is not None else None
        data_inst = node.find("instruction") if node is not None else None

        data_desc = data_inst.find("description").get() if (data_inst is not None and data_inst.find("description") is not None) else None
        asset_desc = asset_inst.get("description") if asset_inst is not None else None
        if isinstance(data_desc, str):
            description = data_desc
        elif isinstance(asset_desc, str):
            description = asset_desc
        elif local is not None:
            description = local.docstring
        else:
            description = str(rem[0].get("description", "")) if rem is not None else ""

        data_usage = data_inst.find("usage").get() if (data_inst is not None and data_inst.find("usage") is not None) else None
        asset_usage = asset_inst.get("usage") if asset_inst is not None else None
        if isinstance(data_usage, str) and data_usage:
            usage = data_usage
        elif isinstance(asset_usage, str) and asset_usage:
            usage = asset_usage
        elif rem is not None and isinstance(rem[0].get("usage"), str):
            usage = rem[0]["usage"]
        else:
            usage = ""

        data_in_node = data_inst.find("input_schema") if data_inst is not None else None
        data_in = data_in_node.to_native() if data_in_node is not None else None
        asset_in = asset_inst.get("input_schema") if asset_inst is not None else None
        if isinstance(data_in, dict):
            input_schema = data_in
        elif isinstance(asset_in, dict):
            input_schema = asset_in
        elif local is not None:
            input_schema = {"type": "object", "properties": {}} if local.raw else _infer_input_schema(local.fn)
        elif rem is not None and isinstance(rem[0].get("input_schema"), dict):
            input_schema = rem[0]["input_schema"]
        else:
            input_schema = {"type": "object", "properties": {}}

        data_out_node = data_inst.find("output_schema") if data_inst is not None else None
        data_out = data_out_node.to_native() if data_out_node is not None else None
        asset_out = asset_inst.get("output_schema") if asset_inst is not None else None
        if isinstance(data_out, dict):
            output_schema = data_out
        elif isinstance(asset_out, dict):
            output_schema = asset_out
        elif rem is not None and isinstance(rem[0].get("output_schema"), dict):
            output_schema = rem[0]["output_schema"]
        else:
            output_schema = {"type": "object"}

        data_defs_node = data_inst.find("definitions") if data_inst is not None else None
        data_defs = data_defs_node.to_native() if data_defs_node is not None else None
        asset_defs = asset_inst.get("definitions") if asset_inst is not None else None
        definitions = (
            data_defs
            if isinstance(data_defs, dict)
            else (asset_defs if isinstance(asset_defs, dict) else None)
        )

        live_origin = node.get() if node is not None else None
        if isinstance(live_origin, str):
            origin = live_origin
        elif local is not None:
            origin = "local"
        else:
            origin = str(rem[0].get("origin", "remote")) if rem is not None else "remote"

        out: Dict[str, Any] = {
            "name": key,
            "description": description,
            "input_schema": input_schema,
            "output_schema": output_schema,
            "origin": origin,
        }
        if usage:
            out["usage"] = usage
        if definitions is not None:
            out["definitions"] = definitions
        return out

    def clear(self) -> None:
        self._local.clear()
        self._remote.clear()
        self._fallbacks.clear()
        self.root().erase("ve/factory/cmd")

    # --- execution ---

    async def run_local(self, key: str, params: Optional[CommandParams] = None, **kwargs: Any) -> Result:
        """Execute only locally registered commands."""
        if isinstance(params, list) and kwargs:
            return Result.fail("cannot mix positional and named params", -2)
        merged = params if isinstance(params, list) else {**(params or {}), **kwargs}

        if key in self._local:
            return await self._run_local(self._local[key], merged)
        return Result.fail(f"command not found: {key}", -3)

    async def run(self, key: str, params: Optional[CommandParams] = None, **kwargs: Any) -> Result:
        if isinstance(params, list) and kwargs:
            return Result.fail("cannot mix positional and named params", -2)
        merged = params if isinstance(params, list) else {**(params or {}), **kwargs}

        if key in self._local:
            return await self.run_local(key, merged)
        runners = {origin: pair[1] for origin, pair in self._remote.get(key, {}).items()}
        for origin, runner in self._fallbacks.items():
            runners.setdefault(origin, runner)
        result = Result.fail(f"command not found: {key}", -3)
        for runner in runners.values():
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

    async def _run_local(self, entry: _LocalEntry, params: CommandParams) -> Result:
        fn = entry.fn
        try:
            if entry.raw:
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

            pnames = entry.param_names
            if isinstance(params, list):
                ret = fn(*params)
            elif pnames is None or not params:
                ret = fn(**params) if params else fn()
            else:
                if pnames.issuperset(params):
                    ret = fn(**params)
                else:
                    ret = fn(**{k: v for k, v in params.items() if k in pnames})
            if entry.is_async or inspect.isawaitable(ret):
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
