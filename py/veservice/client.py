"""A protocol-only client. Importing veservice never initializes a Vein runtime."""

from __future__ import annotations

import asyncio
import http.client
import inspect
import json
import threading
from typing import Any
from urllib.parse import urlsplit

from .tcp import TcpChannel

_UNSET = object()


def _fail(code: int, message: str = "", data: Any = None) -> RuntimeError:
    err = RuntimeError(message or f"Operation failed ({code})")
    err.code = code  # type: ignore[attr-defined]
    err.data = data  # type: ignore[attr-defined]
    return err


def _path(value):
    return "/".join(part for part in value.split("/") if part)


def _data(reply):
    code = reply.get("code")
    if not isinstance(code, int) or isinstance(code, bool):
        raise _fail(-1, reply.get("message") or "Invalid reply code", reply.get("data"))
    if code < 0:
        raise _fail(code, reply.get("message") or f"Operation failed ({code})", reply.get("data"))
    return reply.get("data")


class AsyncVeClient:
    """Explicit requests and callbacks only. No command discovery, state tree or implicit subscriptions."""

    def __init__(self, url="http://localhost:12000", transport=None, timeout=30, http_transport=None):
        if "://" not in url:
            url = f"{transport or 'http'}://{url}"
        if transport == "msgpack":
            url = "msgpack://" + url.split("://", 1)[1]
        parts = urlsplit(url)
        scheme = parts.scheme
        if scheme not in ("http", "https", "ws", "wss", "tcp", "msgpack"):
            raise ValueError(f"Unknown transport: {scheme}")
        if transport and transport != {"https": "http", "wss": "ws"}.get(scheme, scheme):
            raise ValueError(f"Transport {transport} disagrees with {url}")
        self.url = url
        self.timeout = timeout
        self.http_only = scheme in ("http", "https")
        self.connected = False
        self.on_disconnect = None
        self.on_traffic = None
        self._http_transport = http_transport
        self._http_scheme = scheme
        self._http_host = parts.hostname or "localhost"
        self._http_port = parts.port or (443 if scheme == "https" else 80)
        self._http_target = (parts.path.rstrip("/") + "/ve") or "/ve"
        self._http_pool = []
        self._http_pool_lock = threading.Lock()
        self._lock = asyncio.Lock()
        self._closed = False
        self._stream = None
        self._reader = None
        self._next_id = 1
        self._pending = {}
        self._callbacks = {}
        self._aliases = {}

    async def _open_socket(self, url):
        if urlsplit(url).scheme in ("tcp", "msgpack"):
            return await TcpChannel.open(url)
        import websockets

        return await websockets.connect(url)

    async def connect(self, *, timeout=None):
        eff_timeout = self.timeout if timeout is None else timeout
        async with self._lock:
            if self.connected:
                return self
            if self._closed:
                raise ConnectionError("Closed")
            if not self.http_only:
                self._stream = await asyncio.wait_for(self._open_socket(self.url), eff_timeout)
                self._reader = asyncio.create_task(self._receive(self._stream))
            self.connected = True
            return self

    def _close_http_pool(self):
        with self._http_pool_lock:
            conns = list(self._http_pool)
            self._http_pool.clear()
        for conn in conns:
            try:
                conn.close()
            except Exception:
                pass

    def _disconnect(self, error):
        self.connected = False
        self._closed = True
        self._callbacks.clear()
        self._aliases.clear()
        self._close_http_pool()
        for future, *_ in self._pending.values():
            if not future.done():
                future.set_exception(error)
        self._pending.clear()
        if self.on_disconnect:
            self.on_disconnect(error)

    async def close(self):
        if not self._closed:
            self._disconnect(ConnectionError("Closed"))
        if self._reader and self._reader is not asyncio.current_task():
            if not self._reader.done():
                self._reader.cancel()
            await asyncio.gather(self._reader, return_exceptions=True)
        if self._stream is not None:
            stream = self._stream
            self._stream = None
            try:
                await stream.close()
            except Exception:
                pass

    async def _receive(self, stream):
        error = ConnectionError("Disconnected")
        try:
            frames = None if isinstance(stream, TcpChannel) else aiter(stream)
            while True:
                if isinstance(stream, TcpChannel):
                    msg, size = await stream.receive()
                else:
                    raw = await anext(frames)
                    msg = json.loads(raw)
                    size = len(raw.encode()) if isinstance(raw, str) else len(raw)
                if self.on_traffic:
                    self.on_traffic(0, size)
                if msg.get("event") == "data.changed":
                    path = _path(msg.get("path") or "")
                    key = self._aliases.get(path, path)
                    item = self._callbacks.get(key)
                    if item:
                        if item[1]:
                            self._callbacks.pop(key, None)
                            self._aliases.pop(path, None)
                        for cb in tuple(item[2]):
                            asyncio.get_running_loop().call_soon(cb, path, msg.get("data"))
                    continue
                request = self._pending.get(msg.get("id"))
                if not request or "code" not in msg:
                    continue
                future, wait, accepted, on_reply = request
                if future.done():
                    continue
                if msg.get("accepted"):
                    if accepted:
                        accepted()
                    if wait:
                        continue
                if on_reply is not None:
                    on_reply(msg)
                future.set_result(msg)
        except (EOFError, StopAsyncIteration):
            pass
        except Exception as exc:
            error = ConnectionError(str(exc))
        finally:
            if not self._closed:
                self._disconnect(error)
            if self._stream is stream:
                self._stream = None
            try:
                await stream.close()
            except Exception:
                pass

    def _make_http_conn(self, timeout):
        cls = http.client.HTTPSConnection if self._http_scheme == "https" else http.client.HTTPConnection
        return cls(self._http_host, self._http_port, timeout=timeout)

    def _post(self, body, timeout):
        headers = {"Content-Type": "application/json", "Connection": "keep-alive"}
        with self._http_pool_lock:
            conn = self._http_pool.pop() if self._http_pool else None
        if conn is None or conn.sock is None or conn.sock.fileno() < 0:
            conn = self._make_http_conn(timeout)
        try:
            conn.timeout = timeout
            if conn.sock is not None:
                conn.sock.settimeout(timeout)
            # A lost reply can mean the command already ran. Never replay a POST.
            conn.request("POST", self._http_target, body=body, headers=headers)
            resp = conn.getresponse()
            raw = resp.read()
            if not resp.will_close:
                with self._http_pool_lock:
                    if len(self._http_pool) < 8 and not self._closed:
                        self._http_pool.append(conn)
                        conn = None
            if resp.status < 200 or resp.status >= 300:
                raise ConnectionError(f"HTTP {resp.status} {self._http_target}")
            return raw
        finally:
            if conn is not None:
                conn.close()

    async def send(self, message, *, wait_async_result=False, on_accepted=None, timeout=None):
        """Send one envelope. Return the reply with code, message and data intact."""
        return await self._send(
            message,
            wait_async_result=wait_async_result,
            on_accepted=on_accepted,
            timeout=timeout,
        )

    async def _send(self, message, *, wait_async_result=False, on_accepted=None, timeout=None, on_reply=None):
        eff_timeout = self.timeout if timeout is None else timeout
        await self.connect(timeout=eff_timeout)
        request_id = self._next_id
        self._next_id += 1
        payload = {**message, "id": request_id}
        if self.http_only:
            body = json.dumps(payload, ensure_ascii=False).encode()
            if self._http_transport is not None:
                endpoint = self.url.rstrip("/") + "/ve"
                if inspect.iscoroutinefunction(self._http_transport):
                    raw = await asyncio.wait_for(self._http_transport(endpoint, body, eff_timeout), eff_timeout)
                else:
                    res = await asyncio.to_thread(self._http_transport, endpoint, body, eff_timeout)
                    raw = await asyncio.wait_for(res, eff_timeout) if inspect.isawaitable(res) else res
            else:
                raw = await asyncio.to_thread(self._post, body, eff_timeout)
            if self._closed:
                raise ConnectionError("Closed")
            if self.on_traffic:
                self.on_traffic(len(body), len(raw))
            reply = json.loads(raw)
            if reply.get("accepted") and on_accepted:
                on_accepted()
            if on_reply is not None:
                on_reply(reply)
            return reply

        stream = self._stream
        if stream is None or self._closed:
            raise ConnectionError("Closed")
        future = asyncio.get_running_loop().create_future()
        self._pending[request_id] = (future, wait_async_result, on_accepted, on_reply)
        try:
            if isinstance(stream, TcpChannel):
                size = await stream.send_envelope(payload)
            else:
                text = json.dumps(payload, ensure_ascii=False)
                await stream.send(text)
                size = len(text.encode())
            if self.on_traffic:
                self.on_traffic(size, 0)
            return await asyncio.wait_for(future, eff_timeout)
        finally:
            self._pending.pop(request_id, None)

    async def op(self, op, *, timeout=None, **params):
        return _data(await self.send({"op": op, "params": params}, timeout=timeout))

    async def get(self, path="/", default=_UNSET, *, timeout=None):
        reply = await self.send({"op": "get", "params": {"path": _path(path)}}, timeout=timeout)
        if reply.get("code") == -3 and default is not _UNSET:
            return default
        value = (_data(reply) or {}).get("value")
        return default if value is None and default is not _UNSET else value

    async def set(self, path, value, *, timeout=None):
        await self.op("set", path=_path(path), value=value, timeout=timeout)
        return True

    async def pull(self, path="/", depth=-1, *, format=None, timeout=None):
        params = {"path": _path(path), "depth": depth}
        if format:
            params["format"] = format
        data = await self.op("pull", timeout=timeout, **params) or {}
        return data if format else data.get("tree")

    tree = pull

    async def push(self, path, tree, *, timeout=None, **options):
        await self.op("push", path=_path(path), tree=tree, timeout=timeout, **options)
        return True

    async def val(self, path, value=_UNSET, *, timeout=None):
        return (
            await self.get(path, timeout=timeout)
            if value is _UNSET
            else await self.set(path, value, timeout=timeout)
        )

    async def meta(self, path="/", *, timeout=None):
        reply = await self.send({"op": "meta", "params": {"path": _path(path)}}, timeout=timeout)
        if reply.get("code") == -3:
            return None
        return _data(reply)

    async def children(self, path="/", *, timeout=None, **options):
        return (await self.op("children", path=_path(path), timeout=timeout, **options) or {}).get("children") or []

    async def list(self, path="/", *, timeout=None):
        return await self.children(path, timeout=timeout)

    async def trigger(self, path="/", *, timeout=None):
        reply = await self.send({"op": "trigger", "params": {"path": _path(path)}}, timeout=timeout)
        if reply.get("code") == -3:
            return False
        _data(reply)
        return True

    async def erase(self, path, *, timeout=None):
        reply = await self.send({"op": "erase", "params": {"path": _path(path)}}, timeout=timeout)
        if reply.get("code") == -3:
            return False
        _data(reply)
        return True

    rm = erase

    async def reorder(self, path, *, order=None, from_index=None, to_index=None, timeout=None):
        if order is not None:
            return await self.op("reorder", path=_path(path), order=list(order), timeout=timeout)
        if from_index is None or to_index is None:
            raise ValueError("Expected order or from_index and to_index")
        return await self.op("reorder", path=_path(path), timeout=timeout, **{"from": from_index, "to": to_index})

    async def command(
        self,
        name,
        args=None,
        *,
        async_exec=False,
        wait_async_result=False,
        on_accepted=None,
        timeout=None,
    ):
        payload = {"cmd": name, "params": {} if args is None else args}
        if async_exec:
            payload["async"] = True
        return _data(
            await self.send(
                payload,
                wait_async_result=wait_async_result,
                on_accepted=on_accepted,
                timeout=timeout,
            )
        )

    async def commands(self, *, timeout=None):
        return (await self.op("commands", timeout=timeout) or {}).get("commands") or []

    cmds = commands

    async def describe(self, name, *, timeout=None):
        reply = await self.send({"op": "describe", "params": {"name": name}}, timeout=timeout)
        if reply.get("code") == -3:
            return None
        return _data(reply)

    async def batch(
        self,
        items,
        *,
        async_exec=False,
        wait_async_result=False,
        on_accepted=None,
        timeout=None,
    ):
        payload = {"batch": items}
        if async_exec:
            payload["async"] = True
        return (
            _data(
                await self.send(
                    payload,
                    wait_async_result=wait_async_result,
                    on_accepted=on_accepted,
                    timeout=timeout,
                )
            )
            or []
        )

    async def ping(self, *, timeout=None):
        try:
            await self.op("meta", path="", timeout=timeout)
            return True
        except (OSError, asyncio.TimeoutError, RuntimeError):
            return False

    async def subscribe(self, path, callback, depth=-1, once=False, immediate=False, *, timeout=None):
        if self.http_only:
            raise ValueError("Subscriptions require a streaming transport")
        key = _path(path)
        current = self._callbacks.get(key)
        if current and current[:2] != (depth, once):
            raise ValueError("Subscriptions on a path must share depth and once")
        callbacks = current[2] if current else set()
        callbacks.add(callback)
        self._callbacks[key] = (depth, once, callbacks)

        def _bind_alias(rep):
            if rep.get("code") != 0:
                return
            self._aliases = {p: k for p, k in self._aliases.items() if k != key and p != key}
            if isinstance(rep.get("path"), str):
                self._aliases[_path(rep["path"])] = key

        try:
            if not current:
                params = {"path": key, "depth": depth, "once": once, "immediate": immediate}
                reply = await self._send(
                    {"op": "subscribe", "params": params},
                    timeout=timeout,
                    on_reply=_bind_alias,
                )
                initial = _data(reply)
                if immediate:
                    callback(_path(reply.get("path") or key), initial)
            elif immediate:
                pulled = await self.pull(key, depth, timeout=timeout)
                canonical = next((p for p, k in self._aliases.items() if k == key), key)
                callback(canonical, pulled)
        except BaseException:
            callbacks.discard(callback)
            entry = self._callbacks.get(key)
            if not callbacks and entry and entry[2] is callbacks:
                self._callbacks.pop(key, None)
            raise

        async def unsubscribe():
            callbacks.discard(callback)
            entry = self._callbacks.get(key)
            if not callbacks and entry and entry[2] is callbacks:
                await self.unsubscribe(key)

        return unsubscribe

    async def unsubscribe(self, path, *, timeout=None):
        req_key = _path(path)
        key = self._aliases.get(req_key, req_key)
        self._callbacks.pop(key, None)
        self._aliases = {p: k for p, k in self._aliases.items() if k != key and p != req_key}
        if self.connected:
            def _clear_alias(rep):
                if rep.get("code") != 0:
                    return
                self._aliases = {p: k for p, k in self._aliases.items() if k != key and p != req_key}

            reply = await self._send(
                {"op": "unsubscribe", "params": {"path": req_key}},
                timeout=timeout,
                on_reply=_clear_alias,
            )
            if reply.get("code") != -3:
                _data(reply)

    async def __aenter__(self):
        return await self.connect()

    async def __aexit__(self, *exc):
        await self.close()


