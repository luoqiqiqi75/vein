"""Unit & integration tests for VE Python SyncHub, FastAPI adapter, Asset binary, and bubbling."""

from __future__ import annotations

from pathlib import Path
import sys

import pytest

PY_ROOT = Path(__file__).resolve().parents[1]
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

from ve import Asset, COPY_STRICT, Data, asset, cmd, create_app, d, data, schema  # noqa: E402
from ve.sync import SyncHub  # noqa: E402


def test_unified_bin_schema_and_asset_with_gzip_and_checksum() -> None:
    src = Data("unified", "root-val")
    for i in range(20):
        n = src.append(f"node_{i}")
        n.at("score").set(i * 3.5)
        n.at("title").set(f"item_{i}")
    src.append("dup").set(100)
    src.append("dup").set(200)
    src.append("_hidden").set(999)
    src.at("meta/list").set([1, "two", True, {"k": 2.5}])
    src.at("meta/bytes").set(b"\x00\x01\xfe\xff")

    # 1. Uncompressed schema("bin") -> magic "VEIN" -> directly readable by Asset.from_bytes!
    raw = schema.from_data("bin", src, auto_ignore=True, compress=False, checksum=True)
    assert raw[:4] == b"VEIN"
    a_raw = Asset.from_bytes(raw)
    assert a_raw.get() == "root-val"
    assert a_raw.find("_hidden") is None
    assert a_raw.at("node_19/score").get() == 19 * 3.5
    assert a_raw.at("dup#1").get() == 200
    assert a_raw.at("meta/list").get() == [1, "two", True, {"k": 2.5}]
    assert a_raw.at("meta/bytes").get() == b"\x00\x01\xfe\xff"

    # 2. Compressed schema("bin", compress=True) -> GZIP magic (1F 8B) -> auto-detected by both Asset and schema!
    gz = schema.from_data("bin", src, auto_ignore=True, compress=True, checksum=True)
    assert gz[:2] == b"\x1f\x8b"
    assert len(gz) < len(raw)

    a_gz = Asset.from_bytes(gz)
    assert a_gz.at("node_15/title").get() == "item_15"

    dst = Data("dst")
    assert schema.to_data("bin", dst, gz, COPY_STRICT) is True
    assert dst.get() == "root-val"
    assert dst.at("dup#1").get() == 200

    # 3. Asset.to_bytes(compress=True) -> schema.to_data("bin")
    a_repacked_gz = a_raw.to_bytes(compress=True, checksum=True)
    assert a_repacked_gz[:2] == b"\x1f\x8b"
    dst2 = Data("dst2")
    assert schema.to_data("bin", dst2, a_repacked_gz, COPY_STRICT) is True
    assert dst2.at("meta/list").get() == [1, "two", True, {"k": 2.5}]

    # 4. Corrupted checksum is rejected cleanly without mutating target Data
    corrupted = bytearray(raw)
    corrupted[-1] ^= 0xFF
    dst.at("marker").set(777)
    assert schema.to_data("bin", dst, bytes(corrupted)) is False
    assert dst.at("marker").get() == 777
    with pytest.raises(ValueError):
        Asset.from_bytes(bytes(corrupted))


