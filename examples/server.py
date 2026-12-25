"""Run with python examples/server.py after installing ./py[server]."""
import asyncio
import sys

import ve


def register_example():
    ve.d("system/status").set("running")
    ve.d("system/tick").set(0)
    ve.asset.mount("catalog", ve.Asset.from_native({"models": {"arm6": {"dof": 6}}}))

    @ve.cmd.reg("job.compute")
    def compute(x: int) -> dict:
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
    asyncio.run(ve.serve(host="127.0.0.1", port=port))
