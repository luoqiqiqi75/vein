"""Framework-agnostic VE Envelope v2.2 engine (aligned with C++ ``cpp/src/service/node/node_commands.cpp``).

Zero web-framework dependencies: transport adapters (FastAPI, Starlette, aiohttp,
websockets, etc.) only implement the tiny PeerConnection protocol.
"""

from __future__ import annotations

import asyncio
from contextvars import ContextVar
from dataclasses import dataclass
from typing import Any, Callable, Dict, List, Optional, Protocol, Tuple

from .command import CommandRegistry, Result
from .data import (
    COPY_INSERT,
    COPY_REMOVE,
    COPY_REPLACE,
    COPY_UPDATE,
    DATA_CHANGED,
    Data,
    DataEvent,
    data as global_data,
    split_path,
)
from .schema import schema
from .tree_util import native_value


class PeerConnection(Protocol):
    peer_id: str

    async def send_json(self, payload: Dict[str, Any]) -> None: ...


def _norm_path(path: str) -> str:
    return "/".join(split_path(path))


def _var_type_name(v: Any) -> str:
    if v is None:
        return "Null"
    if type(v) is bool:
        return "Bool"
    if isinstance(v, int):
        return "Int"
    if isinstance(v, float):
        return "Double"
    if isinstance(v, str):
        return "String"
    if isinstance(v, (bytes, bytearray, memoryview)):
        return "Bin"
    if isinstance(v, list):
        return "List"
    if isinstance(v, dict):
        return "Dict"
    if callable(v):
        return "Callable"
    return "Custom"


def _path_param(params: Dict[str, Any]) -> Tuple[str, Optional[Result]]:
    raw = params.get("path", "")
    if raw is None:
        raw = ""
    if not isinstance(raw, str):
        return "", Result.fail("path must be a string", -2)
    return _norm_path(raw), None


def _int_param(params: Dict[str, Any], name: str, default: int) -> Tuple[int, Optional[Result]]:
    val = params.get(name)
    if val is None:
        return default, None
    if isinstance(val, bool) or not isinstance(val, int):
        return default, Result.fail(f"{name} must be an integer", -2)
    return val, None


class _PeerSession:
    def __init__(self, conn: PeerConnection, loop: asyncio.AbstractEventLoop) -> None:
        self.conn = conn
        self.loop = loop
        self.unsubs: Dict[str, Callable[[], None]] = {}

    def clear_subscriptions(self) -> None:
        for unsub in list(self.unsubs.values()):
            unsub()
        self.unsubs.clear()


@dataclass
class _OpContext:
    hub: "SyncHub"
    session: Optional[_PeerSession] = None
    reply_path: Optional[str] = None
    has_data: bool = False


_active_op_ctx: ContextVar[Optional[_OpContext]] = ContextVar("_ve_op_ctx", default=None)