def test_fastapi_http_and_ws_adapter() -> None:
    from fastapi.testclient import TestClient
    from ve.transport import fastapi

    assert fastapi.create_app is create_app

    data.reset()
    asset.unmount_all()
    cmd.clear()

    d("robot/mode").set("idle")
    d("robot/joints").from_native([{"pos": 0.1}, {"pos": 0.2}])

    @cmd.reg("robot.set_mode", desc="Switch robot mode")
    def set_mode(mode: str) -> dict:
        d("robot/mode").set(mode)
        return {"mode": mode}

    shard = Asset.from_native({"name": "arm6", "dof": 6})
    asset.mount("hw/arm", shard)

    hub = SyncHub()
    app = create_app(hub)
    client = TestClient(app)

    # /health minimal fields (status + uptime_s) + extra tolerant fields
    health = client.get("/health").json()
    assert health["status"] == "ok"
    assert isinstance(health["uptime_s"], int) and health["uptime_s"] >= 0

    # /d (GET read-only, never creates) & /data (GET / PUT / POST / DELETE, supports `:` HTTP_KEY_SEP)
    assert client.get("/d/robot/mode").json() == "idle"
    assert client.get("/d/robot/nonexistent").status_code == 404
    assert d("robot/nonexistent", False) is None
    assert client.post("/d/robot/mode", json="bad").status_code == 405

    assert client.put("/data/robot/speed", json=1.5).status_code == 200
    assert d("robot/speed").get() == 1.5
    assert client.get("/data/robot/speed").json() == 1.5

    d("robot/items").append("tag").set("first")
    d("robot/items").append("tag").set("second")
    assert client.get("/d/robot/items/tag:0").json() == "first"
    assert client.get("/d/robot/items/tag:1").json() == "second"
    assert client.get("/d/robot/items/tag%231").json() == "second"
    assert client.put("/data/robot/items/tag%231", json="second-updated").status_code == 200
    assert d("robot/items/tag#1").get() == "second-updated"
    assert client.put("/data/robot/host/127.0.0.1:12000", json=77).status_code == 200
    assert d("robot/host/127.0.0.1:12000").get() == 77
    assert client.get("/d/robot/host/127.0.0.1:12000").json() == 77

    assert client.post("/data/robot/tmp", json={"a": 1, "b": 2}).status_code == 200
    assert client.post("/data/robot/tmp", json={"a": 9}).status_code == 200
    assert d("robot/tmp/b", False) is None
    assert client.delete("/data/robot/tmp").status_code == 200
    assert client.get("/d/robot/tmp").status_code == 404

    # /cmd (GET read-only list & describe) & /command (GET + POST sync & ?async=1)
    assert any(c["name"] == "robot.set_mode" for c in client.get("/cmd").json()["data"]["commands"])
    assert client.get("/cmd/robot.set_mode").json()["data"]["name"] == "robot.set_mode"
    assert client.get("/cmd/nonexistent").status_code == 404
    assert client.post("/cmd/robot.set_mode", json={"mode": "auto"}).status_code == 405

    assert client.get("/command/robot.set_mode").json()["data"]["name"] == "robot.set_mode"
    assert client.post("/command/robot.set_mode", json=["idle"]).json()["data"] == {"mode": "idle"}
    res = client.post("/command/robot.set_mode", json={"mode": "auto"}).json()
    assert res["code"] == 0
    assert res["data"] == {"mode": "auto"}
    assert d("robot/mode").get() == "auto"

    async_http = client.post("/command/robot.set_mode?async=1", json={"mode": "manual"})
    assert async_http.status_code == 202
    assert async_http.json() == {"code": 0, "accepted": True}

    # /ve envelope: get, commands, children (item#0 + meta type), export (xml/md), flat batch, extra fields tolerated
    env = client.post(
        "/ve",
        json={"op": "get", "id": 1, "params": {"path": "robot/speed"}, "extra_unused": 123},
    ).json()
    assert env == {"id": 1, "code": 0, "data": {"value": 1.5}}

    cmds = client.post("/ve", json={"op": "commands", "id": 2}).json()
    assert any(c["name"] == "robot.set_mode" for c in cmds["data"]["commands"])

    ch_rep = client.post(
        "/ve",
        json={"op": "children", "id": 3, "params": {"path": "robot/items", "value": True, "meta": True}},
    ).json()
    assert ch_rep["data"]["children"] == [
        {"key": "tag#0", "value": "first", "type": "String", "count": 0},
        {"key": "tag#1", "value": "second-updated", "type": "String", "count": 0},
    ]

    xml_rep = client.post(
        "/ve",
        json={"op": "pull", "id": 4, "params": {"path": "robot/items", "format": "xml"}},
    ).json()
    assert xml_rep["code"] == 0
    assert xml_rep["data"]["format"] == "xml"
    assert "<tag>first</tag>" in xml_rep["data"]["text"]

    bin_err = client.post(
        "/ve",
        json={"op": "pull", "id": 5, "params": {"path": "robot", "format": "bin"}},
    ).json()
    assert bin_err["code"] < 0

    batch_rep = client.post(
        "/ve",
        json={
            "id": 6,
            "batch": [
                {"op": "get", "params": {"path": "robot/speed"}},
                {"op": "meta", "params": {"path": "robot/items"}},
            ],
        },
    ).json()
    assert batch_rep == {
        "id": 6,
        "code": 0,
        "data": [{"value": 1.5}, {"type": "Null", "count": 2}],
    }

    # /a (GET read-only JSON / ?format=bin) & /asset (GET default .bin / PUT / POST / DELETE)
    assert client.get("/a").json() == ["hw/arm"]
    assert client.get("/a/hw/arm").json() == {"name": "arm6", "dof": 6}
    assert client.get("/a/hw/arm/dof").json() == 6
    assert client.get("/a/hw/arm?format=bin").content[:4] == b"VEIN"
    assert client.post("/a/hw/arm", json={"x": 1}).status_code == 405

    raw = client.get("/asset/hw/arm").content
    assert raw[:4] == b"VEIN"
    reloaded = Asset.from_bytes(raw)
    assert reloaded.get("name") == "arm6"
    assert reloaded.get("dof") == 6
    assert client.get("/asset/hw/arm?format=json").json() == {"name": "arm6", "dof": 6}

    raw_gz = client.get("/asset/hw/arm?compress=true").content
    assert raw_gz[:2] == b"\x1f\x8b"
    reloaded_gz = Asset.from_bytes(raw_gz)
    assert reloaded_gz.get("name") == "arm6"
    assert reloaded_gz.get("dof") == 6

    # Upload new shard via PUT /asset/<mount> (both JSON and .bin) & DELETE /asset/<mount>
    assert client.put("/asset/hw/gripper", content=raw_gz).status_code == 200
    assert client.get("/a/hw/gripper/name").json() == "arm6"
    assert client.delete("/asset/hw/gripper").status_code == 200
    assert client.get("/a/hw/gripper").status_code == 404

    # WebSocket Envelope v2.2: exact-path subscribe (Option A) + data.changed + async two-stage reply
    with client.websocket_connect("/ws") as ws:
        ws.send_json({"op": "subscribe", "id": 10, "params": {"path": "robot/joints/#0/pos", "immediate": True}})
        sub_reply = ws.receive_json()
        assert sub_reply == {"id": 10, "code": 0, "data": 0.1}

        # Sibling mutation does NOT trigger robot/joints/#0/pos subscription (Option A exact-path!)
        d("robot/joints/#1/pos").set(1.23)
        d("robot/joints/#0/pos").set(0.99)

        push = ws.receive_json()
        assert push == {"event": "data.changed", "path": "robot/joints/#0/pos", "data": 0.99}

        # Async command over WS: immediate accepted frame followed by completion frame with same id
        ws.send_json({"cmd": "robot.set_mode", "id": 11, "async": True, "params": {"mode": "turbo"}})
        f1 = ws.receive_json()
        f2 = ws.receive_json()
        assert f1 == {"id": 11, "code": 0, "accepted": True}
        assert f2 == {"id": 11, "code": 0, "data": {"mode": "turbo"}}

        # Invalid JSON returns code -2 without disconnecting the WebSocket
        ws.send_text("{broken json")
        bad_rep = ws.receive_json()
        assert bad_rep == {"code": -2, "message": "invalid JSON"}
        ws.send_json({"op": "get", "id": 12, "params": {"path": "robot/mode"}})
        assert ws.receive_json() == {"id": 12, "code": 0, "data": {"value": "turbo"}}


