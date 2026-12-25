"""A protocol-only client. Importing veservice never initializes a Vein runtime."""

from __future__ import annotations

import asyncio
import json
import threading
import urllib.request
from typing import Any
from urllib.parse import urlsplit

from .tcp import TcpChannel

_UNSET = object()


def _path(value):
    return "/".join(part for part in value.split("/") if part)


def _data(reply):
    if reply.get("code") != 0:
        raise RuntimeError(reply.get("message") or f"Operation failed ({reply.get('code')})")
    return reply.get("data")


class AsyncVeClient:
    """Explicit requests and callbacks only. No command discovery, state tree or implicit subscriptions."""

    def __init__(self, url="http://localhost:12000", transport=None, timeout=30):
        if "://" not in url:
            url = f"{transport or 'http'}://{url}"
        if transport == "msgpack":
            url = "msgpack://" + url.split("://", 1)[1]
        scheme = urlsplit(url).scheme
        if scheme not in ("http", "https", "ws", "wss", "tcp", "msgpack"):
            raise ValueError(f"Unknown transport: {scheme}")
        if transport and transport != {"https": "http", "wss": "ws"}.get(scheme, scheme):
            raise ValueError(f"Transport {transport} disagrees with {url}")
        self.url = url
        self.timeout = timeout
        self.http_only = scheme in ("http", "https")
        self.connected = False
        self.on_disconnect = None
        self.on_event = None
        self.on_traffic = None
        self._lock = asyncio.Lock()
        self._closed = False
        self._stream = None
        self._reader = None
        self._next_id = 1
        self._pending = {}
        self._callbacks = {}

    async def _open_socket(self, url):
        if urlsplit(url).scheme in ("tcp", "msgpack"):
            return await TcpChannel.open(url)
        import websockets

        return await websockets.connect(url)

    async def connect(self):
        async with self._lock:
            if self.connected:
                return self
            if self._closed:
                raise ConnectionError("Closed")
            if not self.http_only:
                self._stream = await asyncio.wait_for(self._open_socket(self.url), self.timeout)
                self._reader = asyncio.create_task(self._receive(self._stream))
            self.connected = True
            return self

    def _disconnect(self, error):
        self.connected = False
        self._closed = True
        self._callbacks.clear()
        for future, _, _ in self._pending.values():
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
            await self._stream.close()
            self._stream = None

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
                    if self.on_event:
                        self.on_event(path, msg.get("data"))
                    item = self._callbacks.get(path)
                    if item:
                        if item[1]:
                            self._callbacks.pop(path, None)
                        for cb in tuple(item[2]):
                            asyncio.get_running_loop().call_soon(cb, path, msg.get("data"))
                    continue
                request = self._pending.get(msg.get("id"))
                if not request or "code" not in msg:
                    continue
                future, wait, accepted = request
                if future.done():
                    continue
                if msg.get("accepted"):
                    if accepted:
                        accepted()
                    if wait:
                        continue
                future.set_result(msg)
        except (EOFError, StopAsyncIteration):
            pass
        except Exception as exc:
            error = ConnectionError(str(exc))
        finally:
            if not self._closed:
                self._disconnect(error)
                await stream.close()
                self._stream = None

    def _post(self, body):
        req = urllib.request.Request(self.url.rstrip("/") + "/ve", data=body,
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=self.timeout) as response:
            return response.read()

    async def send(self, message, *, wait_async_result=False, on_accepted=None):
        """Send one envelope. Return the reply with code, message and data intact."""
        await self.connect()
        request_id = self._next_id
        self._next_id += 1
        payload = {**message, "id": request_id}
        if self.http_only:
            body = json.dumps(payload, ensure_ascii=False).encode()
            raw = await asyncio.to_thread(self._post, body)
            if self._closed:
                raise ConnectionError("Closed")
            if self.on_traffic:
                self.on_traffic(len(body), len(raw))
            reply = json.loads(raw)
            if reply.get("accepted") and on_accepted:
                on_accepted()
            return reply

        future = asyncio.get_running_loop().create_future()
        self._pending[request_id] = (future, wait_async_result, on_accepted)
        try:
            if isinstance(self._stream, TcpChannel):
                size = await self._stream.send_envelope(payload)
            else:
                text = json.dumps(payload, ensure_ascii=False)
                await self._stream.send(text)
                size = len(text.encode())
            if self.on_traffic:
                self.on_traffic(size, 0)
            return await asyncio.wait_for(future, self.timeout)
        finally:
            self._pending.pop(request_id, None)

    async def op(self, op, **params):
        return _data(await self.send({"op": op, "params": params}))

    async def get(self, path="/", default=None):
        reply = await self.send({"op": "get", "params": {"path": _path(path)}})
        if reply.get("code") == -3:
            return default
        value = (_data(reply) or {}).get("value")
        return default if value is None else value

    async def set(self, path, value):
        await self.op("set", path=_path(path), value=value)
        return True

    async def pull(self, path="/", depth=-1):
        return (await self.op("pull", path=_path(path), depth=depth) or {}).get("tree")

    tree = pull

    async def push(self, path, tree, **options):
        await self.op("push", path=_path(path), tree=tree, **options)
        return True

    async def val(self, path, value=_UNSET):
        return await self.get(path) if value is _UNSET else await self.set(path, value)

    async def meta(self, path="/"):
        return await self.op("meta", path=_path(path))

    async def children(self, path="/", **options):
        return (await self.op("children", path=_path(path), **options) or {}).get("children") or []

    async def list(self, path="/"):
        return await self.children(path)

    async def trigger(self, path):
        await self.op("trigger", path=_path(path))
        return True

    async def erase(self, path):
        return (await self.send({"op": "erase", "params": {"path": _path(path)}})).get("code") == 0

    rm = erase

    async def reorder(self, path, *, order=None, from_index=None, to_index=None):
        if order is not None:
            return await self.op("reorder", path=_path(path), order=list(order))
        if from_index is None or to_index is None:
            raise ValueError("Expected order or from_index and to_index")
        return await self.op("reorder", path=_path(path), **{"from": from_index, "to": to_index})

    async def command(self, name, args=None):
        params = args if args is None or isinstance(args, dict) else {"args": args}
        return _data(await self.send({"cmd": name, "params": params or {}}))

    async def commands(self):
        return (await self.op("commands") or {}).get("commands") or []

    cmds = commands

    async def describe(self, name):
        return await self.op("describe", name=name)

    async def batch(self, items):
        return _data(await self.send({"batch": items})) or []

    async def ping(self):
        try:
            await self.op("meta", path="")
            return True
        except (OSError, asyncio.TimeoutError, RuntimeError):
            return False

    async def subscribe(self, path, callback, depth=-1, once=False, immediate=False):
        if self.http_only:
            raise ValueError("Subscriptions require a streaming transport")
        key = _path(path)
        current = self._callbacks.get(key)
        if current and current[:2] != (depth, once):
            raise ValueError("Subscriptions on a path must share depth and once")
        callbacks = current[2] if current else set()
        callbacks.add(callback)
        self._callbacks[key] = (depth, once, callbacks)
        try:
            if not current:
                initial = await self.op("subscribe", path=key, depth=depth, once=once, immediate=immediate)
            elif immediate:
                initial = await self.pull(key, depth)
            if immediate:
                callback(key, initial)
        except BaseException:
            callbacks.discard(callback)
            if not callbacks:
                self._callbacks.pop(key, None)
            raise

        async def unsubscribe():
            callbacks.discard(callback)
            entry = self._callbacks.get(key)
            if not callbacks and entry and entry[2] is callbacks:
                await self.unsubscribe(key)

        return unsubscribe

    async def unsubscribe(self, path):
        key = _path(path)
        self._callbacks.pop(key, None)
        if self.connected:
            await self.op("unsubscribe", path=key)

    async def __aenter__(self):
        return await self.connect()

    async def __aexit__(self, *exc):
        await self.close()


