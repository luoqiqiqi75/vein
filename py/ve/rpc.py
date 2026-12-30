"""Unified VE NodeClient speaking Envelope v2.2 + Node HTTP routes (/d, /a, /cmd, /data, /asset, /command).

Supports Data, Asset, and Command under a single client concept:
  - Config lives at ``ve/service/node/client/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}``
  - Runtime state lives at ``ve/service/node/client/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,events_received}``
"""

from __future__ import annotations

import asyncio
import json
import random
from typing import Any, Callable, Dict, List, Optional, Sequence, Union
from urllib.parse import quote, urlparse
import urllib.request

from veservice import AsyncVeClient
from veservice.client import _data as unwrap_reply
from .asset import Asset, AssetMountTable, asset as global_asset
from .command import CommandParams, CommandRegistry, Result, command as global_command
from .data import (
    COPY_DEFAULT,
    COPY_INSERT,
    COPY_REPLACE,
    COPY_REMOVE,
    COPY_STRICT,
    COPY_UPDATE,
    Data,
    batch,
    data as global_data,
    _pair_children,
    split_path,
)


_UNSET = object()


def _derive_http_url(ws_url: str) -> str:
    if not ws_url:
        return ""
    if ws_url.startswith(("http://", "https://")):
        return ws_url.rstrip("/")
    parsed = urlparse(ws_url)
    if not parsed.scheme or not parsed.netloc:
        return ""
    scheme = "https" if parsed.scheme in ("wss", "https") else "http"
    return f"{scheme}://{parsed.netloc}"


def _sync_global_root(target: Data, incoming: Data, flags: int) -> None:
    """Mirror remote children while preserving the local ve/ subtree."""
    if flags & COPY_REMOVE:
        to_remove = [
            child
            for child, match in _pair_children(target, incoming)
            if child.name() != "ve" and (match is None or child.name() != match.name())
        ]
        for child in reversed(to_remove):
            target.take(child)
    for src_ch, dst in _pair_children(incoming, target):
        if src_ch.name() == "ve" or (dst is not None and dst.name() == "ve"):
            continue
        if dst is None:
            if not flags & COPY_INSERT:
                continue
            dst = target.append(src_ch.name())
            assert dst is not None
        dst.copy(src_ch, flags | COPY_UPDATE)
    if flags & COPY_REPLACE or target.get() is None:
        target.update(incoming.get())


