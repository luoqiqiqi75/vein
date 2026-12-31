// Start two servers, e.g. Python on 12199 and Node.js on 12201.
import ve from "../js/dist/index.js";
import {once} from "node:events";

const args = process.argv.slice(2).filter(arg => arg !== "--watch");
const urls = [args[0] ?? "ws://127.0.0.1:12199/ws", args[1] ?? "ws://127.0.0.1:12201/ws"];
const names = ["left", "right"];
const links = [];
try {
  for (const [i, name] of names.entries()) {
    const link = await ve.rpc.mount(name, urls[i], {subscribePaths: ["system/tick"], reconnectMs: 250});
    links.push(link);
    link.data().at("runtime/state").onChanged(e => console.log(name, e.value));
    ve.d(name + "/system/tick").onChanged(e => console.log(name, "tick", e.value));
    console.log(name, "initial tick", ve.d(name + "/system/tick").get());
  }

  // Both servers expose the same command name. Each mount calls its own connection directly.
  for (const [i, link] of links.entries()) {
    const changed = ve.d(names[i] + "/system/tick").once();
    const result = await link.call("system.advance");
    if (!result.isSuccess()) throw new Error(result.message);
    await changed;
  }
  if (process.argv.includes("--watch")) {
    console.log("Restart either server to see its subscription restored. Press Ctrl+C to exit.");
    await once(process, "SIGINT");
  }
} finally {
  for (const name of names) ve.rpc.unmount(name);
}
