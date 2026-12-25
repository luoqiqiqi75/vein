// Use ordinary JS objects and a callback. No local VE tree.
import * as veservice from "../js/dist/veservice.js";

const wsUrl = process.argv[2] ?? "ws://127.0.0.1:12199/ws";
const httpUrl = process.argv[3] ?? "http://127.0.0.1:12199";

const http = await veservice.connect(httpUrl);
try {
  console.log("status", await http.get("system/status"));
  const reply = await http.command("job.compute", {x: 21});
  console.log("result", reply.result);
} finally {
  http.close();
}

const client = await veservice.connect(wsUrl);
try {
  const update = Promise.withResolvers();
  const stop = await client.subscribe("system/tick", (path, value) => {
    update.resolve({path, value});
  }, {depth: 0});
  try {
    await client.command("system.advance");
    const {path, value} = await update.promise;
    console.log(path, value);
  } finally {
    await stop();
  }
} finally {
  client.close();
}
