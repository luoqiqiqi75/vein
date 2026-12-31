"""Native Data, Command and Asset in one Python process. No server needed."""
import asyncio
import ve


async def main():
    tick = ve.d("system/tick")
    tick.set(0)
    stop = tick.on_changed(lambda event: print("tick", event.old_value, "->", event.value))

    @ve.cmd.reg("job.compute")
    def compute(x: int) -> dict:
        return {"result": x * 2}

    result = await ve.cmd.run("job.compute", x=21)
    tick.set(result["result"])
    stop()

    catalog = ve.Asset.from_native({"models": {"arm6": {"dof": 6}}})
    ve.asset.mount("catalog", catalog)
    print("arm6 DOF", ve.a("catalog/models/arm6/dof").get())


if __name__ == "__main__":
    asyncio.run(main())