def test_ve_system_tree_alignment_encapsulation_and_awaitable_once() -> None:
    import asyncio
    from ve import DATA_ADDED, Asset, VeError, a, asset, cmd, d, data, register_builtins, version

    data.reset()
    cmd.clear()
    asset.unmount_all()

    # 1. C++-aligned ve/factory/cmd & ve/factory/version live on d("ve/...") (no _ve!)
    def ping(x: int = 1) -> int:
        return x

    cmd.reg("demo.ping", ping, desc="Ping command", usage="demo.ping [x]")
    assert d().ls() == ["ve"]
    assert d("_ve", False) is None
    assert d("ve/factory/cmd/demo/ping").get() is ping
    assert d("ve/factory/cmd/demo/ping/_instruction/description").get() == "Ping command"
    assert d("ve/factory/cmd/demo/ping/_instruction/input_schema", False) is None
    assert (
        cmd.describe("demo.ping")["input_schema"]["properties"]["x"]["type"]
        == "integer"
    )

    # Live two-way truth: editing the Data node directly updates cmd.describe()!
    d("ve/factory/cmd/demo/ping/_instruction/description").set("Updated in Python Data tree")
    assert cmd.describe("demo.ping")["description"] == "Updated in Python Data tree"

    version.reg("ve.core", 30000)
    assert d("ve/factory/version/ve/core").get() == 30000
    assert version.number("ve.core") == 30000
    assert version.check("ve.core", 30000) is True
    d("ve/factory/version/ve/core").set(1.5)
    assert version.number("ve/core") == 0
    version.reg("//ve//core/", 42)
    assert version.number("ve.core") == 42

    cmd.unreg("demo.ping")
    assert d("ve/factory/cmd/demo", False) is None

    # 2. Concise API surface (no mechanical at_key/at_path/find_key/reserve bloat) + root/parent(level)/cd
    not_found = VeError("not found", -3)
    assert isinstance(not_found, RuntimeError)
    assert not_found.code == -3
    assert str(not_found) == "not found"
    bad_err = VeError("bad", -5, {"k": 1})
    assert bad_err.code == -5 and bad_err.data == {"k": 1}
    nav_shard = Asset.from_native({"a": 10, "b": {"sub": 25}, "c": 30}, "nav")
    assert nav_shard.first().name() == "a"
    assert nav_shard.last().name() == "c"
    assert nav_shard.first().next().name() == "b"
    assert nav_shard.last().prev().name() == "b"
    sub_asset = nav_shard.find("b/sub")
    assert sub_asset is not None
    assert sub_asset.root() is nav_shard
    assert sub_asset.parent(0) is sub_asset
    assert sub_asset.parent(1).name() == "b"
    assert sub_asset.parent() is sub_asset.parent(1)
    assert sub_asset.parent(2) is nav_shard
    assert sub_asset.parent(3) is None
    assert sub_asset.parent(-1) is None
    assert sub_asset.cd("..").name() == "b"
    assert sub_asset.cd("../..").cd("c").get() == 30
    assert sub_asset.cd("/a").get() == 10
    assert nav_shard.is_ancestor_of(sub_asset) is True
    assert not hasattr(nav_shard, "at_path")
    assert not hasattr(nav_shard, "at_key")
    assert not hasattr(nav_shard, "find_key")

    # 3. Internal wire / remote sync / C++-only shims are not exposed on public surfaces
    node = d("sensor/temp")
    assert node.root() is d()
    assert node.parent(0) is node
    assert node.parent(1) is d("sensor")
    assert node.parent(2) is d()
    assert node.cd("..") is d("sensor")
    assert node.cd("/sensor/temp") is node
    # `find` / `at` treat `..` as a literal child name
    dot_dot = d("sensor").at("..")
    assert dot_dot.name() == ".."
    assert d("sensor").find("..") is dot_dot
    d("sensor").rm(dot_dot)

    assert not hasattr(node, "at_path")
    assert not hasattr(node, "at_key")
    assert not hasattr(node, "find_key")
    assert hasattr(node, "reserve")
    assert not hasattr(node, "to_wire_tree")
    assert not hasattr(Data, "from_wire_tree")
    assert not hasattr(node, "then")
    assert not hasattr(cmd, "reg_remote")
    assert not hasattr(cmd, "unreg_remote")
    assert not hasattr(cmd, "clear_remote_origin")
    assert not hasattr(cmd, "list")
    assert not hasattr(asset, "get_shard")

    # 3b. Batch insert, append(name, overlap), XML & Markdown schemas, search & cmd.batch
    list_root = Data("list_root")
    added_events = []
    list_root.on_added(lambda ev: added_events.append((ev.key, ev.overlap)))
    first_dup = list_root.append("item", 2)  # 1 + 2 = 3 items
    assert list_root.count("item") == 3
    assert list_root.child("item", 0) is first_dup
    assert list_root.key_of(first_dup) == "item#0"
    assert added_events == [("item#0", 2)]
    list_root.append(2)  # 1 + 2 = 3 anon items
    assert list_root.ls() == ["item#0", "item#1", "item#2", "#3", "#4", "#5"]
    assert list_root.count("") == 3
    assert list_root.count() == 6
    assert list_root.insert(Data("oob"), 99) is False
    assert list_root.insert(Data("oob"), -99) is False

    assert schema.formats() == ["bin", "json", "md", "xml"]
    xml_in = '<robot id="arm6"><joint name="j1">1.5</joint><joint name="j2">-0.5</joint></robot>'
    xml_node = Data("robot")
    assert schema.to_data("xml", xml_node, xml_in) is True
    assert xml_node.get("@id") == "arm6"
    assert xml_node.find("joint").get("@name") == "j1"
    assert xml_node.find("joint").get() == "1.5"
    assert xml_node.find("joint#1").get("@name") == "j2"
    xml_out = schema.from_data("xml", xml_node)
    xml_round = Data("robot")
    assert schema.to_data("xml", xml_round, xml_out) is True
    assert xml_round.find("joint#1").get() == "-0.5"

    html_node = Data("page")
    assert schema.to_data("xml", html_node, '<div><img src="a.png"><p>Hello</div>') is True
    assert html_node.find("img").get("@src") == "a.png"
    assert html_node.find("p").get() == "Hello"

    md_text = "\n".join(
        [
            "Preamble intro.",
            "",
            "# **Core** Engine",
            "Main body",
            "```",
            "# Not a heading",
            "```",
            "### Deep Jump",
            "Jumped body",
        ]
    )
    md_node = Data("doc")
    assert schema.to_data("md", md_node, md_text) is True
    assert md_node.get() == "Preamble intro."
    core_sec = md_node.child("Core Engine")
    assert core_sec is not None
    assert core_sec.get("_title") == "**Core** Engine"
    assert "# Not a heading" in core_sec.get()
    deep_sec = core_sec.child("Deep Jump")
    assert deep_sec is not None
    assert deep_sec.get("_level") == 3
    md_exported = schema.from_data("md", md_node)
    assert "# **Core** Engine" in md_exported
    assert "### Deep Jump" in md_exported

    d("cfg/http_port").set(8080)
    d("cfg/ws_port").set(12100)
    assert d().search("*_port", mode="glob") == ["cfg/http_port", "cfg/ws_port"]
    assert d().search("8080", target="value") == ["cfg/http_port"]
    assert nav_shard.search("sub", mode="exact") == ["b/sub"]

    register_builtins(cmd)
    cmd.reg("math.inc", lambda v=0: v + 1)
    batch_res = asyncio.run(
        cmd.batch(
            [
                ("math.inc", {"v": 10}),
                {"cmd": "search", "params": {"pattern": "*_port", "mode": "glob"}},
            ]
        )
    )
    assert batch_res[0] == 11
    assert batch_res[1] == {"matches": ["cfg/http_port", "cfg/ws_port"], "count": 2}
    cmd.unreg("math.inc")

    # 4. Pure longest-prefix mount table (no virtual dirs) & awaitable once()
    asset.mount("knowledge/law", Asset.from_native({"宪法": "1982"}, "法律"))
    asset.mount("knowledge/taxonomy", Asset.from_native({"动物界": 1}, "分类"))
    assert asset.mounts() == ["knowledge/law", "knowledge/taxonomy"]
    assert a() is None
    assert a("knowledge") is None
    assert a("knowledge/law/宪法").get() == "1982"
    assert a("knowledge/taxonomy/动物界").get() == 1
    assert a("knoledge") is None

    async def _exercise_once() -> None:
        fut_chg = node.once()
        asyncio.get_running_loop().call_soon(lambda: node.set(36.8))
        ev = await fut_chg
        assert ev.value == 36.8

        items = d("items")
        fut_add = items.once(DATA_ADDED)
        asyncio.get_running_loop().call_soon(lambda: items.append("item1").set(7))
        add_ev = await fut_add
        assert add_ev.key == "item1"

        from ve import DATA_REORDERED

        items.append("item2").set(8)
        fut_reord = items.once(DATA_REORDERED)
        asyncio.get_running_loop().call_soon(lambda: items.reorder(0, 1))
        reord_ev = await fut_reord
        assert reord_ev.signal == DATA_REORDERED
        assert reord_ev.op == "reorder"
        assert items.ls() == ["item2", "item1"]

    asyncio.run(_exercise_once())
    asset.unmount_all()


