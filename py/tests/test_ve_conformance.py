"""Python conformance runner executing spec/data_conformance.json."""

from __future__ import annotations

import asyncio
import json
from pathlib import Path
import sys

import pytest

# Ensure py is importable
PY_ROOT = Path(__file__).resolve().parents[1]
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

import ve  # noqa: E402
from ve import (  # noqa: E402
    Asset,
    COPY_DEFAULT,
    COPY_INSERT,
    COPY_REPLACE,
    COPY_STRICT,
    COPY_UPDATE,
    a,
    asset,
    cmd,
    d,
    data,
    schema,
)

SPEC_PATH = Path(__file__).resolve().parents[2] / "spec" / "data_conformance.json"
SPEC = json.loads(SPEC_PATH.read_text(encoding="utf-8"))

FLAG_MAP = {
    "COPY_DEFAULT": int(COPY_DEFAULT),
    "COPY_INSERT": int(COPY_INSERT),
    "COPY_REPLACE": int(COPY_REPLACE),
    "COPY_STRICT": int(COPY_STRICT),
    "COPY_STRICT_UPDATE": int(COPY_STRICT | COPY_UPDATE),
}


@pytest.mark.parametrize("case", SPEC["cases"], ids=lambda c: c["id"])
def test_conformance_case(case: dict) -> None:
    data.reset()
    asset.unmount_all()
    cmd.clear()

    events: dict[str, list] = {}
    refs: dict[str, object] = {}

    for step in case["steps"]:
        op = step["op"]
        if op == "expect_find_null":
            assert d(step["path"], False) is None
        elif op == "expect_find_exists":
            assert d(step["path"], False) is not None
        elif op == "expect_get":
            assert data.root().get(step["path"]) == step["expected"]
        elif op == "expect_count":
            node = d(step["path"], False)
            assert node is not None
            assert node.count() == step["expected"]
        elif op == "at":
            d(step["path"])
        elif op == "set":
            d(step["path"]).set(step["value"])
        elif op == "update":
            changed = data.root().update(step["path"], step["value"])
            assert changed is step["expect_changed"]
        elif op == "append":
            ch = d(step["path"]).append(step["name"])
            ch.set(step["value"])
        elif op == "expect_keys":
            keys = [k for k, _ in d(step["path"], False).child_entries()]
            assert keys == step["expected"]
        elif op == "expect_child_names":
            assert d(step["path"], False).child_names() == step["expected"]
        elif op == "listen_changed":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_changed(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_added":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_added(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_removed":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_removed(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_reordered":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_reordered(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_activated":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_activated(lambda ev, t=tag: events[t].append(ev))
        elif op == "reorder_move":
            changed = d(step["path"], False).reorder(step["from"], step["to"])
            assert changed is step["expect_changed"]
        elif op == "reorder_list":
            changed = d(step["path"], False).reorder(step["order"])
            assert changed is step["expect_changed"]
        elif op == "watch":
            d(step["path"]).watch(step["on"])
        elif op == "watch_all":
            d(step["path"]).watch_all(step["on"], step.get("depth", -1))
        elif op == "silent":
            d(step["path"]).silent(step["on"])
        elif op == "expect_event_count":
            assert len(events[step["tag"]]) == step["expected"]
        elif op == "expect_event_count_gte":
            assert len(events[step["tag"]]) >= step["expected"]
        elif op == "clear_events":
            events[step["tag"]].clear()
        elif op == "mark_ref":
            refs[step["ref"]] = d(step["path"], False)
        elif op == "expect_same_ref":
            assert d(step["path"], False) is refs[step["ref"]]
        elif op == "copy":
            flags = FLAG_MAP[step["flags"]]
            d(step["to"]).copy(d(step["from"], False), flags)
        elif op == "asset_from_data_roundtrip_mount":
            shard = Asset.from_data(d(step["source"], False))
            raw = shard.to_bytes()
            reloaded = Asset.from_bytes(raw)
            asset.mount(step["mount"], reloaded)
        elif op == "expect_asset_get":
            node = a(step["path"])
            assert node is not None
            assert node.get() == step["expected"]
        elif op == "expect_asset_null":
            assert a(step["path"]) is None
        elif op == "data_from_asset":
            node = a(step["asset_path"])
            assert node is not None
            d(step["data_path"]).from_asset(node)
        elif op == "asset_unmount":
            assert asset.unmount(step["mount"]) is True
        elif op == "cmd_reg_echo":
            mul = step["multiplier"]
            cmd.reg(step["name"], lambda x, m=mul: {"value": x * m}, desc=step["desc"])
        elif op == "cmd_update_echo":
            mul = step["multiplier"]
            cmd.update(step["name"], lambda x, m=mul: {"value": x * m}, desc=step["desc"])
        elif op == "cmd_unreg":
            assert cmd.unreg(step["name"]) is True
        elif op == "cmd_expect_has":
            assert cmd.has(step["name"]) is step["expected"]
        elif op == "cmd_expect_keys":
            assert cmd.keys() == step["expected"]
        elif op == "cmd_run":
            if step["expect_ok"]:
                res = asyncio.run(cmd.run(step["name"], step["params"]))
                assert res["value"] == step["expect_value"]
            else:
                with pytest.raises(ve.VeError) as exc:
                    asyncio.run(cmd.run(step["name"], step["params"]))
                assert exc.value.code < 0
        elif op == "from_native":
            d(step["path"]).from_native(step["value"])
        elif op == "expect_to_native":
            node = d(step["path"], False)
            assert node is not None
            assert node.to_native() == step["expected"]
        elif op == "expect_dump_contains":
            node = d(step["path"], False)
            assert node is not None
            text = node.dump()
            for sub in step["substrings"]:
                assert sub in text
        elif op == "schema_bin_roundtrip":
            raw = schema.from_data("bin", d(step["from"], False))
            assert schema.to_data("bin", d(step["to"]), raw) is True
        elif op == "schema_json_roundtrip":
            raw = schema.from_data("json", d(step["from"], False))
            assert schema.to_data("json", d(step["to"]), raw) is True
        else:
            raise AssertionError(f"Unknown conformance op: {op}")

def test_strict_copy_preserves_first_child_and_listener_when_multiplicity_changes():
    target = ve.Data("")
    first = target.append("a")
    first.set(1)
    changed = []
    first.on_changed(lambda ev: changed.append(ev.value))
    source = ve.Data("")
    source.append("a").set(2)
    source.append("a").set(3)
    target.copy(source, COPY_STRICT)
    assert target.find("a#0") is first and target.get("a#1") == 3
    target.from_native({"a": 4}, COPY_STRICT)
    assert target.find("a") is first and changed == [2, 4]


def test_text_formats_omit_container_markers_and_preserve_scalars():
    root = ve.Data("root").from_native({"parent": {"name": "item", "empty": {}, "rows": [], "zero": 0}})
    for fmt in ("xml", "md"):
        text = schema.from_data(fmt, root)
        assert "item" in text and "0" in text
        assert "{}" not in text and "[]" not in text

def test_command_prefix_and_local_registry():
    root = ve.Data()
    registry = ve.CommandRegistry(lambda: root)
    assert not hasattr(registry, "run_local")
    assert not hasattr(registry, "_reg_remote")
    registry.reg("a", lambda: 0)
    registry.reg("a.b", lambda: 1)
    child = root.find("ve/factory/cmd/a/b")
    assert child is not None
    registry.unreg("a")
    assert not registry.has("a")
    assert root.find("ve/factory/cmd/a").get() is None
    assert root.find("ve/factory/cmd/a/b") is child
    assert root.find("ve/factory/cmd/a/_instruction") is None
    assert asyncio.run(registry.run("a.b")) == 1
    registry.unreg("a.b")
    assert root.find("ve/factory/cmd/a") is None

    ve.register_builtins(registry)
    assert registry.keys() == ["search"]
    assert "origin" not in registry.describe("search")
    assert "ve/factory/cmd/search" in asyncio.run(registry.run("search", pattern="a"))["matches"]
    with pytest.raises(ve.VeError) as exc:
        asyncio.run(registry.run("missing"))
    assert exc.value.code == -3


def test_lazy_containers_direct_asset_ops_and_strict_keys():
    from ve.data import parse_key

    # 1. Lazy storage via reserve / capacity without value pollution
    leaf = ve.Data("leaf")
    assert leaf.get() is None and leaf.capacity() == (-1, -1)
    assert leaf.to_native() is None

    arr = ve.Data("arr").reserve(0)
    assert arr.get() is None and arr.capacity() == (0, -1)
    assert arr.to_native() == []

    obj = ve.Data("obj").reserve(0, 0)
    assert obj.get() is None and obj.capacity() == (0, 0)
    assert obj.to_native() == {}

    # Persistence across take() / clear()
    arr.append("").set(10)
    arr.clear()
    assert arr.capacity() == (0, -1) and arr.to_native() == []

    obj.append("k").set(1)
    obj.take("k")
    assert obj.capacity() == (0, 0) and obj.to_native() == {}

    # Round-trip empty {} / [] / null across Data, Asset, JSON, and bin
    sample = {"obj": {}, "arr": [], "nil": None, "nonempty": {"a": 1}, "nums": [1, 2]}
    root = ve.Data("root").from_native(sample)
    assert root.find("obj").get() is None and root.find("obj").capacity()[1] >= 0
    assert root.find("arr").get() is None and root.find("arr").capacity() == (0, -1)
    assert root.find("nil").get() is None and root.find("nil").capacity() == (-1, -1)
    assert root.to_native() == sample

    shard = Asset.from_native(sample, "root")
    assert shard.find("obj").get() is None and shard.find("obj").capacity() == (0, 0)
    assert shard.find("arr").get() is None and shard.find("arr").capacity() == (0, -1)
    assert shard.find("nil").get() is None and shard.find("nil").capacity() == (-1, -1)
    assert shard.find("nonempty").get() is None and shard.find("nonempty").capacity() == (1, 1)
    assert shard.find("nums").get() is None and shard.find("nums").capacity() == (2, -1)
    assert shard.to_native() == sample
    assert Asset.from_asset(shard).to_native() == sample

    for fmt in ("xml", "md"):
        text = schema.from_asset(fmt, shard)
        assert "{}" not in text and "[]" not in text

    bin_bytes = schema.from_asset("bin", shard)
    from_bin_asset = schema.to_asset("bin", bin_bytes)
    assert from_bin_asset is not None and from_bin_asset.to_native() == sample

    from_bin_data = ve.Data("root")
    assert schema.to_data("bin", from_bin_data, bin_bytes) is True
    assert from_bin_data.to_native() == sample

    json_asset = schema.to_asset("json", schema.from_asset("json", shard))
    assert json_asset is not None and json_asset.to_native() == sample

    # COPY_INSERT fills null node values (including lazy empty containers) and preserves non-null scalars
    merge_dst = ve.Data("dst").from_native({"nil": None, "str": "", "list": [], "dict": {}})
    merge_dst.from_native({"nil": 1, "str": 2, "list": 3, "dict": 4, "added": 5}, COPY_INSERT)
    assert merge_dst.to_native() == {"nil": 1, "str": "", "list": 3, "dict": 4, "added": 5}

    # 2. Strict parse_key & child(name, -1) rejected on both Data and Asset
    assert parse_key("item") == ("item", 0)
    assert parse_key("item#2") == ("item", 2)
    assert parse_key("#3") == ("", 3)
    assert parse_key("item#") == ("item", 0)
    assert parse_key("#") == ("", 0)
    assert parse_key("") is None
    assert parse_key("item#-1") is None
    assert parse_key("#-1") is None
    assert parse_key("item#abc") is None

    dup = ve.Data("dup")
    dup.append("tag").set("first")
    dup.append("tag").set("second")
    assert dup.child("tag", 0).get() == "first"
    assert dup.child("tag", 1).get() == "second"
    assert dup.child("tag", -1) is None
    assert dup.find("tag#-1") is None
    assert dup.child(-1).get() == "second"

    dup_asset = Asset.from_data(dup)
    assert dup_asset.child("tag", 0).get() == "first"
    assert dup_asset.child("tag", 1).get() == "second"
    assert dup_asset.child("tag", -1) is None
    assert dup_asset.find("tag#-1") is None
    assert dup_asset.child(-1).get() == "second"


def test_command_asset_instruction_overlay_and_unreg_isolation():
    root = ve.Data("")
    assets = ve.AssetMountTable()
    registry = ve.CommandRegistry(lambda: root, assets)

    pack = Asset.from_native(
        {
            "definitions": {
                "Pose": {
                    "type": "object",
                    "properties": {
                        "x": {"type": "number"},
                        "unit": {"$ref": "#/definitions/Unit"},
                    },
                },
                "Unit": {"type": "string", "enum": ["mm", "m"]},
            },
            "robot": {
                "move": {
                    "instruction": {
                        "description": "Static Asset description",
                        "usage": "robot.move <pose>",
                        "input_schema": {"$ref": "#/definitions/Pose"},
                    }
                }
            },
        }
    )
    assert registry.mount(pack) is True

    # Register handler with no ad-hoc metadata: Asset instruction supplies fields, Data stays clean
    registry.reg("robot.move", lambda x=0: x)
    assert root.find("ve/factory/cmd/robot/move/_instruction") is None
    meta1 = registry.describe("robot.move")
    assert meta1["description"] == "Static Asset description"
    assert meta1["usage"] == "robot.move <pose>"
    assert meta1["input_schema"]["properties"]["x"] == {"type": "number"}
    assert meta1["definitions"]["Unit"] == {"type": "string", "enum": ["mm", "m"]}

    # Ad-hoc reg description lives on Data and overlays on top of Asset without mutating Asset
    registry.reg("robot.move", lambda x=0: x, desc="Ad-hoc Data override")
    assert root.find("ve/factory/cmd/robot/move/_instruction/description").get() == "Ad-hoc Data override"
    assert assets.find("ve/factory/cmd/robot/move/instruction/description").get() == "Static Asset description"
    meta2 = registry.describe("robot.move")
    assert meta2["description"] == "Ad-hoc Data override"
    assert meta2["usage"] == "robot.move <pose>"
    assert meta2["input_schema"]["properties"]["x"] == {"type": "number"}

    # unreg cleans Data only and leaves Asset untouched
    assert registry.unreg("robot.move") is True
    assert root.find("ve/factory/cmd/robot") is None
    assert assets.find("ve/factory/cmd/robot/move/instruction/description").get() == "Static Asset description"

    # Re-registering without ad-hoc opts sees untouched Asset instruction again
    registry.reg("robot.move", lambda x=0: x, desc="")
    assert registry.describe("robot.move")["description"] == "Static Asset description"
    assert registry.unmount() is True


def test_raw_command_no_child_node_custom_factory_and_builtins():
    root = ve.Data("")
    assets = ve.AssetMountTable()
    registry = ve.CommandRegistry(lambda: root, assets)

    def raw_echo(_ctx, in_d, out_d):
        """Raw echo doc."""
        out_d.set("got", in_d.to_native())

    registry.reg("raw.echo", raw_echo, raw=True)
    raw_node = root.find("ve/factory/cmd/raw/echo")
    assert raw_node is not None
    assert raw_node.find("_raw") is None
    assert raw_node.count() == 0
    meta = registry.describe("raw.echo")
    assert meta["description"] == "Raw echo doc."
    assert meta["input_schema"]["properties"] == {}
    assert asyncio.run(registry.run("raw.echo", {"x": 3})) == {"got": {"x": 3}}
    assert asyncio.run(registry.run("raw.echo", [4, 5])) == {"got": [4, 5]}

    # Updating description keeps wrapped raw handler intact
    assert registry.update("raw.echo", desc="Updated raw") is True
    assert registry.describe("raw.echo")["description"] == "Updated raw"
    assert asyncio.run(registry.run("raw.echo", ok=True)) == {"got": {"ok": True}}

    # Returning None returns populated out_d; raising VeError propagates code and data
    def raw_out(_ctx, in_d, out_d):
        out_d.set("v", in_d.get("n"))

    registry.reg("raw.out", raw_out, raw=True)
    assert root.find("ve/factory/cmd/raw/out/_raw") is None
    assert asyncio.run(registry.run("raw.out", {"n": 9})) == {"v": 9}

    def raw_fail(_ctx, _in_d, _out_d):
        raise ve.VeError("bad raw", -2, {"field": "n"})

    registry.reg("raw.fail", raw_fail, raw=True)
    with pytest.raises(ve.VeError, match="bad raw") as exc:
        asyncio.run(registry.run("raw.fail"))
    assert exc.value.code == -2 and exc.value.data == {"field": "n"}

    # Custom factory namespace lives under ve/factory/<name>
    op_reg = ve.CommandRegistry(lambda: root, assets, factory="service/op")
    assert op_reg.asset_path("get") == "ve/factory/service/op/get"
    op_reg.reg("ping", lambda: "pong", desc="Ping op")
    assert callable(root.get("ve/factory/service/op/ping"))
    assert registry.has("ping") is False
    assert asyncio.run(op_reg.run("ping")) == "pong"

    # register_builtins preserves existing local search
    registry.reg("search", lambda **_: "custom-search")
    ve.register_builtins(registry)
    assert asyncio.run(registry.run("search", pattern="x")) == "custom-search"