def _register_service_ops(ops: CommandRegistry) -> None:
    def _root() -> Data:
        ctx = _active_op_ctx.get()
        return ctx.hub._root_getter() if ctx is not None else ops.root()

    def _find_node(params: Dict[str, Any]) -> Tuple[Optional[Data], str, Optional[Data], Optional[Result]]:
        path, err = _path_param(params)
        if err is not None:
            return None, "", None, err
        root = _root()
        node = root if not path else root.find(path)
        if node is None:
            return root, path, None, Result.fail(f"not found: {path}", -3)
        return root, path, node, None

    def _reg_op(name: str, desc: str, fn: Callable[..., Result]) -> None:
        if not ops.has(name):
            ops.reg(name, fn, description=desc)

    def _op_get(**params: Any) -> Result:
        _, _, node, err = _find_node(params)
        if err is not None:
            return err
        assert node is not None
        return Result.ok({"value": native_value(node.get())})

    def _op_set(**params: Any) -> Result:
        path, err = _path_param(params)
        if err is not None:
            return err
        if "value" not in params:
            return Result.fail("value required", -2)
        root = _root()
        try:
            node = root if not path else root.at(path)
        except ValueError as exc:
            return Result.fail(str(exc), -2)
        val = params["value"]
        if isinstance(val, dict):
            node.from_native(val)
        else:
            node.set(val)
        return Result.ok({"path": node.path(root)})

    def _op_pull(**params: Any) -> Result:
        _, _, node, err = _find_node(params)
        if err is not None:
            return err
        assert node is not None
        depth, err = _int_param(params, "depth", -1)
        if err is not None:
            return err
        fmt = str(params.get("format", "") or "")
        if fmt:
            if fmt.lower() == "bin":
                return Result.fail("bin is not a text format", -4)
            if not schema.has(fmt):
                return Result.fail(f"unknown format: {fmt}", -2)
            text = schema.from_data(fmt, node, depth=depth)
            return Result.ok({"format": fmt, "text": text})
        return Result.ok({"tree": node.to_native(depth, auto_ignore=True)})

    def _op_push(**params: Any) -> Result:
        path, err = _path_param(params)
        if err is not None:
            return err
        if "tree" not in params:
            return Result.fail("tree required", -2)
        default_flags = (
            (int(COPY_INSERT) if bool(params.get("insert", True)) else 0)
            | (int(COPY_REPLACE) if bool(params.get("replace", True)) else 0)
            | (int(COPY_REMOVE) if bool(params.get("remove", False)) else 0)
            | (int(COPY_UPDATE) if bool(params.get("update", False)) else 0)
        )
        flags, err = _int_param(params, "flags", default_flags)
        if err is not None:
            return err
        root = _root()
        try:
            node = root if not path else root.at(path)
        except ValueError as exc:
            return Result.fail(str(exc), -2)
        node.from_native(params["tree"], flags)
        return Result.ok({"path": node.path(root)})

    def _op_meta(**params: Any) -> Result:
        _, _, node, err = _find_node(params)
        if err is not None:
            return err
        assert node is not None
        return Result.ok({"type": _var_type_name(node.get()), "count": node.count()})

    def _op_children(**params: Any) -> Result:
        _, _, node, err = _find_node(params)
        if err is not None:
            return err
        assert node is not None
        offset, err = _int_param(params, "offset", 0)
        if err is not None:
            return err
        limit, err = _int_param(params, "limit", -1)
        if err is not None:
            return err
        inc_val = bool(params.get("value", False))
        inc_meta = bool(params.get("meta", False))
        entries = node.child_entries(offset, limit)
        items: List[Dict[str, Any]] = []
        for k, ch in entries:
            item: Dict[str, Any] = {"key": k}
            if inc_val:
                item["value"] = native_value(ch.get())
            if inc_meta:
                item["type"] = _var_type_name(ch.get())
                item["count"] = ch.count()
            items.append(item)
        return Result.ok({"children": items})

    def _op_erase(**params: Any) -> Result:
        root, path, _, err = _find_node(params)
        if err is not None:
            return err
        assert root is not None
        if not path:
            return Result.fail("cannot erase root", -2)
        if not root.erase(path):
            return Result.fail(f"not found: {path}", -3)
        return Result.ok({"path": path})

    def _op_reorder(**params: Any) -> Result:
        root, _, target, err = _find_node(params)
        if err is not None:
            return err
        assert root is not None and target is not None
        has_from = "from" in params and params["from"] is not None
        has_to = "to" in params and params["to"] is not None
        if has_from or has_to:
            if not (has_from and has_to):
                return Result.fail("both from and to required", -2)
            raw_from = params["from"]
            raw_to = params["to"]
            if (
                not isinstance(raw_from, int)
                or isinstance(raw_from, bool)
                or not isinstance(raw_to, int)
                or isinstance(raw_to, bool)
            ):
                return Result.fail("from and to must be integers", -2)
            sz = target.count()
            frm = raw_from + sz if raw_from < 0 else raw_from
            dst = raw_to + sz if raw_to < 0 else raw_to
            if sz == 0 or frm < 0 or frm >= sz or dst < 0 or dst >= sz:
                return Result.fail("index out of range", -2)
            changed = target.reorder(frm, dst)
        elif "order" in params:
            raw_order = params["order"]
            if not isinstance(raw_order, list) or len(raw_order) == 0:
                return Result.fail("order must be a non-empty array", -2)
            for entry in raw_order:
                if isinstance(entry, bool) or not isinstance(entry, (int, str)):
                    return Result.fail("order items must be keys or indices", -2)
            changed = target.reorder(raw_order)
        else:
            return Result.fail("from/to or order required", -2)
        return Result.ok({"path": target.path(root), "changed": changed})

    def _op_trigger(**params: Any) -> Result:
        _, _, node, err = _find_node(params)
        if err is not None:
            return err
        assert node is not None
        node.trigger(DATA_CHANGED)
        return Result.ok()

    def _op_subscribe(**params: Any) -> Result:
        ctx = _active_op_ctx.get()
        if ctx is None or ctx.session is None:
            return Result.fail("subscribe not supported", -4)
        root, path, target, err = _find_node(params)
        if err is not None:
            return err
        assert root is not None and target is not None
        depth, err = _int_param(params, "depth", -1)
        if err is not None:
            return err
        hub = ctx.hub
        session = ctx.session
        target_path = target.path(root)
        prev_unsub = session.unsubs.pop(target_path, None)
        if prev_unsub is not None:
            prev_unsub()

        once = bool(params.get("once", False))

        def _emit(ev: DataEvent) -> None:
            if once:
                session.unsubs.pop(target_path, None)
            payload_data = native_value(target.get()) if depth == 0 else target.to_native(depth, auto_ignore=True)
            event_msg = {"event": "data.changed", "path": target_path, "data": payload_data}
            loop = session.loop or hub._loop
            if loop is None or loop.is_closed() or not loop.is_running():
                return
            try:
                running = asyncio.get_running_loop()
            except RuntimeError:
                running = None
            if running is loop:
                hub._spawn(loop, hub._safe_send(session.conn, event_msg))
            else:
                def _schedule(msg: Dict[str, Any] = event_msg) -> None:
                    if not loop.is_closed():
                        hub._spawn(loop, hub._safe_send(session.conn, msg))

                try:
                    loop.call_soon_threadsafe(_schedule)
                except RuntimeError:
                    pass

        unsub = target.once(DATA_CHANGED, _emit) if once else target.on_changed(_emit)
        session.unsubs[target_path] = unsub

        if target_path != path:
            ctx.reply_path = target_path
        if params.get("immediate"):
            ctx.has_data = True
            snap = native_value(target.get()) if depth == 0 else target.to_native(depth, auto_ignore=True)
            return Result.ok(snap)
        return Result.ok()

    def _op_unsubscribe(**params: Any) -> Result:
        path, err = _path_param(params)
        if err is not None:
            return err
        ctx = _active_op_ctx.get()
        session = ctx.session if ctx is not None else None
        if session is not None:
            unsub = session.unsubs.pop(path, None)
            if unsub is not None:
                unsub()
        root = _root()
        target = root if not path else root.find(path)
        if target is None:
            return Result.fail(f"not found: {path}", -3)
        if session is not None:
            unsub = session.unsubs.pop(target.path(root), None)
            if unsub is not None:
                unsub()
        return Result.ok()

    def _op_commands(**_params: Any) -> Result:
        ctx = _active_op_ctx.get()
        cmd_reg = ctx.hub._cmd if ctx is not None else None
        cmds = (
            [
                {"name": m["name"], "help": m.get("description", "")}
                for m in cmd_reg._list_meta()
            ]
            if cmd_reg is not None
            else []
        )
        return Result.ok({"commands": cmds})

    def _op_describe(**params: Any) -> Result:
        raw_name = params.get("name", "")
        if raw_name is None:
            raw_name = ""
        if not isinstance(raw_name, str):
            return Result.fail("name must be a string", -2)
        if not raw_name:
            return Result.fail("name required", -2)
        ctx = _active_op_ctx.get()
        op_reg = ctx.hub.ops if ctx is not None else ops
        cmd_reg = ctx.hub._cmd if ctx is not None else None
        meta = op_reg.describe(raw_name)
        if meta is None and cmd_reg is not None:
            meta = cmd_reg.describe(raw_name)
        if meta is None:
            return Result.fail(f"not found: {raw_name}", -3)
        return Result.ok(meta)

    _reg_op("get", "Read a single node's value", _op_get)
    _reg_op("set", "Create/write a node's value", _op_set)
    _reg_op("pull", "Pull subtree as JSON tree or formatted text (json/xml/md)", _op_pull)
    _reg_op("push", "Push subtree with copy flags", _op_push)
    _reg_op("meta", "Read node value type and child count", _op_meta)
    _reg_op("children", "List child keys with optional pagination, values, and meta", _op_children)
    _reg_op("erase", "Remove a node and its subtree", _op_erase)
    _reg_op("reorder", "Reorder direct children of a node in-place (single DATA_REORDERED signal)", _op_reorder)
    _reg_op("trigger", "Manually fire DATA_CHANGED on an existing node", _op_trigger)
    _reg_op("subscribe", "Subscribe to exact-path DATA_CHANGED notifications", _op_subscribe)
    _reg_op("unsubscribe", "Unsubscribe from exact-path DATA_CHANGED notifications", _op_unsubscribe)
    _reg_op("commands", "List registered commands", _op_commands)
    _reg_op("describe", "Describe a built-in op or registered command", _op_describe)