def test_sync_hub_reorder_op() -> None:
    import asyncio
    from ve import DATA_ADDED, DATA_REMOVED, DATA_REORDERED, Data
    from ve.sync import SyncHub

    root = Data("")
    lst = root.at("list")
    lst.append("a").set(1)
    lst.append("a").set(2)
    lst.append("b").set(3)
    lst.append("c").set(4)

    counts = {"add": 0, "rem": 0, "reord": 0}
    lst.on_added(lambda _: counts.__setitem__("add", counts["add"] + 1))
    lst.on_removed(lambda _: counts.__setitem__("rem", counts["rem"] + 1))
    lst.on_reordered(lambda _: counts.__setitem__("reord", counts["reord"] + 1))

    hub = SyncHub(root_getter=lambda: root)

    async def _run() -> None:
        r1 = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "order": ["a#1", "a#0", "b", "c"]}})
        assert r1 == {"code": 0, "data": {"path": "list", "changed": True}}
        assert lst.get("a#0") == 2 and lst.get("a#1") == 1
        assert counts == {"add": 0, "rem": 0, "reord": 1}

        r2 = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 0, "to": -1}})
        assert r2 == {"code": 0, "data": {"path": "list", "changed": True}}
        assert lst.ls() == ["a#0", "b", "c", "a#1"]
        assert lst.get("a#1") == 2
        assert counts == {"add": 0, "rem": 0, "reord": 2}

        r_noop = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 1, "to": 1}})
        assert r_noop == {"code": 0, "data": {"path": "list", "changed": False}}
        assert counts["reord"] == 2

        r_oob = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 0, "to": 99}})
        assert r_oob["code"] == -2

        r_missing = await hub.handle_message(None, {"op": "reorder", "params": {"path": "nope", "from": 0, "to": 1}})
        assert r_missing["code"] == -3

    asyncio.run(_run())


def test_python_node_client_typed_returns_and_get_default(monkeypatch) -> None:
    from veservice import AsyncVeClient
    import asyncio
    import json
    from ve import Asset, CommandRegistry, Data, NodeClient
    from ve.sync import SyncHub

    # 1. Positional default on Data.get / Asset.get (preserving falsy values)
    local_root = Data("")
    local_root.at("cfg/zero").set(0)
    local_root.at("cfg/flag").set(False)
    local_root.at("cfg/empty").set("")
    assert local_root.get("cfg/zero", 99) == 0
    assert local_root.get("cfg/flag", True) is False
    assert local_root.get("cfg/empty", "fallback") == ""
    assert local_root.get("cfg/missing", 42) == 42
    assert local_root.at("cfg/unset").get("", "unset") == "unset"

    shard = Asset.from_native({"a": 0, "b": False}, "s")
    assert shard.get("a", 99) == 0
    assert shard.get("b", True) is False
    assert shard.get("missing", "def") == "def"

    # 2. NodeClient typed return values + export_tree/import_tree + connected/on_state_change
    server_root = Data("")
    server_root.at("robot/mode").set("idle")
    server_root.at("robot/items").append("a").set(1)
    server_root.at("robot/items").append("b").set(2)
    server_cmd = CommandRegistry(root_getter=lambda: server_root)
    hub = SyncHub(root_getter=lambda: server_root, registry=server_cmd)

    class _FakeWs:
        def __init__(self) -> None:
            self._q: asyncio.Queue[str] = asyncio.Queue()
            self._closed = False

        async def send(self, text: str) -> None:
            msg = json.loads(text)
            reply = await hub.handle_message(None, msg)
            if reply is not None:
                await self._q.put(json.dumps(reply))

        async def close(self) -> None:
            self._closed = True
            await self._q.put("")

        def __aiter__(self):
            return self

        async def __anext__(self) -> str:
            item = await self._q.get()
            if self._closed or item == "":
                raise StopAsyncIteration
            return item

    client_root = Data("")

    async def _run() -> None:
        client = NodeClient(
            "ws://fake/ws",
            reconnect=False,
            root_getter=lambda: client_root,
        )
        states = []
        phases = []
        unsub = client.data().at("runtime/connected").on_changed(lambda ev: states.append(ev.value))
        unsub_phase = client.data().at("runtime/state").on_changed(lambda ev: phases.append(ev.value))

        opened = []

        async def _fake_open(self, _url: str):
            opened.append(_url)
            return _FakeWs()

        monkeypatch.setattr(AsyncVeClient, "_open_socket", _fake_open)
        assert client.connected is False
        await client.connect()
        assert client.connected is True
        assert states == [True]
        assert phases == ["connecting", "connected"]

        tree = await client.pull("robot")
        assert tree["mode"] == "idle"

        assert await client.set("robot/mode", "auto") is None
        assert await client.get("robot/mode") == "auto"
        assert await client.get("robot/missing", "fallback") == "fallback"
        for read in (client.get, client.pull, client.children):
            with pytest.raises(RuntimeError) as failure:
                await read("robot/missing")
            assert failure.value.code == -3

        meta = await client.meta("robot/items")
        assert meta == {"type": "Null", "count": 2}
        assert await client.meta("robot/does_not_exist") is None

        assert await client.reorder("robot/items", from_index=0, to_index=1) is True
        assert await client.reorder("robot/items", from_index=0, to_index=0) is False
        assert server_root.at("robot/items").ls() == ["b", "a"]

        assert await client.push("robot/extra", {"x": 7}) is None
        assert server_root.get("robot/extra/x") == 7
        await client.set("robot/extra", {"added": [], "value": 42})
        await client.set("robot/extra", {"value": None})
        expected = {"x": 7, "added": [], "value": None}
        assert server_root.at("robot/extra").to_native() == expected
        assert client_root.at("robot/extra").to_native() == expected
        await client.push("robot/extra", {"added": {}, "value": ""}, remove=True)
        expected = {"added": {}, "value": ""}
        assert server_root.at("robot/extra").to_native() == expected
        assert client_root.at("robot/extra").to_native() == expected
        for value in ([1, 2], [], None, "", False, 0):
            await client.set("sample", value)
            assert await client.get("sample") == value
            assert client_root.get("sample") == value
        await client.push("", 0, replace=False)
        assert server_root.get() == 0 and client_root.get() == 0
        assert client.data().get("runtime/connected")

        assert await client.trigger("robot/mode") is True
        assert await client.erase("robot/extra") is True
        assert await client.erase("robot/extra") is False

        await client.close()
        assert client.connected is False
        assert states == [True, False]
        assert phases == ["connecting", "connected", "disconnected"]
        unsub()
        unsub_phase()

        from ve import VeError
        server_cmd.reg("sum", lambda x, y: x + y)

        def busy():
            raise VeError("busy", -9, {"retry": 2})

        server_cmd.reg("busy", busy)
        await client.connect()
        assert client.data().find("runtime/commands/sum") is not None
        assert client_root.find("ve/factory") is None
        assert await client.call("sum", [2, 3]) == 5
        with pytest.raises(VeError, match="busy") as single_failed:
            await client.call("busy")
        assert single_failed.value.code == -9 and single_failed.value.data == {"retry": 2}
        assert await client.batch([]) == []
        with pytest.raises(VeError, match="busy") as failed:
            await client.batch([{"cmd": "sum", "params": [2, 3]}, {"cmd": "busy"}])
        assert failed.value.code == -9 and failed.value.data == {"retry": 2}
        cfg = client.data().at("config")
        cfg.update("url", "ws://intermediate/ws")
        cfg.update("url", "wss://second/ws")
        assert client.http_url == "https://second"
        for _ in range(100):
            await asyncio.sleep(0.001)
            if opened[-1] == "wss://second/ws" and client.connected:
                break
        assert opened[-1] == "wss://second/ws"
        assert "ws://intermediate/ws" not in opened
        assert client.connected and client.data().get("runtime/connected")

        requests = []
        def capture(method, path, *_args):
            requests.append((method, path))
            return b"10"

        monkeypatch.setattr(client, "_http_request_sync", capture)
        assert await client.fetch_data("items/#1/v") == 10
        await client.unmount_remote_asset("catalog/q?#2")
        assert requests == [("GET", "/d/items/%231/v"), ("DELETE", "/asset/catalog/q%3F%232")]
        # Even an override matching the current default must stay fixed.
        cfg.update("http_url", "https://second")
        cfg.update("url", "ws://third/ws")
        assert client.http_url == "https://second"
        cfg.update("http_url", "")
        assert client.http_url == "http://third"
        # Closing before the queued URL switch runs must not resurrect it.
        await client.close()
        await asyncio.sleep(0.01)
        assert opened[-1] == "wss://second/ws"
        assert not client.connected and not client.data().get("runtime/connected")

    asyncio.run(_run())


