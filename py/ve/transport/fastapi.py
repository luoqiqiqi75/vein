"""Swappable FastAPI + Uvicorn transport adapter for VE Python (NodeHttpServer / NodeWsServer).

Short routes (GET only, read-only, never auto-create): /d, /a, /cmd
Long routes  (GET + POST / PUT / DELETE):              /data, /asset, /command
Envelope & health:                                     POST /ve, GET /health
"""

import asyncio
import json
import time
import uuid
from contextlib import asynccontextmanager
from ipaddress import ip_address
from typing import Any, Dict, Optional, Sequence
from urllib.parse import urlsplit

from ..asset import Asset, AssetMountTable, asset as global_asset
from ..command import CommandRegistry, command as global_command, register_builtins
from ..data import COPY_DEFAULT, COPY_STRICT, Data, data as global_data, split_path
from ..schema import schema
from ..sync import SyncHub

_DEFAULT_PAYLOAD = 16 * 1024 * 1024


class _FastApiWsPeer:
    def __init__(self, ws: Any, peer_id: str) -> None:
        self._ws = ws
        self.peer_id = peer_id
        self._send_lock = asyncio.Lock()

    async def send_json(self, payload: Dict[str, Any]) -> None:
        async with self._send_lock:
            await self._ws.send_json(payload)


def _flag(val: Optional[str]) -> bool:
    return val in ("1", "true", "True")


def _http_norm(raw_path: str) -> str:
    return "/".join(split_path(raw_path))


def _origins(node: Data) -> list[str]:
    config = node.find("config/origins")
    value = config.to_native() if config is not None else None
    if isinstance(value, list):
        return [str(o) for o in value if o]
    return [value] if isinstance(value, str) and value else []


def _loopback(host: str) -> bool:
    try:
        return ip_address(host).is_loopback
    except ValueError:
        return host == "localhost" or host.endswith(".localhost")


def _allowed(request: Any, origins: Sequence[str]) -> bool:
    host = request.headers.get("host", "")
    origin = request.headers.get("origin")
    try:
        authority = urlsplit("//" + host)
        local = request.scope.get("server")
        if local and _loopback(local[0]) and not _loopback(authority.hostname or ""):
            if not any(urlsplit(o).hostname == authority.hostname for o in origins):
                return False
        if origin is None:
            return True
        if origin in origins or "*" in origins:
            return True
        source = urlsplit(origin)
        if source.scheme not in ("http", "https") or not source.hostname:
            return False
        if source.username is not None or source.path not in ("", "/") or source.query or source.fragment:
            return False
        port = 443 if source.scheme == "https" else 80
        return source.hostname == authority.hostname and (source.port or port) == (authority.port or port)
    except ValueError:
        return False


def _limit(node: Data, default: int = _DEFAULT_PAYLOAD) -> int:
    size = int(node.get("config/max_payload", default))
    if size < 1:
        raise ValueError("Invalid max_payload")
    return size


