"""Unified VE NodeClient speaking Envelope v2.2 + Node HTTP routes (/d, /a, /cmd, /data, /asset, /command).

Delegates all Envelope v2.2 protocol operations to ``AsyncVeClient`` (``veservice``) and adds:
  - Config at ``ve/service/node/client/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,reconnect_max_ms,max_reconnect_attempts,timeout_ms}``
  - Runtime state at ``ve/service/node/client/<linkKey>/runtime/{connected,state,reconnect_attempts,last_error,bytes_sent,bytes_received,messages_received,events_received,commands}``
  - Local ``Data`` tree mirroring, reconnect + subscription restore, and HTTP Asset routes.
"""

from __future__ import annotations

import asyncio
import json
import random
from typing import Any, Callable, Dict, List, Optional, Sequence, Union
from urllib.parse import quote, urlparse
import urllib.request

from veservice import AsyncVeClient
from .asset import Asset, AssetMountTable, asset as global_asset
from .command import Result
from .data import (
    COPY_DEFAULT,
    COPY_INSERT,
    COPY_REPLACE,
    COPY_REMOVE,
    COPY_STRICT,
    COPY_UPDATE,
    Data,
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
    """Mirror remote children onto the local process root while preserving local ve/."""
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
        http_transport: Optional[Any] = None,
    ) -> None:
        self._mount_path = "/".join(split_path(mount_path))
        self._root_getter = root_getter
        self._assets = assets
        link_key = self._mount_path or "root"
        self._link_path = f"ve/service/node/client/{link_key}"
        self._http_transport = http_transport
        self.service: Optional[AsyncVeClient] = None
        self._active_url = ""
        self._generation = 0
        self._connecting_task: Optional[asyncio.Task[NodeClient]] = None
        self._reconnect_task: Optional[asyncio.Task[None]] = None
        self._bg_tasks: set[asyncio.Task[Any]] = set()
        self._reconnect_attempts = 0
        self._url_unsub: Optional[Callable[[], None]] = None
        self._subscriptions: Dict[str, Dict[str, Any]] = {}
        self._connected = False
        self._status = "disconnected"
        self._closed = False

        cfg = self._config_node()
        resolved_url = str(url or cfg.get("url", ""))
        # An empty override follows config/url through the http_url property.
        if http_url is None and resolved_url == cfg.get("url"):
            http_url = cfg.get("http_url")
        eff_sub_root = bool(cfg.get("subscribe_root", False) if subscribe_root is None else subscribe_root)
        eff_reconnect = bool(cfg.get("reconnect", True) if reconnect is None else reconnect)
        eff_reconnect_ms = int(cfg.get("reconnect_ms", 1000) if reconnect_ms is None else reconnect_ms) or 1000
        eff_reconnect_max_ms = int(
            cfg.get("reconnect_max_ms", 30000) if reconnect_max_ms is None else reconnect_max_ms
        ) or 30000
        eff_max_attempts = int(
            cfg.get("max_reconnect_attempts", 0) if max_reconnect_attempts is None else max_reconnect_attempts
        )
        eff_timeout = int(cfg.get("timeout_ms", 15000) if timeout_ms is None else timeout_ms) or 15000

        cfg.update("url", resolved_url)
        cfg.update("http_url", http_url or "")
        cfg.update("mount_path", self._mount_path)
        cfg.update("subscribe_root", eff_sub_root)
        if subscribe_paths is not None:
            cfg.at("subscribe_paths").from_native(list(subscribe_paths), COPY_STRICT)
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

    def _eff_timeout(self, timeout: Optional[float]) -> float:
        return self._timeout_seconds() if timeout is None else timeout

    def _reconnect_enabled(self) -> bool:
        return bool(self._config_node().get("reconnect", True))

    def _reconnect_ms(self) -> float:
        return float(self._config_node().get("reconnect_ms", 1000)) or 1000.0

    def _reconnect_max_ms(self) -> float:
        return float(self._config_node().get("reconnect_max_ms", 30000)) or 30000.0

    def _max_reconnect_attempts(self) -> int:
        return int(self._config_node().get("max_reconnect_attempts", 0) or 0)

    def _resolve_initial_targets(self) -> Optional[List[Union[str, Dict[str, Any]]]]:
        node = self._config_node().find("subscribe_paths")
        if node is None:
            return None
        val = node.to_native()
        if not isinstance(val, list) or not val:
            return None
        out: List[Union[str, Dict[str, Any]]] = []
        for item in val:
            if isinstance(item, str):
                out.append(item)
            elif isinstance(item, dict) and isinstance(item.get("path"), str):
                out.append(item)
        return out or None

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
        mount = self._mount_node()
        target = mount if not norm_p else mount.at(norm_p)
        if depth == 0:
            target.update(payload)
        elif target is self._root_getter():
            _sync_global_root(target, Data(target.name()).from_native(payload), flags)
        else:
            target.from_native(payload, flags | COPY_UPDATE)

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

    def _clear_remote_commands(self) -> None:
        self._runtime_node().erase("commands")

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
        self._clear_remote_commands()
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
            for sub in self._subscriptions.values():
                sub["stop"] = None

            def _on_traffic(sent: int, received: int) -> None:
                if gen != self._generation:
                    return
                rt = self._runtime_node()
                if sent:
                    rt.set("bytes_sent", int(rt.get("bytes_sent", 0) or 0) + sent)
                if received:
                    rt.set("bytes_received", int(rt.get("bytes_received", 0) or 0) + received)
                    rt.set("messages_received", int(rt.get("messages_received", 0) or 0) + 1)

            def _on_disconnect(error: Exception) -> None:
                if gen != self._generation:
                    return
                self._clear_remote_commands()
                if self._closed:
                    self._set_status("disconnected")
                    return
                self._runtime_node().update("last_error", str(error))
                if self._reconnect_enabled():
                    self._schedule_reconnect(gen)
                else:
                    self._set_status("disconnected")

            service.on_traffic = _on_traffic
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
                    self._clear_remote_commands()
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
            for p, sub in list(self._subscriptions.items()):
                if not sub["once"]:
                    await self.subscribe(p, depth=sub["depth"], immediate=True)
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
        self._clear_remote_commands()
        self._set_status("disconnected")
        slot = self.data().find("_client")
        if slot is not None and slot.get() is self:
            self.data().erase("_client")

    # --- Asset operations over NodeHttpServer (/a, /asset, /d) ---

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
        eff_timeout = self._eff_timeout(timeout)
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

    # --- Data & Command operations over Envelope v2.2 (delegating to AsyncVeClient) ---

    async def _track(self, fn: Callable[[AsyncVeClient], Any]) -> Any:
        service = self.service
        if not service or not service.connected:
            raise ConnectionError("Not connected")
        try:
            return await fn(service)
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
            raise

    async def get(self, remote_path: str = "", default: Any = _UNSET, *, timeout: Optional[float] = None) -> Any:
        eff_timeout = self._eff_timeout(timeout)
        if default is _UNSET:
            return await self._track(lambda s: s.get(remote_path, timeout=eff_timeout))
        return await self._track(lambda s: s.get(remote_path, default, timeout=eff_timeout))

    async def set(self, remote_path: str, value: Any, *, timeout: Optional[float] = None) -> None:
        norm = "/".join(split_path(remote_path))
        eff_timeout = self._eff_timeout(timeout)
        await self._track(lambda s: s.set(norm, value, timeout=eff_timeout))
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
        eff_timeout = self._eff_timeout(timeout)
        out = await self._track(lambda s: s.pull(norm, depth, format=format, timeout=eff_timeout))
        if not format:
            self._apply_incoming_data(norm, out, depth=depth)
        return out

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
        native_tree = tree.to_native() if isinstance(tree, Data) else tree
        eff_timeout = self._eff_timeout(timeout)
        push_opts: Dict[str, Any] = {
            "insert": insert,
            "replace": replace,
            "remove": remove,
            "update": update,
        }
        if flags is not None:
            push_opts["flags"] = flags
        await self._track(lambda s: s.push(norm, native_tree, timeout=eff_timeout, **push_opts))
        mask = flags if flags is not None else (
            (COPY_INSERT if insert else 0) | (COPY_REPLACE if replace else 0)
            | (COPY_REMOVE if remove else 0)
        )
        self._apply_incoming_data(norm, native_tree, flags=mask)

    async def meta(self, remote_path: str = "", *, timeout: Optional[float] = None) -> Optional[Dict[str, Any]]:
        eff_timeout = self._eff_timeout(timeout)
        data = await self._track(lambda s: s.meta(remote_path, timeout=eff_timeout))
        return data if isinstance(data, dict) else None

    async def children(
        self,
        remote_path: str = "",
        *,
        offset: int = 0,
        limit: int = -1,
        value: bool = False,
        meta: bool = False,
        timeout: Optional[float] = None,
    ) -> List[Dict[str, Any]]:
        eff_timeout = self._eff_timeout(timeout)
        return await self._track(
            lambda s: s.children(
                remote_path,
                timeout=eff_timeout,
                offset=offset,
                limit=limit,
                value=value,
                meta=meta,
            )
        )

    async def erase(self, remote_path: str, *, timeout: Optional[float] = None) -> bool:
        norm = "/".join(split_path(remote_path))
        eff_timeout = self._eff_timeout(timeout)
        ok = bool(await self._track(lambda s: s.erase(norm, timeout=eff_timeout)))
        if norm and ok:
            self._mount_node().erase(norm)
        return ok

    async def reorder(
        self,
        remote_path: str,
        *,
        order: Optional[Sequence[Union[int, str]]] = None,
        from_index: Optional[int] = None,
        to_index: Optional[int] = None,
        timeout: Optional[float] = None,
    ) -> bool:
        norm = "/".join(split_path(remote_path))
        eff_timeout = self._eff_timeout(timeout)
        data = await self._track(
            lambda s: s.reorder(norm, order=order, from_index=from_index, to_index=to_index, timeout=eff_timeout)
        )
        if not (data or {}).get("changed", True):
            return False
        target = self._mount_node().find(norm) if norm else self._mount_node()
        if target is not None:
            if order is not None:
                target.reorder(list(order))
            else:
                assert from_index is not None and to_index is not None
                target.reorder(from_index, to_index)
        return True

    async def trigger(self, remote_path: str = "", *, timeout: Optional[float] = None) -> bool:
        eff_timeout = self._eff_timeout(timeout)
        return bool(await self._track(lambda s: s.trigger(remote_path, timeout=eff_timeout)))

    async def subscribe(
        self,
        remote_path: str = "",
        depth: int = -1,
        immediate: bool = True,
        *,
        once: bool = False,
        timeout: Optional[float] = None,
    ) -> Any:
        norm = "/".join(split_path(remote_path))
        if self.service and self.service.http_only:
            raise ValueError("Subscriptions require a streaming transport")

        gen = self._generation
        previous = self._subscriptions.get(norm)
        eff_timeout = self._eff_timeout(timeout)
        snapshot: Any = None
        initial_pending = immediate
        canonical = norm

        def _handler(event_path: str, payload: Any) -> None:
            nonlocal snapshot, initial_pending, canonical
            if gen != self._generation:
                return
            canonical = event_path
            if initial_pending:
                initial_pending = False
                snapshot = payload
                self._apply_incoming_data(event_path, payload, depth)
                return
            rt = self._runtime_node()
            rt.set("events_received", int(rt.get("events_received", 0) or 0) + 1)
            if once:
                self._subscriptions.pop(norm, None)
            self._apply_incoming_data(event_path, payload, depth)

        if previous and previous.get("stop") is not None and (
            previous["depth"] != depth or previous["once"] != once
        ):
            try:
                await previous["stop"]()
            except Exception:
                pass

        stop = await self._track(
            lambda s: s.subscribe(
                norm, _handler, depth=depth, once=once, immediate=immediate, timeout=eff_timeout
            )
        )
        initial_pending = False
        if previous and previous.get("stop") is not None and (
            previous["depth"] == depth and previous["once"] == once
        ):
            await previous["stop"]()
        self._subscriptions[norm] = {
            "depth": depth,
            "once": once,
            "canonical": canonical,
            "stop": stop,
        }
        return snapshot

    async def unsubscribe(self, remote_path: str = "", *, timeout: Optional[float] = None) -> None:
        norm = "/".join(split_path(remote_path))
        for k, sub in list(self._subscriptions.items()):
            if k == norm or sub.get("canonical") == norm:
                self._subscriptions.pop(k, None)
        if self.connected:
            eff_timeout = self._eff_timeout(timeout)
            await self._track(lambda s: s.unsubscribe(norm, timeout=eff_timeout))

    async def commands(self, *, timeout: Optional[float] = None) -> List[Dict[str, Any]]:
        eff_timeout = self._eff_timeout(timeout)
        cmd_list = await self._track(lambda s: s.commands(timeout=eff_timeout))
        node = self._runtime_node().at("commands").reserve(0, 0)
        node.clear()
        for item in cmd_list:
            if isinstance(item, dict) and item.get("name"):
                node.append(str(item["name"])).set(str(item.get("help", "")))
        return cmd_list

    async def describe(self, name: str, *, timeout: Optional[float] = None) -> Optional[Dict[str, Any]]:
        eff_timeout = self._eff_timeout(timeout)
        return await self._track(lambda s: s.describe(name, timeout=eff_timeout))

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
        eff_timeout = self._eff_timeout(timeout)
        resp = await self._track(
            lambda s: s.send(
                payload,
                wait_async_result=(async_exec and wait_result),
                on_accepted=on_accepted,
                timeout=eff_timeout,
            )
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
        eff_timeout = self._eff_timeout(timeout)
        return await self._track(
            lambda s: s.batch(
                requests,
                async_exec=async_exec,
                wait_async_result=(async_exec and wait_result),
                on_accepted=on_accepted,
                timeout=eff_timeout,
            )
        )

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


def _client_slot(mount_path: str, root_getter: Callable[[], Data] = global_data.root) -> Optional[Data]:
    link_key = "/".join(split_path(mount_path)) or "root"
    return root_getter().find(f"ve/service/node/client/{link_key}/_client")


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
    root_getter: Callable[[], Data] = global_data.root,
    assets: AssetMountTable = global_asset,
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
        root_getter=root_getter,
        assets=assets,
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
    root_getter: Callable[[], Data] = global_data.root,
    assets: AssetMountTable = global_asset,
    http_transport: Optional[Any] = None,
) -> NodeClient:
    norm = "/".join(split_path(mount_path))
    await unmount(norm, root_getter=root_getter)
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
        root_getter=root_getter,
        assets=assets,
        http_transport=http_transport,
    )
    link.data().at("_client").set(link)
    try:
        return await link.connect(subscribe_root=subscribe_root)
    except BaseException:
        slot = link.data().find("_client")
        if slot is not None and slot.get() is link:
            await unmount(norm, root_getter=root_getter)
        raise


async def unmount(mount_path: str = "", *, root_getter: Callable[[], Data] = global_data.root) -> None:
    slot = _client_slot(mount_path, root_getter)
    link = slot.get() if slot is not None else None
    if isinstance(link, NodeClient):
        await link.close()


async def run(
    key: str,
    params: Any = None,
    *,
    mount: str = "",
    root_getter: Callable[[], Data] = global_data.root,
    async_exec: bool = False,
    wait_result: bool = True,
    on_accepted: Optional[Callable[[], None]] = None,
    timeout: Optional[float] = None,
) -> Result:
    slot = _client_slot(mount, root_getter)
    link = slot.get() if slot is not None else None
    if not isinstance(link, NodeClient):
        raise ConnectionError("Not connected")
    return await link.call(
        key,
        params,
        async_exec=async_exec,
        wait_result=wait_result,
        on_accepted=on_accepted,
        timeout=timeout,
    )
