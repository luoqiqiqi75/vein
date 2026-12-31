"""Exercise the public client imports against real local TCP streams."""
import asyncio
import json
import struct
import threading
import subprocess
import sys
from pathlib import Path

import pytest

import ve
import veservice
from ve.bin_format import mp_pack, mp_unpack


def test_standalone_import():
    py_dir = Path(__file__).resolve().parents[1]
    subprocess.run(
        [sys.executable, "-c", "import sys, veservice; assert 've' not in sys.modules"],
        cwd=py_dir, check=True,
    )
    subprocess.run(
        [
            sys.executable,
            "-B",
            "-S",
            "-c",
            "import sys; sys.path.insert(0, '.'); import veservice; "
            "assert 've' not in sys.modules; assert hasattr(veservice, 'AsyncVeClient')",
        ],
        cwd=py_dir, check=True,
    )


@pytest.mark.parametrize("binary", [False, True])
def test_service_uses_ve(binary):
    assert ve.rpc.connect is ve.connect
    assert ve.rpc.NodeClient is ve.NodeClient
    ve.data.reset()
    ve.cmd.clear()
    errors = []

    async def peer(reader, writer):
        async def send(obj):
            if binary:
                payload = bytearray()
                mp_pack(obj, payload)
                flag = 0x80 if "event" in obj else 0x40
                writer.write(struct.pack("<BI", flag, len(payload)) + payload)
            else:
                writer.write((json.dumps(obj) + "\n").encode())
            await writer.drain()

        try:
            while True:
                if binary:
                    header = await reader.readexactly(5)
                    flag, size = struct.unpack("<BI", header)
                    assert flag == 0
                    req, _ = mp_unpack(memoryview(await reader.readexactly(size)), 0)
                else:
                    line = await reader.readline()
                    if not line:
                        break
                    req = json.loads(line)
                op = req.get("op")
                reply = {"id": req["id"], "code": 0}
                if op == "commands":
                    reply["data"] = {"commands": [{"name": "demo.echo", "help": "Echo input"}]}
                elif op == "subscribe":
                    reply["data"] = 7
                elif op == "pull":
                    reply["data"] = {"tree": {"counter": 7, "keep": True}}
                elif op == "push":
                    assert req["params"]["tree"] == {"counter": 8}
                elif op == "set":
                    reply.update(code=-2, message="write refused")
                elif op == "get":
                    return  # Simulate a remote disconnect with a pending request.
                elif req.get("cmd") == "demo.echo":
                    reply["data"] = req["params"]
                elif op != "unsubscribe":
                    raise AssertionError(req)
                await send(reply)
                if op == "subscribe":
                    await send({"event": "data.changed", "path": "demo/counter", "data": 9})
        except asyncio.IncompleteReadError:
            pass
        except Exception as exc:
            errors.append(exc)
        finally:
            writer.close()
            await writer.wait_closed()

    def blocking(url):
        arrived = threading.Event()
        values = []

        def on_value(key, value):
            values.append((key, value))
            arrived.set()

        with veservice.VeClient(url, timeout=2) as client:
            assert client.pull("demo")["counter"] == 7
            assert client.command("demo.echo", {"id": 32, "wait": False}) == {"id": 32, "wait": False}
            stop = client.subscribe("demo/counter", on_value)
            assert arrived.wait(1)
            assert values == [("demo/counter", 9)]
            stop()
            with pytest.raises(ConnectionError):
                client.val("gone")
            assert not client.ping()

    async def run():
        server = await asyncio.start_server(peer, "127.0.0.1", 0)
        async with server:
            scheme = "msgpack" if binary else "tcp"
            url = f"{scheme}://127.0.0.1:{server.sockets[0].getsockname()[1]}"
            client = await ve.rpc.connect(url, reconnect=False, timeout_ms=2000)
            assert isinstance(client.service, veservice.AsyncVeClient)
            try:
                assert not ve.cmd.has("demo.echo")
                assert client.data().find("runtime/commands/demo.echo") is not None
                result = await ve.rpc.run("demo.echo", {"id": 0, "wait": False})
                assert isinstance(result, ve.Result)
                assert result.data == {"id": 0, "wait": False}
                await client.pull("demo")
                counter = ve.d("demo/counter")
                source = ve.Data("incoming")
                source.at("counter").set(8)
                await client.push("demo", source)
                assert ve.d("demo/keep").get() is True
                assert ve.d("demo/counter") is counter and counter.get() == 8
                with pytest.raises(RuntimeError, match="write refused"):
                    await client.set("demo/counter", -1)
                assert counter.get() == 8
            finally:
                await ve.unmount()
            assert client.data().find("runtime/commands") is None
            async with veservice.AsyncVeClient(url) as plain:
                assert await plain.pull("demo") == {"counter": 7, "keep": True}
                assert not ve.cmd.has("demo.echo")
            await asyncio.to_thread(blocking, url)
            assert ve.d("demo/counter").get() == 8
        assert not errors

    asyncio.run(run())