def test_url_switch_respects_retry_limit_and_manual_connect_resets_it():
    import asyncio
    from ve import NodeClient

    async def run():
        attempts = []
        exhausted = asyncio.Event()
        online = False

        async def transport(url, body, timeout):
            if url == "http://second/ve":
                attempts.append(runtime.get("reconnect_attempts"))
                if not online:
                    raise ConnectionError("offline")
            return b'{"code":0,"data":{"commands":[]}}'

        root = Data("")
        client = NodeClient("http://first", "test", root_getter=lambda: root,
                            http_transport=transport, reconnect_ms=10, max_reconnect_attempts=2)
        runtime = client.data().at("runtime")

        def changed(ev):
            if ev.value == "failed" and runtime.get("reconnect_attempts") == 2:
                exhausted.set()

        stop = runtime.at("state").on_changed(changed)
        try:
            await client.connect()
            client.data().at("config").update("url", "http://second")
            await asyncio.wait_for(exhausted.wait(), timeout=2)
            assert attempts == [0, 1, 2] and not client.connected
            online = True
            await asyncio.gather(client.connect(), client.connect())
            assert attempts == [0, 1, 2, 0] and client.connected
        finally:
            stop()
            await client.close()

    asyncio.run(run())


def test_failed_mount_detaches_config_watcher(monkeypatch):
    import asyncio
    import ve
    from veservice import AsyncVeClient

    opened = []

    async def fail(self, url):
        opened.append(url)
        raise ConnectionError("offline")

    async def run():
        monkeypatch.setattr(AsyncVeClient, "_open_socket", fail)
        with pytest.raises(ConnectionError):
            await ve.rpc.mount("broken", "ws://offline", reconnect=False)
        ve.d("ve/service/node/client/broken/config/url").update("ws://other")
        await asyncio.sleep(0.01)
        assert opened == ["ws://offline"]

    asyncio.run(run())


def test_cross_thread_subscribe_and_local_only_isolation() -> None:
    import asyncio
    import threading
    from ve import CommandRegistry, Data
    from ve.sync import SyncHub

    async def _run() -> None:
        # 1. Cross-thread Data mutation pushes over SyncHub via call_soon_threadsafe
        root = Data("")
        root.at("sensor/val").set(0)
        registry = CommandRegistry(root_getter=lambda: root)
        hub = SyncHub(root_getter=lambda: root, registry=registry)

        received: asyncio.Queue = asyncio.Queue()

        class _Peer:
            peer_id = "p1"

            async def send_json(self, payload):
                await received.put(payload)

        await hub.on_connect(_Peer())
        sub = await hub.handle_message("p1", {"op": "subscribe", "params": {"path": "sensor/val", "depth": 0}})
        assert sub["code"] == 0

        def mutate_from_bg() -> None:
            root.at("sensor/val").set(42)

        t = threading.Thread(target=mutate_from_bg)
        t.start()
        t.join()

        ev = await asyncio.wait_for(received.get(), timeout=2.0)
        assert ev == {"event": "data.changed", "path": "sensor/val", "data": 42}
        hub.on_disconnect("p1")

        # 2. SyncHub exposes/executes commands from its local CommandRegistry only
        registry.reg("local.ping", lambda: {"ok": True}, desc="Local ping")
        cmds_rep = await hub.handle_message(None, {"op": "commands"})
        assert [c["name"] for c in cmds_rep["data"]["commands"]] == ["local.ping"]
        assert (await hub.handle_message(None, {"op": "describe", "params": {"name": "unknown.cmd"}}))["code"] == -3
        assert (await hub.handle_message(None, {"cmd": "unknown.cmd"}))["code"] == -3
        assert (await hub.handle_message(None, {"cmd": "local.ping"})) == {"code": 0, "data": {"ok": True}}

    asyncio.run(_run())

def test_subscription_alias_and_restore(monkeypatch):
    import asyncio
    import json
    from ve import CommandRegistry, NodeClient
    from veservice import AsyncVeClient

    async def run():
        root = Data("")
        local = Data("")
        root.at("items/tag").set(1)
        local.at("items/tag/nested").set("keep")
        hub = SyncHub(root_getter=lambda: root, registry=CommandRegistry(lambda: root))

        class Socket:
            def __init__(self, peer_id):
                self.peer_id = peer_id
                self.queue = asyncio.Queue()

            async def send_json(self, msg):
                await self.queue.put(json.dumps(msg))

            async def send(self, text):
                await self.send_json(await hub.handle_message(self.peer_id, json.loads(text)))

            def __aiter__(self):
                return self

            async def __anext__(self):
                value = await self.queue.get()
                if value is None:
                    raise StopAsyncIteration
                return value

            async def close(self):
                hub.on_disconnect(self.peer_id)
                await self.queue.put(None)

        sockets = []

        async def connect(self, url):
            ws = Socket(str(len(sockets)))
            sockets.append(ws)
            await hub.on_connect(ws)
            return ws

        monkeypatch.setattr(AsyncVeClient, "_open_socket", connect)
        client = NodeClient("ws://example", root_getter=lambda: local,
                            reconnect_ms=10, max_reconnect_attempts=5)
        await client.connect()
        try:
            assert await client.subscribe("items/#0", depth=0) == 1
            assert local.get("items/tag") == 1
            events = asyncio.Queue()
            async with AsyncVeClient("ws://example") as other:
                off = await other.subscribe("items/tag#0", lambda p, v: events.put_nowait((p, v)), depth=0)
                root.at("items/tag").set(2)
                assert await asyncio.wait_for(events.get(), 2) == ("items/tag", 2)
                assert local.get("items/tag") == 2
                assert local.get("items/tag/nested") == "keep"
                await off()

            root.erase("items")
            await sockets[0].close()
            for _ in range(500):
                if client.data().get("runtime/reconnect_attempts", 0) >= 2:
                    break
                await asyncio.sleep(0.005)
            assert len(sockets) >= 3
            root.at("items/tag").set(3)
            for _ in range(500):
                if client.connected:
                    break
                await asyncio.sleep(0.005)
            assert client.connected and local.get("items/tag") == 3
            assert local.get("items/tag/nested") == "keep"
            await client.unsubscribe("items/#0")
            root.at("items/tag").set(4)
            await client.get("items/tag")
            assert local.get("items/tag") == 3
        finally:
            await client.close()

    asyncio.run(run())