class NodeClient:
    """Unified VE NodeClient for Data, Asset, and Command (compatible with C++ Node*Server & Python SyncHub)."""

    def __init__(
        self,
        url: str,
        mount_path: str = "",
        *,
        http_url: Optional[str] = None,
        subscribe_root: Optional[bool] = None,
        subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
        reconnect: Optional[bool] = None,
        reconnect_ms: Optional[int] = None,
        reconnect_max_ms: Optional[int] = None,
        max_reconnect_attempts: Optional[int] = None,
        timeout_ms: Optional[int] = None,
        root_getter: Callable[[], Data] = global_data.root,
        assets: AssetMountTable = global_asset,
        registry: Optional[CommandRegistry] = None,
        http_transport: Optional[Any] = None,
    ) -> None:
        self._mount_path = "/".join(split_path(mount_path))
        self._root_getter = root_getter
        self._assets = assets
        self._cmd = (
            registry
            if registry is not None
            else (
                CommandRegistry(root_getter=self._mount_node, assets=self._assets)
                if self._mount_path or root_getter is not global_data.root
                else global_command
            )
        )
        self.registry = self._cmd
        self._http_transport = http_transport
        link_key = self._mount_path or "root"
        self._link_path = f"ve/service/node/client/{link_key}"
        self._origin = f"link:{link_key}:{id(self)}"
        self.service: Optional[AsyncVeClient] = None
        self._active_url = ""
        self._generation = 0
        self._connecting_task: Optional[asyncio.Task[NodeClient]] = None
        self._reconnect_task: Optional[asyncio.Task[None]] = None
        self._bg_tasks: set[asyncio.Task[Any]] = set()
        self._reconnect_attempts = 0
        self._url_unsub: Optional[Callable[[], None]] = None
        self._subscriptions: Dict[str, tuple[int, bool]] = {}
        self._initial_targets: Optional[List[Union[str, Dict[str, Any]]]] = (
            list(subscribe_paths) if subscribe_paths is not None else None
        )
        self._connected = False
        self._status = "disconnected"
        self._closed = False

        cfg = self._config_node()
        resolved_url = str(url or cfg.get("url", ""))
        # An empty override follows config/url through the http_url property.
        if http_url is None and resolved_url == cfg.get("url"):
            http_url = cfg.get("http_url")
        eff_sub_root = bool(cfg.get("subscribe_root", False) if subscribe_root is None else subscribe_root)
        pre_sub_paths = cfg.find("subscribe_paths").to_native() if cfg.find("subscribe_paths") is not None else None
        sub_path_strings: Optional[List[str]] = None
        if subscribe_paths is not None:
            sub_path_strings = [t if isinstance(t, str) else str(t.get("path", "")) for t in subscribe_paths]
        elif isinstance(pre_sub_paths, list):
            sub_path_strings = [str(p) for p in pre_sub_paths]
        eff_reconnect = bool(cfg.get("reconnect", True) if reconnect is None else reconnect)
        eff_reconnect_ms = int(cfg.get("reconnect_ms", 1000) if reconnect_ms is None else reconnect_ms) or 1000
        eff_reconnect_max_ms = int(
            cfg.get("reconnect_max_ms", 30000) if reconnect_max_ms is None else reconnect_max_ms
        ) or 30000
        eff_max_attempts = int(
            cfg.get("max_reconnect_attempts", 0) if max_reconnect_attempts is None else max_reconnect_attempts
        )
        eff_timeout = int(cfg.get("timeout_ms", 15000) if timeout_ms is None else timeout_ms) or 15000
        with batch():
            cfg.update("url", resolved_url)
            cfg.update("http_url", http_url or "")
            cfg.update("mount_path", self._mount_path)
            cfg.update("subscribe_root", eff_sub_root)
            if sub_path_strings is not None:
                cfg.at("subscribe_paths").from_native(sub_path_strings, COPY_STRICT)
            cfg.update("reconnect", eff_reconnect)
            cfg.update("reconnect_ms", eff_reconnect_ms)
            cfg.update("reconnect_max_ms", eff_reconnect_max_ms)
            cfg.update("max_reconnect_attempts", eff_max_attempts)
            cfg.update("timeout_ms", eff_timeout)
            rt = self._runtime_node()
            rt.update("connected", False)
            rt.update("state", "disconnected")
            rt.update("reconnect_attempts", 0)
            rt.update("last_error", "")
            rt.update("bytes_sent", 0)
            rt.update("bytes_received", 0)
            rt.update("messages_received", 0)
            rt.update("events_received", 0)

    def data(self) -> Data:
        return self._root_getter().at(self._link_path)

    @property
    def url(self) -> str:
        return str(self._config_node().get("url") or "")

    @property
    def http_url(self) -> str:
        return str(self._config_node().get("http_url") or _derive_http_url(self.url)).rstrip("/")

    @property
    def mount_path(self) -> str:
        return self._mount_path

    @property
    def connected(self) -> bool:
        return self._connected

    def _set_status(self, next_state: str) -> None:
        next_conn = next_state == "connected"
        status_changed = self._status != next_state
        conn_changed = self._connected != next_conn
        self._status = next_state
        self._connected = next_conn
        if status_changed or conn_changed:
            with batch():
                rt = self._runtime_node()
                if conn_changed:
                    rt.update("connected", next_conn)
                if status_changed:
                    rt.update("state", next_state)

    def _config_node(self) -> Data:
        return self.data().at("config")

    def _runtime_node(self) -> Data:
        return self.data().at("runtime")

    def _timeout_seconds(self) -> float:
        return (float(self._config_node().get("timeout_ms", 15000)) or 15000.0) / 1000.0

    def _reconnect_enabled(self) -> bool:
        return bool(self._config_node().get("reconnect", True))

    def _reconnect_ms(self) -> float:
        return float(self._config_node().get("reconnect_ms", 1000)) or 1000.0

    def _reconnect_max_ms(self) -> float:
        return float(self._config_node().get("reconnect_max_ms", 30000)) or 30000.0

    def _max_reconnect_attempts(self) -> int:
        return int(self._config_node().get("max_reconnect_attempts", 0) or 0)

    def _resolve_initial_targets(self) -> Optional[List[Union[str, Dict[str, Any]]]]:
        if self._initial_targets:
            return list(self._initial_targets)
        node = self._config_node().find("subscribe_paths")
        if node is None:
            return None
        val = node.to_native()
        return [str(x) for x in val] if isinstance(val, list) and val else None

    def _http_base(self) -> str:
        live = self.http_url
        if not live:
            raise ValueError("http_url is not configured on NodeClient")
        return live

    def _mount_node(self) -> Data:
        root = self._root_getter()
        return root if not self.mount_path else root.at(self.mount_path)

    def _apply_incoming_data(
        self, remote_path: str, payload: Any, depth: int = -1, flags: int = COPY_STRICT
    ) -> None:
        norm_p = "/".join(split_path(remote_path))
        with batch(origin=self._origin):
            target = self._mount_node() if not norm_p else self._mount_node().at(norm_p)
            if depth == 0:
                target.update(payload)
            elif norm_p:
                target.from_native(payload, flags | COPY_UPDATE)
            else:
                _sync_global_root(target, Data(target.name()).from_native(payload), flags)

    def _watch_config_url(self) -> None:
        if self._url_unsub is not None:
            return

        def _on_url_change(ev: Any) -> None:
            next_url = str(ev.value) if isinstance(ev.value, str) else ""
            if not next_url or self._closed or next_url == self._active_url:
                return
            try:
                loop = asyncio.get_running_loop()
            except RuntimeError:
                return
            task = loop.create_task(self._switch_url())
            self._bg_tasks.add(task)
            task.add_done_callback(self._bg_tasks.discard)

        self._url_unsub = self._config_node().at("url").on_changed(_on_url_change)

    async def _switch_url(self) -> None:
        # Several edits can arrive before this task runs. Connect to the latest URL.
        next_url = self.url
        if self._closed or not next_url or next_url == self._active_url:
            return
        self._generation += 1
        generation = self._generation
        self._active_url = next_url
        self._reset_retries()
        old = self.service
        self.service = None
        self._connecting_task = None
        self._set_status("connecting")
        if old is not None:
            try:
                await old.close()
            except Exception:
                pass
        if self._closed or generation != self._generation or next_url != self.url:
            return
        self._cmd._clear_remote_origin(self._origin)
        connecting = self._start_connect(auto_reconnect=True)
        generation = self._generation
        try:
            await connecting
        except Exception:
            self._schedule_reconnect(generation)

    def _schedule_reconnect(self, gen: int) -> None:
        if self._closed or gen != self._generation or not self._reconnect_enabled():
            return
        if self._reconnect_task is not None and not self._reconnect_task.done():
            return
        max_attempts = self._max_reconnect_attempts()
        if max_attempts > 0 and self._reconnect_attempts >= max_attempts:
            self._set_status("failed")
            return
        self._reconnect_task = asyncio.create_task(self._reconnect_loop(gen))

    def _reset_retries(self) -> None:
        if self._reconnect_task is not None:
            self._reconnect_task.cancel()
            self._reconnect_task = None
        self._reconnect_attempts = 0
        self._runtime_node().update("reconnect_attempts", 0)

    async def connect(self, subscribe_root: Optional[bool] = None) -> "NodeClient":
        if self._connected:
            return self
        if self._connecting_task is not None and not self._connecting_task.done():
            return await self._connecting_task
        self._closed = False
        self._watch_config_url()
        if subscribe_root is not None:
            self._config_node().update("subscribe_root", bool(subscribe_root))
        self._reset_retries()
        self._set_status("connecting")
        return await self._start_connect()

    def _start_connect(self, *, auto_reconnect: bool = False) -> "asyncio.Task[NodeClient]":
        self._generation += 1
        gen = self._generation

        async def _run() -> "NodeClient":
            if self._closed or gen != self._generation:
                raise ConnectionError("Connection superseded")
            live_url = self.url
            self._active_url = live_url
            service = self.service = AsyncVeClient(
                live_url,
                timeout=self._timeout_seconds(),
                http_transport=self._http_transport,
            )

            def _on_traffic(sent: int, received: int) -> None:
                if gen != self._generation:
                    return
                rt = self._runtime_node()
                if sent:
                    rt.set("bytes_sent", int(rt.get("bytes_sent", 0) or 0) + sent)
                if received:
                    rt.set("bytes_received", int(rt.get("bytes_received", 0) or 0) + received)
                    rt.set("messages_received", int(rt.get("messages_received", 0) or 0) + 1)

            def _on_event(path: str, payload: Any) -> None:
                if gen != self._generation:
                    return
                rt = self._runtime_node()
                rt.set("events_received", int(rt.get("events_received", 0) or 0) + 1)
                key = service.subscription_key(path)
                depth, once = self._subscriptions.get(key, (-1, False))
                if once:
                    self._subscriptions.pop(key, None)
                self._apply_incoming_data(path, payload, depth)

            def _on_disconnect(error: Exception) -> None:
                if gen != self._generation:
                    return
                self._cmd._clear_remote_origin(self._origin)
                if self._closed:
                    self._set_status("disconnected")
                    return
                self._runtime_node().update("last_error", str(error))
                if self._reconnect_enabled():
                    self._schedule_reconnect(gen)
                else:
                    self._set_status("disconnected")

            service.on_traffic = _on_traffic
            service.on_event = _on_event
            try:
                await service.connect()
                if gen != self._generation or self._closed:
                    raise ConnectionError("Connection superseded")
                await self.commands()
                if gen != self._generation or self._closed:
                    raise ConnectionError("Connection superseded")
                await self._restore_subscriptions()
                if gen != self._generation or self._closed or not service.connected:
                    raise ConnectionError("Disconnected during setup")
            except BaseException as exc:
                await service.close()
                if gen == self._generation:
                    self._cmd._clear_remote_origin(self._origin)
                    self._runtime_node().update("last_error", str(exc))
                    if self._status == "connecting" and not (auto_reconnect and self._reconnect_enabled()):
                        self._set_status("failed")
                raise
            service.on_disconnect = _on_disconnect
            self._reconnect_attempts = 0
            self._runtime_node().update("reconnect_attempts", 0)
            self._runtime_node().update("last_error", "")
            self._set_status("connected")
            return self

        def _clear(task: "asyncio.Task[NodeClient]") -> None:
            if self._connecting_task is task:
                self._connecting_task = None

        task = self._connecting_task = asyncio.create_task(_run())
        task.add_done_callback(_clear)
        return task

    async def _restore_subscriptions(self) -> None:
        if self._subscriptions:
            for p, (depth, once) in list(self._subscriptions.items()):
                if not once:
                    await self.subscribe(p, depth=depth, immediate=True)
        else:
            targets = self._resolve_initial_targets()
            if targets:
                for t in targets:
                    if isinstance(t, str):
                        await self.subscribe(t, immediate=True)
                    else:
                        await self.subscribe(
                            str(t.get("path", "")),
                            depth=int(t.get("depth", -1)),
                            immediate=bool(t.get("immediate", True)),
                            once=bool(t.get("once", False)),
                        )
            elif self._config_node().get("subscribe_root", False):
                await self.subscribe("", depth=-1, immediate=True)

    async def close(self) -> None:
        self._closed = True
        self._generation += 1
        cur_task = asyncio.current_task()
        connecting = self._connecting_task
        self._connecting_task = None
        if connecting is not None and connecting is not cur_task:
            connecting.cancel()
            try:
                await connecting
            except BaseException:
                pass
        if self._url_unsub is not None:
            self._url_unsub()
            self._url_unsub = None
        self._active_url = ""
        if self._reconnect_task is not None and self._reconnect_task is not cur_task:
            self._reconnect_task.cancel()
            try:
                await self._reconnect_task
            except BaseException:
                pass
            self._reconnect_task = None
        bg_tasks = [t for t in self._bg_tasks if t is not cur_task and not t.done()]
        for task in bg_tasks:
            task.cancel()
        if bg_tasks:
            await asyncio.gather(*bg_tasks, return_exceptions=True)
        self._bg_tasks.clear()
        self._subscriptions.clear()
        if self.service is not None:
            await self.service.close()
            self.service = None
        self._cmd._clear_remote_origin(self._origin)
        self._set_status("disconnected")

    # --- Asset operations over NodeHttpServer (/a, /asset) ---

    def _http_request_sync(
        self,
        method: str,
        path: str,
        body: Optional[bytes] = None,
        content_type: str = "",
        timeout: Optional[float] = None,
    ) -> bytes:
        req = urllib.request.Request(f"{self._http_base()}{path}", data=body, method=method)
        if content_type:
            req.add_header("Content-Type", content_type)
        eff_timeout = self._timeout_seconds() if timeout is None else timeout
        with urllib.request.urlopen(req, timeout=eff_timeout) as resp:
            return resp.read()

    async def remote_assets(self, *, timeout: Optional[float] = None) -> List[str]:
        raw = await asyncio.to_thread(self._http_request_sync, "GET", "/a", None, "", timeout)
        out = json.loads(raw.decode("utf-8"))
        return [str(x) for x in out] if isinstance(out, list) else []

    async def fetch_asset(
        self,
        remote_path: str,
        mount_as: Optional[str] = None,
        *,
        compress: bool = False,
        timeout: Optional[float] = None,
    ) -> Asset:
        norm = "/".join(split_path(remote_path))
        qs = "?compress=1" if compress else ""
        raw = await asyncio.to_thread(self._http_request_sync, "GET", f"/asset/{quote(norm, safe='/')}{qs}", None, "", timeout)
        shard = Asset.from_bytes(raw)
        target_mount = norm if mount_as is None else "/".join(split_path(mount_as))
        if target_mount:
            self._assets.mount(target_mount, shard)
        return shard

    async def push_asset(
        self,
        remote_path: str,
        shard: Asset,
        *,
        compress: bool = False,
        timeout: Optional[float] = None,
    ) -> None:
        norm = "/".join(split_path(remote_path))
        payload = shard.to_bytes(compress=compress)
        await asyncio.to_thread(
            self._http_request_sync,
            "PUT",
            f"/asset/{quote(norm, safe='/')}",
            payload,
            "application/octet-stream",
            timeout,
        )

    async def unmount_remote_asset(self, remote_path: str, *, timeout: Optional[float] = None) -> None:
        norm = "/".join(split_path(remote_path))
        await asyncio.to_thread(self._http_request_sync, "DELETE", f"/asset/{quote(norm, safe='/')}", None, "", timeout)

    async def fetch_data(self, remote_path: str = "", *, timeout: Optional[float] = None) -> Any:
        norm = "/".join(split_path(remote_path))
        url_path = f"/d/{quote(norm, safe='/')}" if norm else "/d"
        raw = await asyncio.to_thread(self._http_request_sync, "GET", url_path, None, "", timeout)
        return json.loads(raw.decode("utf-8"))

    # --- Data & Command operations over Envelope v2.2 ---

    async def get(self, remote_path: str = "", default: Any = _UNSET, *, timeout: Optional[float] = None) -> Any:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "get", "params": {"path": norm}}, timeout=timeout)
        if resp.get("code") == -3 and default is not _UNSET:
            return default
        val = (unwrap_reply(resp) or {}).get("value")
        return default if val is None and default is not _UNSET else val

    async def set(self, remote_path: str, value: Any, *, timeout: Optional[float] = None) -> None:
        norm = "/".join(split_path(remote_path))
        reply = await self._request({"op": "set", "params": {"path": norm, "value": value}}, timeout=timeout)
        unwrap_reply(reply)
        self._apply_incoming_data(norm, value, depth=-1 if isinstance(value, dict) else 0, flags=COPY_DEFAULT)

    async def pull(
        self,
        remote_path: str = "",
        *,
        depth: int = -1,
        format: Optional[str] = None,
        timeout: Optional[float] = None,
    ) -> Any:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {"path": norm, "depth": depth}
        if format:
            params["format"] = format
        resp = await self._request({"op": "pull", "params": params}, timeout=timeout)
        data = unwrap_reply(resp) or {}
        if format:
            return data
        if "tree" in data:
            self._apply_incoming_data(norm, data["tree"], depth=depth)
        return data.get("tree")

    async def push(
        self,
        remote_path: str,
        tree: Any,
        *,
        flags: Optional[int] = None,
        insert: bool = True,
        replace: bool = True,
        remove: bool = False,
        update: bool = False,
        timeout: Optional[float] = None,
    ) -> None:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {
            "path": norm,
            "tree": tree.to_native() if isinstance(tree, Data) else tree,
            "insert": insert,
            "replace": replace,
            "remove": remove,
            "update": update,
        }
        if flags is not None:
            params["flags"] = flags
        reply = await self._request({"op": "push", "params": params}, timeout=timeout)
        unwrap_reply(reply)
        # Match the server's merge policy without replaying identical events.
        mask = flags if flags is not None else (
            (COPY_INSERT if insert else 0) | (COPY_REPLACE if replace else 0)
            | (COPY_REMOVE if remove else 0)
        )
        self._apply_incoming_data(norm, params["tree"], flags=mask)

    async def meta(self, remote_path: str = "") -> Optional[Dict[str, Any]]:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "meta", "params": {"path": norm}})
        if resp.get("code") == -3:
            return None
        data = unwrap_reply(resp)
        return data if isinstance(data, dict) else None

    async def children(
        self,
        remote_path: str = "",
        *,
        offset: int = 0,
        limit: int = -1,
        value: bool = False,
        meta: bool = False,
    ) -> List[Dict[str, Any]]:
        norm = "/".join(split_path(remote_path))
        resp = await self._request(
            {
                "op": "children",
                "params": {
                    "path": norm,
                    "offset": offset,
                    "limit": limit,
                    "value": value,
                    "meta": meta,
                },
            }
        )
        items = (unwrap_reply(resp) or {}).get("children")
        return items if isinstance(items, list) else []

    async def erase(self, remote_path: str) -> bool:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "erase", "params": {"path": norm}})
        if norm and resp.get("code") == 0:
            with batch(origin=self._origin):
                self._mount_node().erase(norm)
        return resp.get("code", -1) == 0

    async def reorder(
        self,
        remote_path: str,
        *,
        order: Optional[Sequence[Union[int, str]]] = None,
        from_index: Optional[int] = None,
        to_index: Optional[int] = None,
    ) -> bool:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {"path": norm}
        if order is not None:
            params["order"] = list(order)
        elif from_index is not None and to_index is not None:
            params.update({"from": from_index, "to": to_index})
        else:
            raise ValueError("specify either order=[...] or both from_index and to_index")
        resp = await self._request({"op": "reorder", "params": params})
        if resp.get("code") != 0 or not (resp.get("data") or {}).get("changed", True):
            return False
        with batch(origin=self._origin):
            target = self._mount_node().find(norm) if norm else self._mount_node()
            if target is not None:
                if "order" in params:
                    target.reorder(params["order"])
                else:
                    target.reorder(params["from"], params["to"])
        return True

    async def trigger(self, remote_path: str = "") -> bool:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "trigger", "params": {"path": norm}})
        return resp.get("code", -1) == 0

    async def subscribe(
        self,
        remote_path: str = "",
        depth: int = -1,
        immediate: bool = True,
        *,
        once: bool = False,
    ) -> Any:
        norm = "/".join(split_path(remote_path))
        if self.service and self.service.http_only:
            raise ValueError("Subscriptions require a streaming transport")
        previous = self._subscriptions.get(norm)
        current = (depth, once)
        self._subscriptions[norm] = current
        try:
            params = {"path": norm, "depth": depth, "immediate": immediate, "once": once}
            resp = await self._request({"op": "subscribe", "params": params})
            snapshot = unwrap_reply(resp)
            if immediate and "data" in resp:
                self._apply_incoming_data(resp.get("path", norm), snapshot, depth=depth)
            return snapshot
        except BaseException:
            if self._subscriptions.get(norm) is current:
                if previous is None:
                    self._subscriptions.pop(norm, None)
                else:
                    self._subscriptions[norm] = previous
            raise

    async def unsubscribe(self, remote_path: str = "") -> None:
        norm = "/".join(split_path(remote_path))
        key = self.service.subscription_key(norm) if self.service else norm
        self._subscriptions.pop(key, None)
        if self.connected:
            await self._request({"op": "unsubscribe", "params": {"path": norm}})

    async def commands(self) -> List[Dict[str, Any]]:
        resp = await self._request({"op": "commands"})
        if resp.get("code") != 0:
            raise RuntimeError(resp.get("message") or "Command discovery failed")
        cmds = (resp.get("data") or {}).get("commands")
        cmd_list = cmds if isinstance(cmds, list) else []
        self._cmd._clear_remote_origin(self._origin)
        runner = self._call_remote_cmd
        self._cmd._set_remote_fallback(self._origin, runner)
        for item in cmd_list:
            if isinstance(item, dict) and item.get("name"):
                self._cmd._reg_remote(
                    {"name": str(item["name"]), "description": str(item.get("help", ""))},
                    self._origin,
                    runner,
                )
        return cmd_list

    async def describe(self, name: str) -> Optional[Dict[str, Any]]:
        resp = await self._request({"op": "describe", "params": {"name": name}})
        return resp.get("data") if resp.get("code", -1) == 0 else None

    async def call(
        self,
        key: str,
        params: Any = None,
        *,
        async_exec: bool = False,
        wait_result: bool = True,
        on_accepted: Optional[Callable[[], None]] = None,
        timeout: Optional[float] = None,
    ) -> Result:
        payload: Dict[str, Any] = {"cmd": key, "params": {} if params is None else params}
        if async_exec:
            payload["async"] = True
        resp = await self._request(
            payload,
            wait_async_result=(async_exec and wait_result),
            on_accepted=on_accepted,
            timeout=timeout,
        )
        if resp.get("accepted") and (not wait_result or (self.service and self.service.http_only)):
            return Result.accept()
        return Result(
            code=int(resp.get("code", 0)),
            message=str(resp.get("message", "")),
            data=resp.get("data"),
        )

    async def batch(
        self,
        requests: List[Dict[str, Any]],
        *,
        async_exec: bool = False,
        wait_result: bool = True,
        on_accepted: Optional[Callable[[], None]] = None,
        timeout: Optional[float] = None,
    ) -> List[Any]:
        payload: Dict[str, Any] = {"batch": requests}
        if async_exec:
            payload["async"] = True
        resp = await self._request(
            payload,
            wait_async_result=(async_exec and wait_result),
            on_accepted=on_accepted,
            timeout=timeout,
        )
        out = unwrap_reply(resp)
        return out if isinstance(out, list) else []

    async def _call_remote_cmd(self, key: str, params: CommandParams) -> Result:
        return await self.call(key, params)

    async def _request(
        self,
        payload: Dict[str, Any],
        *,
        timeout: Optional[float] = None,
        **options: Any,
    ) -> Dict[str, Any]:
        if not self.service or not self.service.connected:
            raise ConnectionError("Not connected")
        eff_timeout = self._timeout_seconds() if timeout is None else timeout
        try:
            return await self.service.send(payload, timeout=eff_timeout, **options)
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
            raise

    async def _reconnect_loop(self, gen: int) -> None:
        while not self._closed and gen == self._generation and self._reconnect_enabled():
            max_attempts = self._max_reconnect_attempts()
            if max_attempts > 0 and self._reconnect_attempts >= max_attempts:
                self._set_status("failed")
                return
            attempt = self._reconnect_attempts
            self._reconnect_attempts += 1
            self._runtime_node().update("reconnect_attempts", self._reconnect_attempts)
            self._set_status("reconnecting")
            base = max(10.0, self._reconnect_ms())
            cap = max(base, self._reconnect_max_ms())
            exp = min(cap, base * (2 ** min(attempt, 16)))
            delay_s = max(0.001, (exp * (0.75 + random.random() * 0.25)) / 1000.0)
            await asyncio.sleep(delay_s)
            if self._closed or self._connected or gen != self._generation:
                return
            connecting = self._start_connect()
            gen = self._generation
            try:
                await connecting
                return
            except Exception:
                continue