def attach_to(
    app: Any,
    hub: Optional[SyncHub] = None,
    *,
    root_getter=None,
    assets: AssetMountTable = global_asset,
    registry: Optional[CommandRegistry] = None,
    ws_path: Optional[str] = None,
    origins: Optional[Sequence[str]] = None,
) -> Any:
    """Attach VE Node WS + unified HTTP (/d, /a, /cmd, /data, /asset, /command, /ve, /health) endpoints."""
    from fastapi import APIRouter, Depends, HTTPException, Request, Response, WebSocket, WebSocketDisconnect
    from fastapi.responses import JSONResponse

    eff_root_getter = (
        (hub.root_getter if hub is not None else global_data.root)
        if root_getter is None
        else root_getter
    )
    if hub is None:
        if registry is None:
            registry = global_command if eff_root_getter is global_data.root else CommandRegistry(eff_root_getter, assets)
            register_builtins(registry)
        hub = SyncHub(eff_root_getter, registry)
    start_mono = time.monotonic()
    root0 = eff_root_getter()
    http_d = root0.at("ve/service/node/server/http")
    ws_d = root0.at("ve/service/node/server/ws")
    if origins is not None:
        origin_list = list(origins)
        http_d.at("config/origins").from_native(origin_list, COPY_STRICT)
        ws_d.at("config/origins").from_native(origin_list, COPY_STRICT)
    http_origins = _origins(http_d)
    ws_origins = _origins(ws_d) if ws_d.find("config/origins") is not None else http_origins
    http_limit = _limit(http_d)
    ws_limit = _limit(ws_d, http_limit)

    async def check_origin(req: Request) -> None:
        if not _allowed(req, http_origins):
            raise HTTPException(status_code=403, detail="origin not allowed")

    async def read_body(req: Request) -> bytes:
        body = bytearray()
        async for chunk in req.stream():
            if len(chunk) > http_limit - len(body):
                raise HTTPException(status_code=413, detail="payload too large")
            body.extend(chunk)
        return bytes(body)

    routes = APIRouter(dependencies=[Depends(check_origin)])
    eff_ws_path = ws_path or ws_d.get("config/path") or "/ws"
    for transport, endpoint in (("http", http_d), ("ws", ws_d)):
        endpoint.at("config").update("transport", transport)
        endpoint.at("config").update("schema", "json")
        if endpoint.find("runtime/listening") is None:
            endpoint.at("runtime").update("listening", False)
    ws_d.at("config").update("path", eff_ws_path)
    if ws_d.find("runtime/connections") is None:
        ws_d.at("runtime").update("connections", 0)

    # 1. Health
    @routes.get("/health")
    async def ve_health() -> Dict[str, Any]:
        return {"status": "ok", "uptime_s": int(time.monotonic() - start_mono), "ve": "py"}

    # 2. WebSocket (NodeWsServer)
    @app.websocket(eff_ws_path)
    async def ve_ws(ws: WebSocket) -> None:
        if not _allowed(ws, ws_origins):
            await ws.close(code=1008)
            return
        await ws.accept()
        peer_id = f"ws-{uuid.uuid4().hex[:8]}"
        peer = _FastApiWsPeer(ws, peer_id)
        await hub.on_connect(peer)
        try:
            while True:
                frame = await ws.receive()
                if frame["type"] == "websocket.disconnect":
                    break
                raw = frame.get("text")
                if raw is None:
                    await ws.close(code=1003)
                    break
                if len(raw) > ws_limit or len(raw.encode("utf-8")) > ws_limit:
                    await ws.close(code=1009)
                    break
                try:
                    msg = json.loads(raw)
                except (ValueError, RecursionError):
                    await peer.send_json({"code": -2, "message": "invalid JSON"})
                    continue
                # Only explicit async envelopes run in the background, via SyncHub.
                reply = await hub.handle_message(peer_id, msg)
                if reply is not None:
                    await peer.send_json(reply)
        except WebSocketDisconnect:
            pass
        finally:
            hub.on_disconnect(peer_id)

    # 3. Data: /d (GET read-only) & /data (GET / PUT / POST / DELETE)
    def _read_data(path: str) -> JSONResponse:
        root = eff_root_getter()
        norm = _http_norm(path)
        node = root if not norm else root.find(norm, key_sep="#")
        if node is None and norm and ":" in norm and "#" not in norm:
            node = root.find(norm, key_sep=":")
        if node is None:
            return JSONResponse({"error": "data not found"}, status_code=404)
        return JSONResponse(node.to_native(auto_ignore=True))

    @routes.get("/d")
    @routes.get("/d/{path:path}")
    async def ve_d_get(path: str = "") -> JSONResponse:
        return _read_data(path)

    @routes.get("/data")
    @routes.get("/data/{path:path}")
    async def ve_data_get(path: str = "") -> JSONResponse:
        return _read_data(path)

    @routes.put("/data")
    @routes.put("/data/{path:path}")
    @routes.post("/data")
    @routes.post("/data/{path:path}")
    async def ve_data_write(req: Request, path: str = "") -> Response:
        try:
            body = json.loads(await read_body(req))
        except (ValueError, RecursionError):
            return JSONResponse({"error": "invalid json"}, status_code=400)
        root = eff_root_getter()
        norm = _http_norm(path)
        try:
            node = root if not norm else root.at(norm, key_sep="#")
        except (ValueError, IndexError):
            return JSONResponse({"error": "invalid path"}, status_code=400)
        node.from_native(body, COPY_STRICT if req.method == "POST" else COPY_DEFAULT)
        return Response(status_code=200)

    @routes.delete("/data")
    @routes.delete("/data/{path:path}")
    async def ve_data_delete(path: str = "") -> Response:
        norm = _http_norm(path)
        if not norm:
            return JSONResponse({"error": "cannot delete root"}, status_code=403)
        target = eff_root_getter().find(norm, key_sep="#")
        if target is None or target.parent() is None or target.parent().take(target) is None:
            return JSONResponse({"error": "data not found"}, status_code=404)
        return Response(status_code=200)

    # 4. Asset: /a (GET read-only, default JSON) & /asset (GET default .bin / PUT / POST / DELETE)
    def _read_asset(path: str, req: Request, default_bin: bool) -> Response:
        norm = _http_norm(path)
        if not norm:
            return JSONResponse(assets.mounts())
        node = assets.find(norm, key_sep="#")
        if node is None and ":" in norm and "#" not in norm:
            node = assets.find(norm, key_sep=":")
        if node is None:
            return JSONResponse({"error": "asset not found"}, status_code=404)
        fmt = req.query_params.get("format", "").lower()
        as_bin = default_bin if not fmt else (fmt == "bin")
        if as_bin:
            gz = _flag(req.query_params.get("compress"))
            return Response(content=node.to_bytes(compress=gz), media_type="application/octet-stream")
        if fmt and fmt != "json" and schema.has(fmt):
            return Response(content=schema.from_asset(fmt, node), media_type="text/plain")
        return JSONResponse(node.to_native(auto_ignore=False))

    @routes.get("/a")
    @routes.get("/a/{path:path}")
    async def ve_a_get(req: Request, path: str = "") -> Response:
        return _read_asset(path, req, default_bin=False)

    @routes.get("/asset")
    @routes.get("/asset/{path:path}")
    async def ve_asset_get(req: Request, path: str = "") -> Response:
        return _read_asset(path, req, default_bin=True)

    @routes.put("/asset/{mount_path:path}")
    @routes.post("/asset/{mount_path:path}")
    async def ve_asset_write(mount_path: str, req: Request) -> Response:
        norm = _http_norm(mount_path)
        raw = await read_body(req)
        if not norm or not raw:
            return JSONResponse({"error": "invalid asset"}, status_code=400)
        fmt = req.query_params.get("format", "").lower()
        is_bin = raw[:4] == b"VEIN" or raw[:2] == b"\x1f\x8b"
        try:
            if fmt and schema.has(fmt):
                shard = schema.to_asset(fmt, raw)
                if shard is None:
                    return JSONResponse({"error": "invalid asset"}, status_code=400)
            else:
                shard = Asset.from_bytes(raw) if is_bin else Asset.from_native(json.loads(raw.decode("utf-8")))
        except Exception:
            return JSONResponse({"error": "invalid asset"}, status_code=400)
        assets.mount(norm, shard)
        return Response(status_code=200)

    @routes.delete("/asset/{mount_path:path}")
    async def ve_asset_delete(mount_path: str) -> Response:
        norm = _http_norm(mount_path)
        if not norm or not assets.unmount(norm):
            return JSONResponse({"error": "asset not found"}, status_code=404)
        return Response(status_code=200)

    # 5. Command: /cmd (GET read-only) & /command (GET + POST)
    async def _read_cmd(name: str) -> JSONResponse:
        clean = name.strip("/")
        msg = {"op": "describe", "params": {"name": clean}} if clean else {"op": "commands"}
        reply = await hub.handle_message(None, msg) or {"code": 0}
        status = 404 if (clean and reply.get("code") == -3) else 200
        return JSONResponse(reply, status_code=status)

    @routes.get("/cmd")
    @routes.get("/cmd/{name:path}")
    async def ve_cmd_get(name: str = "") -> JSONResponse:
        return await _read_cmd(name)

    @routes.get("/command")
    @routes.get("/command/{name:path}")
    async def ve_command_get(name: str = "") -> JSONResponse:
        return await _read_cmd(name)

    @routes.post("/command/{name:path}")
    async def ve_command_post(name: str, req: Request) -> JSONResponse:
        raw_body = await read_body(req)
        try:
            params = json.loads(raw_body) if raw_body else {}
        except Exception:
            return JSONResponse({"code": -2, "message": "bad request"}, status_code=200)
        is_async = _flag(req.query_params.get("async"))
        reply = await hub.handle_message(None, {"cmd": name.strip("/"), "params": params, "async": is_async})
        out = reply or {"code": 0}
        return JSONResponse(out, status_code=202 if out.get("accepted") else 200)

    # 6. Envelope: POST /ve
    @routes.post("/ve")
    async def ve_envelope(req: Request) -> JSONResponse:
        try:
            body = json.loads(await read_body(req))
        except (ValueError, RecursionError):
            return JSONResponse({"code": -2, "message": "invalid JSON"}, status_code=200)
        out = (await hub.handle_message(None, body)) or {"code": 0}
        return JSONResponse(out, status_code=202 if out.get("accepted") else 200)

    app.include_router(routes)
    original_lifespan = app.router.lifespan_context

    @asynccontextmanager
    async def lifespan(application):
        try:
            async with original_lifespan(application) as state:
                for node in (http_d, ws_d):
                    node.update("runtime/listening", True)
                yield state
        finally:
            for node in (http_d, ws_d):
                node.update("runtime/listening", False)

    app.router.lifespan_context = lifespan
    return app


