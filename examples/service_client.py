"""Plain Python values over HTTP and WebSocket. No local VE tree."""
import asyncio
import sys
import veservice


async def watch(ws_url):
    async with veservice.AsyncVeClient(ws_url) as client:
        updates = asyncio.Queue()
        stop = await client.subscribe(
            "system/tick", lambda path, value: updates.put_nowait((path, value)), depth=0
        )
        try:
            await client.command("system.advance")
            path, value = await asyncio.wait_for(updates.get(), timeout=5)
            print(path, value)
        finally:
            await stop()


if __name__ == "__main__":
    ws_url = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:12199/ws"
    http_url = sys.argv[2] if len(sys.argv) > 2 else "http://127.0.0.1:12199"

    # Existing synchronous code can use the blocking client.
    with veservice.VeClient(http_url) as client:
        print("status", client.get("system/status"))
        reply = client.command("job.compute", {"x": 21})
        print("result", reply["result"])

    asyncio.run(watch(ws_url))
