/** Node-only entry. Browser imports never load node:http or ws. */
import ve from "./index.js";
import { serve } from "./transport/node.js";

export * from "./index.js";
export { serve, type RunningServer, type ServerOptions } from "./transport/node.js";
export { SyncHub } from "./sync.js";

export default { ...ve, serve };