class VeClient:
    """Blocking client. The worker loop receives notifications between calls."""

    def __init__(self, url="tcp://localhost:12200", transport=None, timeout=30):
        if "://" not in url and transport is None:
            transport = "tcp"
        self._client = AsyncVeClient(url, transport, timeout)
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

    def get(self, path="/", default=None):
        return self._run(self._client.get, path, default)

    def set(self, path, value):
        return self._run(self._client.set, path, value)

    def pull(self, path="/", depth=-1):
        return self._run(self._client.pull, path, depth)

    tree = pull

    def push(self, path, tree, **options):
        return self._run(self._client.push, path, tree, **options)

    def val(self, path, value=_UNSET):
        return self._run(self._client.val, path, value)

    def meta(self, path="/"):
        return self._run(self._client.meta, path)

    def children(self, path="/", **options):
        return self._run(self._client.children, path, **options)

    def list(self, path="/"):
        return self._run(self._client.list, path)

    def trigger(self, path):
        return self._run(self._client.trigger, path)

    def erase(self, path):
        return self._run(self._client.erase, path)

    rm = erase

    def reorder(self, path, **kwargs):
        return self._run(self._client.reorder, path, **kwargs)

    def command(self, name, args=None):
        return self._run(self._client.command, name, args)

    def commands(self):
        return self._run(self._client.commands)

    cmds = commands

    def describe(self, name):
        return self._run(self._client.describe, name)

    def op(self, op, **params):
        return self._run(self._client.op, op, **params)

    def batch(self, items):
        return self._run(self._client.batch, items)

    def ping(self):
        return not self._loop.is_closed() and self._run(self._client.ping)

    def subscribe(self, path, callback, depth=-1, once=False, immediate=False):
        unsub = self._run(self._client.subscribe, path, callback, depth, once, immediate)
        return lambda: self._run(unsub)

    def unsubscribe(self, path):
        self._run(self._client.unsubscribe, path)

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
