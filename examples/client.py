"""Mirror a remote path and use discovered commands through the native VE runtime."""
import asyncio
import sys
import ve


async def main():
    ws_url = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:12199/ws"
    http_url = sys.argv[2] if len(sys.argv) > 2 else "http://127.0.0.1:12199"
    link = await ve.rpc.connect(ws_url, http_url=http_url, reconnect=False)
    try:
        info = await link.describe("job.compute")
        print("command", info["description"], info["input_schema"]["properties"]["x"])
        computed = await link.call("job.compute", [21], async_exec=True, timeout=5,
                                   on_accepted=lambda: print("accepted"))
        print("computed", computed["result"])
        try:
            await link.call("job.compute", {"x": -1})
        except ve.VeError as err:
            print("invalid input", err.code, err.data["field"])

        await link.pull("system")
        print("status", ve.d("system/status").get())
        await link.subscribe("system/tick", depth=0)
        tick = ve.d("system/tick")
        changed = asyncio.Event()

        def report(event):
            print("tick", event.old_value, "->", event.value)
            changed.set()

        stop = tick.on_changed(report)
        try:
            await ve.rpc.run("system.advance")
            await asyncio.wait_for(changed.wait(), timeout=5)
        finally:
            stop()

        await link.fetch_asset("catalog")
        print("arm6 DOF", ve.a("catalog/models/arm6/dof").get())
    finally:
        await ve.rpc.unmount()


if __name__ == "__main__":
    asyncio.run(main())
