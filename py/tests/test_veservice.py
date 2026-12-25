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
    subprocess.run(
        [sys.executable, "-c", "import sys, veservice; assert 've' not in sys.modules"],
        cwd=Path(__file__).resolve().parents[1], check=True,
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
                assert ve.cmd.has("demo.echo")
                result = await ve.cmd.run("demo.echo", {"id": 0, "wait": False})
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
            assert not ve.cmd.has("demo.echo")
            async with veservice.AsyncVeClient(url) as plain:
                assert await plain.pull("demo") == {"counter": 7, "keep": True}
                assert not ve.cmd.has("demo.echo")
            await asyncio.to_thread(blocking, url)
            assert ve.d("demo/counter").get() == 8
        assert not errors

    asyncio.run(run())