_links: Dict[str, NodeClient] = {}


async def connect(
    url: str = "",
    subscribe_root: Optional[bool] = None,
    *,
    http_url: Optional[str] = None,
    subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
    reconnect: Optional[bool] = None,
    reconnect_ms: Optional[int] = None,
    reconnect_max_ms: Optional[int] = None,
    max_reconnect_attempts: Optional[int] = None,
    timeout_ms: Optional[int] = None,
    registry: Optional[CommandRegistry] = None,
    http_transport: Optional[Any] = None,
) -> NodeClient:
    return await mount(
        "",
        url,
        subscribe_root=subscribe_root,
        http_url=http_url,
        subscribe_paths=subscribe_paths,
        reconnect=reconnect,
        reconnect_ms=reconnect_ms,
        reconnect_max_ms=reconnect_max_ms,
        max_reconnect_attempts=max_reconnect_attempts,
        timeout_ms=timeout_ms,
        registry=registry,
        http_transport=http_transport,
    )


async def mount(
    mount_path: str,
    url: str = "",
    subscribe_root: Optional[bool] = None,
    *,
    http_url: Optional[str] = None,
    subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
    reconnect: Optional[bool] = None,
    reconnect_ms: Optional[int] = None,
    reconnect_max_ms: Optional[int] = None,
    max_reconnect_attempts: Optional[int] = None,
    timeout_ms: Optional[int] = None,
    registry: Optional[CommandRegistry] = None,
    http_transport: Optional[Any] = None,
) -> NodeClient:
    norm = "/".join(split_path(mount_path))
    await unmount(norm)
    link = NodeClient(
        url,
        norm,
        http_url=http_url,
        subscribe_root=subscribe_root,
        subscribe_paths=subscribe_paths,
        reconnect=reconnect,
        reconnect_ms=reconnect_ms,
        reconnect_max_ms=reconnect_max_ms,
        max_reconnect_attempts=max_reconnect_attempts,
        timeout_ms=timeout_ms,
        registry=registry,
        http_transport=http_transport,
    )
    _links[norm] = link
    try:
        return await link.connect(subscribe_root=subscribe_root)
    except BaseException:
        if _links.get(norm) is link:
            await unmount(norm)
        raise


async def unmount(mount_path: str = "") -> None:
    norm = "/".join(split_path(mount_path))
    link = _links.pop(norm, None)
    if link is not None:
        await link.close()
