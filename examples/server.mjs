// npm ci --prefix js && npm run build --prefix js
// Then run node examples/server.mjs and any example client.
import ve from "../js/dist/node.js";

ve.d("system/status").set("running");
ve.d("system/tick").set(0);
ve.asset.mount("catalog", ve.Asset.fromNative({models: {arm6: {dof: 6}}}));
ve.cmd.reg("job.compute", ({x}) => ({result: x * 2}));
ve.cmd.reg("system.advance", () => {
  const tick = ve.d("system/tick");
  tick.set(tick.get() + 1);
  return {tick: tick.get()};
});

const server = await ve.serve({
  port: Number(process.argv[2] ?? 12199),
  origins: ["http://127.0.0.1:8000", "http://localhost:8000"],
});
console.log("Listening on", server.httpUrl, server.wsUrl);
process.once("SIGINT", () => server.close());
process.once("SIGTERM", () => server.close());