def test_veservice_list_params_ve_error_accepted_timeout_and_http_keepalive():
    import http.server

    seen_payloads = []

    async def mock_http(url, body, timeout):
        req = json.loads(body.decode("utf-8"))
        seen_payloads.append((url, req, timeout))
        cmd_name = req.get("cmd")
        if cmd_name == "leo.move.target":
            return json.dumps({"id": req["id"], "code": 0, "data": {"echo": req["params"]}}).encode()
        if cmd_name == "job.queue":
            return json.dumps({"id": req["id"], "code": 1, "data": {"seq": 42}}).encode()
        if cmd_name == "job.fail":
            return json.dumps(
                {"id": req["id"], "code": -103, "message": "collision", "data": {"joint": 3}}
            ).encode()
        if cmd_name == "job.slow":
            await asyncio.sleep(0.2)
            return json.dumps({"id": req["id"], "code": 0, "data": "done"}).encode()
        return json.dumps({"id": req["id"], "code": 0, "data": {}}).encode()

    async def run_mock():
        async with veservice.AsyncVeClient("http://unit.local:12000", timeout=5, http_transport=mock_http) as client:
            # 1. List params pass through untouched (no {"args": ...} wrapper)
            res = await client.command("leo.move.target", [0.1, 0.2, 0.3])
            assert res == {"echo": [0.1, 0.2, 0.3]}
            assert await client.command("leo.move.target", []) == {"echo": []}
            # 2. code > 0 (ACCEPTED) succeeds cleanly
            assert await client.command("job.queue") == {"seq": 42}
            # 3. code < 0 raises standard RuntimeError carrying .code and .data
            try:
                await client.command("job.fail")
                raise AssertionError("expected RuntimeError")
            except RuntimeError as err:
                assert str(err) == "collision"
                assert err.code == -103
                assert err.data == {"joint": 3}
            # 4. Per-request timeout does not mutate client.timeout
            try:
                await client.command("job.slow", timeout=0.03)
                raise AssertionError("expected timeout")
            except asyncio.TimeoutError:
                pass
            assert client.timeout == 5
            assert await client.command("job.slow", timeout=1.0) == "done"

    asyncio.run(run_mock())

    # 5. Stdlib HTTP keep-alive connection reuse, stale sockets and lost responses
    connections = 0
    requests = 0

    class _KeepAliveHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def setup(self):
            nonlocal connections
            connections += 1
            super().setup()

        def do_POST(self):
            nonlocal requests
            requests += 1
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length)
            req = json.loads(raw)
            if req.get("cmd") == "drop_reply":
                self.close_connection = True
                return
            body = json.dumps({"id": req["id"], "code": 0, "data": {"n": requests}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format, *args):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _KeepAliveHandler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        port = srv.server_address[1]

        async def run_keepalive():
            async with veservice.AsyncVeClient(f"http://127.0.0.1:{port}", timeout=2) as client:
                r1 = await client.command("ping")
                r2 = await client.command("ping")
                assert r1 == {"n": 1}
                assert r2 == {"n": 2}
                assert connections == 1
                # A locally closed socket can be replaced before sending.
                assert len(client._http_pool) == 1
                client._http_pool[0].sock.close()
                r3 = await client.command("ping")
                assert r3 == {"n": 3}
                assert connections == 2
                with pytest.raises(ConnectionError):
                    await client.command("drop_reply")
                assert requests == 4
                assert await client.command("ping") == {"n": 5}

        asyncio.run(run_keepalive())
    finally:
        srv.shutdown()
        srv.server_close()

def test_msgpack_every_truncated_prefix_is_rejected():
    value = {"data": [None, False, "abc", "长" * 20, b"abc", b"x" * 260, -4096, 2**40, 1.25]}
    raw = bytearray()
    mp_pack(value, raw)
    buf = memoryview(raw)
    for end in range(len(buf)):
        with pytest.raises(ValueError):
            mp_unpack(buf[:end], 0)
    assert mp_unpack(buf, 0) == (value, len(buf))
    for bad in (b"\xdd\xff\xff\xff\xff", b"\x91" * 150):
        with pytest.raises(ValueError):
            mp_unpack(memoryview(bad), 0)


@pytest.mark.parametrize("binary", [False, True])
def test_tcp_writes_are_serialized(binary):
    from veservice.tcp import TcpChannel

    class Writer:
        pending = False

        def write(self, frame):
            assert not self.pending
            self.pending = True

        async def drain(self):
            await asyncio.sleep(0)
            self.pending = False

    async def run():
        channel = TcpChannel(None, Writer(), binary)
        sizes = await asyncio.gather(*(channel.send_envelope({"id": i}) for i in range(16)))
        assert all(n > 0 for n in sizes)

    asyncio.run(run())