@pytest.mark.parametrize("attach", [False, True])
def test_fastapi_shared_tree_fifo_origins_and_limits(attach):
    import asyncio
    from fastapi import FastAPI
    from fastapi.testclient import TestClient
    from starlette.websockets import WebSocketDisconnect
    from ve import AssetMountTable, CommandRegistry, attach_to

    root = Data("")
    registry = CommandRegistry(lambda: root)
    assets = AssetMountTable()
    assets.mount("catalog", Asset.from_native({"part": 17}))
    root.at("mode").set("old")
    root.at("ve/service/node/server/http/config/max_payload").set(256)
    root.at("ve/service/node/server/ws/config/max_payload").set(160)

    @registry.reg("set_mode")
    async def set_mode(mode: str):
        await asyncio.sleep(0.01)
        root.at("mode").set(mode)
        return mode

    allowed_origin = "http://localhost:5173"
    options = dict(root_getter=lambda: root, registry=registry, assets=assets, origins=[allowed_origin])
    app = attach_to(FastAPI(), **options) if attach else create_app(**options)
    assert root.find("ve/service/node/server/http/config/origins").to_native() == [allowed_origin]
    with TestClient(app, base_url="http://127.0.0.1:12345") as client:
        origin = "http://127.0.0.1:12345"
        assert client.get("/d/mode", headers={"origin": origin}).json() == "old"
        assert client.get("/d/mode", headers={"origin": allowed_origin}).json() == "old"
        assert client.get("/cmd/set_mode").json()["code"] == 0
        assert client.post("/ve", json={"cmd": "set_mode", "params": {"mode": "new"}}).json()["code"] == 0
        assert client.get("/d/mode").json() == "new"
        assert client.post("/ve", content=b"x" * 257).status_code == 413
        assert client.put("/data/mode", json="bad", headers={"origin": "https://other.invalid"}).status_code == 403
        assert client.get("/d/mode").json() == "new"
        for path in ("/a/catalog", "/asset/catalog"):
            for fmt in ("xml", "md"):
                reply = client.get(path, params={"format": fmt})
                assert reply.headers["content-type"].startswith("text/plain")
                assert reply.text == schema.from_asset(fmt, assets.find("catalog"))

        with pytest.raises(WebSocketDisconnect):
            with client.websocket_connect("/ws", headers={"origin": "https://other.invalid"}):
                pytest.fail("unexpected cross-origin connection")
        with client.websocket_connect("/ws") as ws:
            assert root.get("ve/service/node/server/ws/runtime/connections") == 1
            ws.send_json({"cmd": "set_mode", "params": {"mode": "first"}, "id": 1})
            ws.send_json({"op": "get", "params": {"path": "mode"}, "id": 2})
            assert ws.receive_json()["id"] == 1
            assert ws.receive_json() == {"id": 2, "code": 0, "data": {"value": "first"}}
            ws.send_json({"id": 3, "async": True, "op": "children", "params": {"limit": []}})
            assert ws.receive_json() == {"id": 3, "code": 0, "accepted": True}
            failed = ws.receive_json()
            assert failed["id"] == 3 and failed["code"] == -2
            ws.send_json({"id": 4, "op": "pull", "params": {"format": "Bin"}})
            assert ws.receive_json()["code"] == -4
            ws.send_json({"batch": [{"cmd": "set_mode", "params": {"mode": "second"}}], "id": 5})
            ws.send_json({"op": "get", "params": {"path": "mode"}, "id": 6})
            assert ws.receive_json()["id"] == 5
            assert ws.receive_json()["data"] == {"value": "second"}
            ws.send_text("中" * 54)
            with pytest.raises(WebSocketDisconnect) as exc:
                ws.receive_json()
            assert exc.value.code == 1009
    assert root.get("ve/service/node/server/ws/runtime/connections") == 0
    for name in ("ws", "http"):
        assert root.get(f"ve/service/node/server/{name}/runtime/listening") is False


def test_serve_binds_an_ephemeral_port_and_resets_runtime(monkeypatch):
    import asyncio
    import uvicorn
    from ve import serve

    root = data.reset()
    bound = []

    async def capture(self, sockets):
        assert self.config.port == 0
        port = sockets[0].getsockname()[1]
        assert port > 0
        for name in ("ws", "http"):
            assert root.find(f"ve/service/node/server/{name}/enable") is None
            assert root.get(f"ve/service/node/server/{name}/config/transport") == name
            assert root.get(f"ve/service/node/server/{name}/config/schema") == "json"
            assert root.get(f"ve/service/node/server/{name}/config/port") == 0
            assert root.get(f"ve/service/node/server/{name}/runtime/port") == port
        bound.append(port)

    monkeypatch.setattr(uvicorn.Server, "serve", capture)
    asyncio.run(serve(host="127.0.0.1", port=0))
    assert len(bound) == 1
    for name in ("ws", "http"):
        assert root.get(f"ve/service/node/server/{name}/runtime/listening") is False

def test_gzip_asset_output_is_bounded():
    compressed = Asset.from_native({"value": 1}).to_bytes(compress=True)
    for n in (1, 256 * 1024 * 1024 + 1):
        with pytest.raises(ValueError, match="GZIP"):
            Asset.from_bytes(compressed[:-4] + n.to_bytes(4, "little"))


