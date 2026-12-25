// Native Data, Command and Asset in one JS process. No server needed.
import ve from "../js/dist/index.js";

const tick = ve.d("system/tick");
tick.set(0);
const stop = tick.onChanged(event => console.log("tick", event.oldValue, "->", event.value));

ve.cmd.reg("job.compute", ({x}) => ({result: x * 2}));
const result = await ve.cmd.run("job.compute", {x: 21});
if (!result.isSuccess()) throw new Error(result.message);
tick.set(result.data.result);
stop();

const catalog = ve.Asset.fromNative({models: {arm6: {dof: 6}}});
ve.asset.mount("catalog", catalog);
console.log("arm6 DOF", ve.a("catalog/models/arm6/dof").get());
