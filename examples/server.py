"""Run with python examples/server.py after installing ./py[server]."""
import asyncio
import sys

import ve


def register_example():
    ve.d("system/status").set("running")
    ve.d("system/tick").set(0)
    ve.asset.mount("catalog", ve.Asset.from_native({"models": {"arm6": {"dof": 6}}}))

    @ve.cmd.reg(
        "job.compute", description="Double an integer from 0 to 100.",
        input_schema={"type": "object", "properties": {"x": {"type": "integer", "minimum": 0, "maximum": 100}},
                      "required": ["x"]},
        output_schema={"type": "object", "properties": {"result": {"type": "integer"}}},
    )
    def compute(x: int = -1):
        if type(x) is not int or not 0 <= x <= 100:
            return ve.Result.fail("x must be between 0 and 100", -2, {"field": "x"})
        return {"result": x * 2}

    @ve.cmd.reg("system.advance")
    def advance() -> dict:
        tick = ve.d("system/tick")
        tick.set(tick.get() + 1)
        return {"tick": tick.get()}


if __name__ == "__main__":
    register_example()
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12199
    print(f"HTTP http://127.0.0.1:{port}  WebSocket ws://127.0.0.1:{port}/ws", flush=True)
    asyncio.run(
        ve.serve(
            host="127.0.0.1",
            port=port,
            cors_origins=["http://127.0.0.1:8000", "http://localhost:8000"],
        )
    )