class SyncHub:
    """Server-side VE Envelope v2.2 hub aligned with C++ ``NodeWsServer`` / ``NodeHttpServer``."""

    def __init__(
        self,
        root_getter: Callable[[], Data] = global_data.root,
        registry: Optional[CommandRegistry] = None,
    ) -> None:
        self._root_getter = root_getter
        self._cmd = registry if registry is not None else CommandRegistry(root_getter)
        self.ops = CommandRegistry(root_getter=root_getter, factory="service/op")
        self._ops_root: Optional[Data] = None
        self._peers: Dict[str, _PeerSession] = {}
        self._loop: Optional[asyncio.AbstractEventLoop] = None
        self._tasks: set[asyncio.Task[Any]] = set()
        self._ensure_ops()

    @property
    def root_getter(self) -> Callable[[], Data]:
        return self._root_getter

    def _ensure_ops(self) -> None:
        root = self._root_getter()
        if self._ops_root is root:
            return
        self._ops_root = root
        _register_service_ops(self.ops)

    def _spawn(self, loop: asyncio.AbstractEventLoop, coro: Any) -> asyncio.Task[Any]:
        task = loop.create_task(coro)
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)
        return task

    async def on_connect(self, conn: PeerConnection) -> None:
        loop = asyncio.get_running_loop()
        self._loop = loop
        self._peers[conn.peer_id] = _PeerSession(conn, loop)
        self._root_getter().at("ve/service/node/server/ws/runtime").update("connections", len(self._peers))

    def on_disconnect(self, peer_id: str) -> None:
        session = self._peers.pop(peer_id, None)
        if session is not None:
            session.clear_subscriptions()
        self._root_getter().at("ve/service/node/server/ws/runtime").update("connections", len(self._peers))

    async def _safe_send(self, conn: PeerConnection, payload: Dict[str, Any]) -> None:
        try:
            await conn.send_json(payload)
        except Exception:
            pass

    def _validate_item(self, item: Any) -> Optional[Dict[str, Any]]:
        if not isinstance(item, dict):
            return {"code": -2, "message": "op or cmd required"}
        op = item.get("op")
        if isinstance(op, str) and op:
            if not self.ops.has(op):
                return {"code": -3, "message": f"unknown: {op}"}
            return None
        cmd_name = item.get("cmd")
        if isinstance(cmd_name, str) and cmd_name:
            if not self._cmd.has(cmd_name):
                return {"code": -3, "message": f"unknown: {cmd_name}"}
            return None
        return {"code": -2, "message": "op or cmd required"}

    async def _run_op(self, peer_id: Optional[str], op: str, params: Dict[str, Any]) -> Dict[str, Any]:
        session = self._peers.get(peer_id) if peer_id else None
        ctx = _OpContext(hub=self, session=session)
        token = _active_op_ctx.set(ctx)
        try:
            result = await self.ops.run(op, params)
        finally:
            _active_op_ctx.reset(token)
        reply = result.to_dict()
        if ctx.reply_path is not None:
            reply["path"] = ctx.reply_path
        if ctx.has_data and "data" not in reply:
            reply["data"] = None
        return reply

    async def _execute_item(self, peer_id: Optional[str], item: Dict[str, Any]) -> Dict[str, Any]:
        params = item.get("params", {})
        op = item.get("op")
        try:
            if isinstance(op, str) and op:
                if not isinstance(params, dict):
                    return {"code": -2, "message": "operation params must be an object"}
                return await self._run_op(peer_id, op, params)
            if not isinstance(params, (dict, list)):
                return {"code": -2, "message": "command params must be an object or array"}
            result = await self._cmd.run(item["cmd"], params)
            return result.to_dict()
        except (TypeError, ValueError, IndexError, OverflowError) as exc:
            return {"code": -2, "message": str(exc)}
        except Exception as exc:
            return {"code": -1, "message": str(exc)}

    async def _execute_envelope(self, peer_id: Optional[str], msg: Dict[str, Any]) -> Dict[str, Any]:
        req_id = msg.get("id")
        if "batch" in msg:
            batch_items = msg.get("batch")
            if not isinstance(batch_items, list):
                err: Dict[str, Any] = {"code": -2, "message": "batch must be a list"}
                if req_id is not None:
                    err["id"] = req_id
                return err
            out_list: List[Any] = []
            for sub in batch_items:
                step = await self._execute_item(peer_id, sub)
                code = int(step.get("code", 0))
                if code != 0:
                    fail: Dict[str, Any] = {"code": code}
                    if step.get("message"):
                        fail["message"] = step["message"]
                    if "data" in step and step["data"] is not None:
                        fail["data"] = step["data"]
                    if req_id is not None:
                        fail["id"] = req_id
                    return fail
                out_list.append(step.get("data"))
            reply: Dict[str, Any] = {"code": 0, "data": out_list}
            if req_id is not None:
                reply["id"] = req_id
            return reply

        reply = await self._execute_item(peer_id, msg)
        if req_id is not None:
            reply["id"] = req_id
        return reply

    async def handle_message(self, peer_id: Optional[str], msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        """Process one VE Envelope v2.2 message (works identically for WS and HTTP POST /ve)."""
        self._ensure_ops()
        if not isinstance(msg, dict):
            return {"code": -2, "message": "invalid envelope"}

        req_id = msg.get("id")

        # Validate op / cmd / batch synchronously (before async acceptance, matching C++ executeNodeRequest)
        if "batch" in msg:
            items = msg.get("batch")
            if not isinstance(items, list):
                err = {"code": -2, "message": "batch must be a list"}
                if req_id is not None:
                    err["id"] = req_id
                return err
            for sub in items:
                verr = self._validate_item(sub)
                if verr is not None:
                    if req_id is not None:
                        verr["id"] = req_id
                    return verr
        else:
            verr = self._validate_item(msg)
            if verr is not None:
                if req_id is not None:
                    verr["id"] = req_id
                return verr

        if bool(msg.get("async", False)):
            async def _run_background() -> None:
                final_reply = await self._execute_envelope(peer_id, msg)
                if peer_id and peer_id in self._peers:
                    await self._safe_send(self._peers[peer_id].conn, final_reply)

            self._spawn(asyncio.get_running_loop(), _run_background())
            accepted: Dict[str, Any] = {"code": 0, "accepted": True}
            if req_id is not None:
                accepted["id"] = req_id
            return accepted

        return await self._execute_envelope(peer_id, msg)
