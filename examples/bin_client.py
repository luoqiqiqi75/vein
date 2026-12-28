"""Run with the pure-stdlib veservice package and ve_example_server --bin."""
from veservice import VeClient

with VeClient("msgpack://127.0.0.1:11000", timeout=3) as client:
    print("status", client.get("system/status"))
    print("computed", client.command("job.compute", [21]))
    # send() preserves the entire reply, including structured errors.
    reply = client.send({"cmd": "job.compute", "params": {"x": -1}})
    print("error", reply["code"], reply["message"], reply["data"])