def test_regression_sync_global_root_bin_empty_xml_bool_and_invalid_path():
    import struct
    from fastapi.testclient import TestClient
    from ve.bin_format import BIN_HEADER_SIZE, BIN_NODE_DICT, BIN_NODE_LIST, BIN_NONE, BIN_RECORD_SIZE
    from ve.rpc import _sync_global_root

    # 1. _sync_global_root with COPY_REMOVE removes all unmatched keys without skipping
    target = Data("")
    target.at("a").set(1)
    target.at("b").set(2)
    target.at("c").set(3)
    target.at("ve/local").set("keep")
    incoming = Data("")
    incoming.at("d").set(4)
    _sync_global_root(target, incoming, COPY_STRICT)
    assert target.ls() == ["ve", "d"]
    assert target.get("ve/local") == "keep"
    assert target.get("d") == 4

    # 2. bin empty containers store shape in record flags and keep BIN_NONE value (C++/JS/Py parity)
    empty_src = Data("")
    empty_src.at("obj").reserve(0, 0)
    empty_src.at("arr").reserve(0)
    raw = schema.from_data("bin", empty_src)
    # Record layout: val_type u8 at +28, flags u8 at +29, val_payload u64 at +32
    for nid, expected_flags in ((1, BIN_NODE_LIST | BIN_NODE_DICT), (2, BIN_NODE_LIST)):
        base = BIN_HEADER_SIZE + nid * BIN_RECORD_SIZE
        val_type, rec_flags = struct.unpack_from("<BB", raw, base + 28)
        (payload_val,) = struct.unpack_from("<Q", raw, base + 32)
        assert val_type == BIN_NONE
        assert rec_flags == expected_flags
        assert payload_val == 0
    restored = Data("")
    assert schema.to_data("bin", restored, raw) is True
    assert restored.to_native() == {"obj": {}, "arr": []}

    # 3. XML bool attributes serialize lowercase true/false
    xml_node = Data("cfg")
    xml_node.at("@enabled").set(True)
    xml_node.at("@debug").set(False)
    xml_out = schema.from_data("xml", xml_node)
    assert 'enabled="true"' in xml_out and 'debug="false"' in xml_out

    # 4. Data.at and HTTP /data reject invalid paths cleanly without partial ancestor creation
    r = Data("")
    with pytest.raises(ValueError):
        r.at("brand/new/a#bad")
    assert r.find("brand") is None
    assert r.erase("/") is False

    app = create_app(root_getter=lambda: r)
    with TestClient(app, base_url="http://127.0.0.1:12345") as client:
        resp = client.put("/data/brand/new/a%23bad", json=1)
        assert resp.status_code == 400
    assert r.find("brand") is None


def test_mounted_node_client_isolation_and_synchub_service_op_factory(monkeypatch):
    import asyncio
    import json
    from ve import CommandRegistry, NodeClient
    from veservice import AsyncVeClient

    async def run():
        # 1. Mounted NodeClients stay pure client wrappers without touching ve/factory or <mountPath>/ve
        import ve
        root = Data("")

        class MockSocket:
            def __init__(self, tag: str) -> None:
                self.tag = tag
                self.queue: asyncio.Queue = asyncio.Queue()

            async def send(self, text: str) -> None:
                msg = json.loads(text)
                if msg.get("op") == "commands":
                    reply = {"id": msg["id"], "code": 0, "data": {"commands": [{"name": "shared.cmd", "help": "h"}]}}
                else:
                    reply = {"id": msg["id"], "code": 0, "data": {"echo": self.tag}}
                await self.queue.put(json.dumps(reply))

            def __aiter__(self):
                return self

            async def __anext__(self):
                item = await self.queue.get()
                if item is None:
                    raise StopAsyncIteration
                return item

            async def close(self) -> None:
                await self.queue.put(None)

        async def open_socket(self, url: str):
            return MockSocket("from-r1" if "r1" in url else "from-r2")

        monkeypatch.setattr(AsyncVeClient, "_open_socket", open_socket)
        c1 = NodeClient("ws://r1/ws", "robot1", root_getter=lambda: root, reconnect=False)
        c2 = NodeClient("ws://r2/ws", "robot2", root_getter=lambda: root, reconnect=False)
        assert not hasattr(c1, "registry")
        await c1.connect()
        await c2.connect()
        try:
            assert root.find("robot1") is None
            assert root.find("robot2") is None
            assert root.find("ve/factory") is None
            assert c1.data().get("runtime/commands/shared.cmd") == "h"
            assert c2.data().get("runtime/commands/shared.cmd") == "h"
            assert await c1.call("shared.cmd") == {"echo": "from-r1"}
            assert await c2.call("shared.cmd") == {"echo": "from-r2"}
        finally:
            await c1.close()
            await c2.close()
        assert c1.data().find("runtime/commands") is None
        assert c2.data().find("runtime/commands") is None

        # ve.rpc.mount + ve.rpc.run(mount=...) routes cleanly and rejects after unmount
        await ve.rpc.mount("arm", "ws://r2/ws", reconnect=False)
        try:
            assert await ve.rpc.run("shared.cmd", mount="arm") == {"echo": "from-r2"}
        finally:
            await ve.rpc.unmount("arm")
        with pytest.raises(ConnectionError):
            await ve.rpc.run("shared.cmd", mount="arm")

        # 2. SyncHub registers built-in ops in ve/factory/service/op and dispatches live
        srv_root = Data("")
        srv_root.at("sensor/v").set(None)
        reg1 = CommandRegistry(lambda: srv_root)
        reg1.reg("only.one", lambda: 1, desc="One")
        hub1 = SyncHub(root_getter=lambda: srv_root, registry=reg1)

        assert srv_root.find("ve/factory/service/op") is not None
        assert hub1.ops.keys() == [
            "get", "set", "pull", "push", "meta", "children", "erase", "reorder",
            "trigger", "subscribe", "unsubscribe", "commands", "describe",
        ]

        srv_root.at("ve/factory/service/op/get/_instruction/description").set("Live py op doc")
        desc = await hub1.handle_message(None, {"op": "describe", "params": {"name": "get"}})
        assert desc["code"] == 0 and desc["data"]["description"] == "Live py op doc"

        hub1.ops.reg("ping", lambda n=1: {"pong": n}, desc="Custom ping")
        assert await hub1.handle_message(None, {"op": "ping", "params": {"n": 7}}) == {"code": 0, "data": {"pong": 7}}
        assert (await hub1.handle_message(None, {"op": "describe", "params": {"name": "ping"}}))["data"]["description"] == "Custom ping"
        hub1.ops.unreg("ping")
        assert (await hub1.handle_message(None, {"op": "ping"}))["code"] == -3

        # Two SyncHubs on one root keep independent registries and peer sessions
        root2 = Data("")
        reg2 = CommandRegistry(lambda: root2)
        reg2.reg("only.two", lambda: 2, desc="Two")
        hub2 = SyncHub(root_getter=lambda: srv_root, registry=reg2)
        assert [c["name"] for c in (await hub1.handle_message(None, {"op": "commands"}))["data"]["commands"]] == ["only.one"]
        assert [c["name"] for c in (await hub2.handle_message(None, {"op": "commands"}))["data"]["commands"]] == ["only.two"]

        # subscribe with immediate=True on a None-valued node keeps explicit data=None
        class Peer:
            peer_id = "p-null"

            async def send_json(self, _payload):
                pass

        await hub1.on_connect(Peer())
        sub = await hub1.handle_message("p-null", {"op": "subscribe", "params": {"path": "sensor/v", "depth": 0, "immediate": True}})
        assert sub == {"code": 0, "data": None}
        hub1.on_disconnect("p-null")

    asyncio.run(run())