def create_app(
    hub: Optional[SyncHub] = None,
    *,
    origins: Optional[Sequence[str]] = None,
    lifespan: Any = None,
    root_getter=None,
    assets: AssetMountTable = global_asset,
    registry: Optional[CommandRegistry] = None,
) -> Any:
    """Create a standalone FastAPI app serving VE Node WS + HTTP endpoints."""
    from fastapi import FastAPI
    from fastapi.middleware.cors import CORSMiddleware

    eff_root_getter = (
        (hub.root_getter if hub is not None else global_data.root)
        if root_getter is None
        else root_getter
    )
    http_d = eff_root_getter().at("ve/service/node/server/http")
    eff_origins = list(origins) if origins is not None else _origins(http_d)
    if origins is not None or eff_origins:
        http_d.at("config/origins").from_native(eff_origins, COPY_STRICT)

    app = FastAPI(title="VE Python Node Service", lifespan=lifespan)
    if eff_origins:
        app.add_middleware(
            CORSMiddleware,
            allow_origins=eff_origins,
            allow_credentials=("*" not in eff_origins),
            allow_methods=["*"],
            allow_headers=["*"],
        )
    return attach_to(app, hub, root_getter=eff_root_getter, assets=assets, registry=registry)


async def serve(
    host: Optional[str] = None,
    port: Optional[int] = None,
    hub: Optional[SyncHub] = None,
    log_level: str = "warning",
    *,
    origins: Optional[Sequence[str]] = None,
    root_getter=None,
    assets: AssetMountTable = global_asset,
    registry: Optional[CommandRegistry] = None,
) -> None:
    """Start standalone VE Node server (FastAPI + Uvicorn)."""
    import uvicorn

    eff_root_getter = (
        (hub.root_getter if hub is not None else global_data.root)
        if root_getter is None
        else root_getter
    )
    root = eff_root_getter()
    http_d = root.at("ve/service/node/server/http")
    ws_d = root.at("ve/service/node/server/ws")
    eff_host = str(host or http_d.get("config/host", default="127.0.0.1") or "127.0.0.1")
    eff_port = int(http_d.get("config/port", default=12000) if port is None else port)
    raw_ping = ws_d.get("config/ping_interval_ms", default=0)
    ping_ms = 0 if raw_ping is None else int(raw_ping)
    http_d.at("config").update("host", eff_host)
    http_d.at("config").update("port", eff_port)
    ws_d.at("config").update("port", eff_port)
    ws_d.at("config").update("ping_interval_ms", ping_ms)

    app = create_app(
        hub,
        origins=origins,
        root_getter=eff_root_getter,
        assets=assets,
        registry=registry,
    )
    ws_ping = (ping_ms / 1000.0) if ping_ms > 0 else None
    config = uvicorn.Config(
        app,
        host=eff_host,
        port=eff_port,
        log_level=log_level,
        ws_max_size=_limit(ws_d, _limit(http_d)),
        ws_ping_interval=ws_ping,
        ws_ping_timeout=ws_ping,
    )
    server = uvicorn.Server(config)
    try:
        with config.bind_socket() as sock:
            actual_port = sock.getsockname()[1]
            for node in (http_d, ws_d):
                node.update("runtime/host", eff_host)
                node.update("runtime/port", actual_port)
                node.update("runtime/listening", True)
            await server.serve(sockets=[sock])
    finally:
        for node in (http_d, ws_d):
            node.update("runtime/listening", False)