class VeClient:
    """Blocking client. The worker loop receives notifications between calls."""

    def __init__(self, url="tcp://localhost:12200", transport=None, timeout=30, http_transport=None):
        if "://" not in url and transport is None:
            transport = "tcp"
        self._client = AsyncVeClient(url, transport, timeout, http_transport=http_transport)
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._loop.run_forever, daemon=True)
        self._thread.start()

    def _run(self, method, *args, **kwargs) -> Any:
        if self._loop.is_closed():
            raise ConnectionError("Closed")
        if threading.current_thread() is self._thread:
            raise RuntimeError("Blocking calls cannot run inside a subscription callback")
        return asyncio.run_coroutine_threadsafe(method(*args, **kwargs), self._loop).result()

    def send(self, message, **options):
        return self._run(self._client.send, message, **options)

    def get(self, path="/", default=_UNSET, *, timeout=None):
        return self._run(self._client.get, path, default, timeout=timeout)

    def set(self, path, value, *, timeout=None):
        return self._run(self._client.set, path, value, timeout=timeout)

    def pull(self, path="/", depth=-1, *, format=None, timeout=None):
        return self._run(self._client.pull, path, depth, format=format, timeout=timeout)

    tree = pull

    def push(self, path, tree, *, timeout=None, **options):
        return self._run(self._client.push, path, tree, timeout=timeout, **options)

    def val(self, path, value=_UNSET, *, timeout=None):
        return self._run(self._client.val, path, value, timeout=timeout)

    def meta(self, path="/", *, timeout=None):
        return self._run(self._client.meta, path, timeout=timeout)

    def children(self, path="/", *, timeout=None, **options):
        return self._run(self._client.children, path, timeout=timeout, **options)

    def list(self, path="/", *, timeout=None):
        return self._run(self._client.list, path, timeout=timeout)

    def trigger(self, path, *, timeout=None):
        return self._run(self._client.trigger, path, timeout=timeout)

    def erase(self, path, *, timeout=None):
        return self._run(self._client.erase, path, timeout=timeout)

    rm = erase

    def reorder(self, path, **kwargs):
        return self._run(self._client.reorder, path, **kwargs)

    def command(self, name, args=None, **kwargs):
        return self._run(self._client.command, name, args, **kwargs)

    def commands(self, *, timeout=None):
        return self._run(self._client.commands, timeout=timeout)

    cmds = commands

    def describe(self, name, *, timeout=None):
        return self._run(self._client.describe, name, timeout=timeout)

    def op(self, op, *, timeout=None, **params):
        return self._run(self._client.op, op, timeout=timeout, **params)

    def batch(self, items, **kwargs):
        return self._run(self._client.batch, items, **kwargs)

    def ping(self, *, timeout=None):
        return not self._loop.is_closed() and self._run(self._client.ping, timeout=timeout)

    def subscribe(self, path, callback, depth=-1, once=False, immediate=False, *, timeout=None):
        unsub = self._run(self._client.subscribe, path, callback, depth, once, immediate, timeout=timeout)
        return lambda: self._run(unsub)

    def unsubscribe(self, path, *, timeout=None):
        self._run(self._client.unsubscribe, path, timeout=timeout)

    def close(self):
        if self._loop.is_closed():
            return
        if threading.current_thread() is self._thread:
            raise RuntimeError("Close the client outside the subscription callback")
        try:
            self._run(self._client.close)
            self._run(self._loop.shutdown_default_executor)
        finally:
            self._loop.call_soon_threadsafe(self._loop.stop)
            self._thread.join()
            self._loop.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
