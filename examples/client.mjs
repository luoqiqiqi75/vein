// Mirror a remote path and use discovered commands through the native VE runtime.
import ve from "../js/dist/index.js";

const wsUrl = process.argv[2] ?? "ws://127.0.0.1:12199/ws";
const httpUrl = process.argv[3] ?? "http://127.0.0.1:12199";
const link = await ve.rpc.connect(wsUrl, {httpUrl, reconnect: false});
try {
  await link.pull("system");
  console.log("status", ve.d("system/status").get());
  await link.subscribe("system/tick", {depth: 0});
  const tick = ve.d("system/tick");
  const changed = tick.once();
  const result = await ve.cmd.run("system.advance");
  if (!result.isSuccess()) throw new Error(result.message);
  const event = await changed;
  console.log("tick", event.oldValue, "->", event.value);

  await link.fetchAsset("catalog");
  console.log("arm6 DOF", ve.a("catalog/models/arm6/dof").get());
} finally {
  ve.rpc.unmount();
}