def test_fastapi_custom_hub_listening_lifecycle_and_no_fake_config_root(monkeypatch):
    import asyncio
    import uvicorn
    from fastapi.testclient import TestClient
    from ve import CommandRegistry, serve

    data.reset()
    custom_root = Data("")
    custom_root.at("robot/mode").set("isolated")
    custom_reg = CommandRegistry(lambda: custom_root)
    custom_reg.reg("ping", lambda: "pong")
    custom_hub = SyncHub(root_getter=lambda: custom_root, registry=custom_reg)

    # 1. create_app(custom_hub) derives root_getter from hub, has no fake config/root, and is not listening yet
    app = create_app(custom_hub)
    for name in ("http", "ws"):
        assert custom_root.get(f"ve/service/node/server/{name}/runtime/listening") is False
        assert custom_root.find(f"ve/service/node/server/{name}/config/root") is None
    assert data.root().find("ve/service/node/server") is None

    with TestClient(app, base_url="http://127.0.0.1:12345") as client:
        for name in ("http", "ws"):
            assert custom_root.get(f"ve/service/node/server/{name}/runtime/listening") is True
        assert client.get("/d/robot/mode").json() == "isolated"
        assert client.put("/data/robot/speed", json=2.5).status_code == 200
        assert custom_root.get("robot/speed") == 2.5
        assert data.root().find("robot") is None
    for name in ("http", "ws"):
        assert custom_root.get(f"ve/service/node/server/{name}/runtime/listening") is False

    # 2. serve(hub=custom_hub) uses hub's root and never sets listening=True if bind_socket fails
    seen_listening = []
    custom_root.at("ve/service/node/server/http/runtime/listening").on_changed(
        lambda ev: seen_listening.append(ev.value)
    )

    def fail_bind(self):
        raise OSError("address already in use")

    monkeypatch.setattr(uvicorn.Config, "bind_socket", fail_bind)
    with pytest.raises(OSError, match="address already in use"):
        asyncio.run(serve(host="127.0.0.1", port=0, hub=custom_hub))
    assert True not in seen_listening
    assert custom_root.get("ve/service/node/server/http/runtime/listening") is False
    assert custom_root.find("ve/service/node/server/http/runtime/port") is None
    assert data.root().find("ve/service/node/server") is None


def test_python_rpc_live_subscribe_paths_named_mount_ve_per_tree_client_and_no_batch(monkeypatch):
    import asyncio
    import json
    import ve
    from ve import CommandRegistry, NodeClient
    from veservice import AsyncVeClient

    # 1. batch(), Result, and DataEvent.origin removed; VeError exported
    assert not hasattr(ve, "batch")
    assert not hasattr(ve, "Result")
    assert hasattr(ve, "VeError")
    seen_ev = []
    n = Data("n")
    n.on_changed(seen_ev.append)
    n.set(1)
    assert not hasattr(seen_ev[0], "origin")

    async def run():
        server_root = Data("")
        server_root.at("system/status").set("running")
        server_root.at("system/tick").set(7)
        server_root.at("ve/service/node/server/http/config/transport").set("http")
        reg_a = CommandRegistry(lambda: server_root)
        reg_a.reg("who", lambda: "A")
        hub_a = SyncHub(root_getter=lambda: server_root, registry=reg_a)

        server_b = Data("")
        reg_b = CommandRegistry(lambda: server_b)
        reg_b.reg("who", lambda: "B")
        hub_b = SyncHub(root_getter=lambda: server_b, registry=reg_b)

        class MockSocket:
            def __init__(self, hub: SyncHub, pid: str) -> None:
                self.hub = hub
                self.peer_id = pid
                self.queue: asyncio.Queue = asyncio.Queue()

            async def send_json(self, msg):
                await self.queue.put(json.dumps(msg))

            async def send(self, text: str) -> None:
                await self.send_json(await self.hub.handle_message(self.peer_id, json.loads(text)))

            def __aiter__(self):
                return self

            async def __anext__(self):
                item = await self.queue.get()
                if item is None:
                    raise StopAsyncIteration
                return item

            async def close(self) -> None:
                self.hub.on_disconnect(self.peer_id)
                await self.queue.put(None)

        counter = 0

        async def open_socket(self, url: str):
            nonlocal counter
            counter += 1
            hub = hub_b if "srv-b" in url else hub_a
            ws = MockSocket(hub, f"p{counter}")
            await hub.on_connect(ws)
            return ws

        monkeypatch.setattr(AsyncVeClient, "_open_socket", open_socket)

        # 2. AsyncVeClient has no subscription_key / on_event backdoors and supports unified ops
        async with AsyncVeClient("ws://srv-a/ws") as raw:
            assert not hasattr(raw, "subscription_key")
            assert not hasattr(raw, "on_event")
            with pytest.raises(RuntimeError) as exc:
                await raw.get("missing")
            assert exc.value.code == -3
            assert await raw.get("missing", False) is False
            assert await raw.meta("missing") is None
            assert await raw.describe("missing") is None
            assert await raw.erase("missing") is False
            assert await raw.trigger("missing") is False
            xml_pull = await raw.pull("system", format="xml")
            assert xml_pull["format"] == "xml" and "running" in xml_pull["text"]

        # 3. config/subscribe_paths live tree edits take effect (no _initial_targets shadow)
        local = Data("")
        client = NodeClient(
            "ws://srv-a/ws",
            "remote",
            root_getter=lambda: local,
            reconnect=False,
            subscribe_paths=[{"path": "system/tick", "depth": 0}],
        )
        assert client.data().find("config/subscribe_paths").to_native() == [{"path": "system/tick", "depth": 0}]
        client.data().at("config/subscribe_paths").from_native([{"path": "system/status", "depth": 0}], COPY_STRICT)
        await client.connect()
        try:
            assert local.get("remote/system/status") == "running"
            assert local.find("remote/system/tick") is None
            # 4. Named mount pull("") preserves remote ve/ subtree
            await client.pull("")
            assert local.get("remote/ve/service/node/server/http/config/transport") == "http"
            assert local.get("ve/service/node/client/remote/runtime/connected") is True
        finally:
            await client.close()

        # 5. Per-tree _client isolation (no global _links)
        root_a = Data("")
        root_b = Data("")
        await ve.rpc.mount("arm", "ws://srv-a/ws", root_getter=lambda: root_a, reconnect=False)
        await ve.rpc.mount("arm", "ws://srv-b/ws", root_getter=lambda: root_b, reconnect=False)
        try:
            assert "_client" not in root_a.find("ve/service/node/client/arm").to_native()
            assert await ve.rpc.run("who", mount="arm", root_getter=lambda: root_a) == "A"
            assert await ve.rpc.run("who", mount="arm", root_getter=lambda: root_b) == "B"
        finally:
            await ve.rpc.unmount("arm", root_getter=lambda: root_a)
            await ve.rpc.unmount("arm", root_getter=lambda: root_b)
        assert root_a.find("ve/service/node/client/arm/_client") is None
        assert root_b.find("ve/service/node/client/arm/_client") is None

    asyncio.run(run())
