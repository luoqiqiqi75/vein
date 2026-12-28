/** Node-only entry. Browser imports never load node:http or ws. */
import ve from "./index.js";
import { attachTo, serve } from "./transport/node.js";

export * from "./index.js";
export {
  attachTo,
  serve,
  type AttachOptions,
  type AttachedService,
  type RunningServer,
  type ServerOptions,
} from "./transport/node.js";
export { SyncHub } from "./sync.js";

export default { ...ve, serve, attachTo };
