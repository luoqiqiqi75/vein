/**
 * Pure TypeScript Vein — Data / Asset / Command layering & cross-process sync.
 */

export {
  COPY_DEFAULT,
  COPY_INSERT,
  COPY_REMOVE,
  COPY_REPLACE,
  COPY_STRICT,
  COPY_UPDATE,
  DATA_ACTIVATED,
  DATA_ADDED,
  DATA_CHANGED,
  DATA_REMOVED,
  DATA_REORDERED,
  Data,
  KEY_SEP,
  PATH_SEP,
  batch,
  d,
  data,
  parseKey,
  splitPath,
  toKey,
  type DataEvent,
  type Listener,
  type SearchOptions,
  type Unsub,
} from "./data.js";

export { Asset, AssetMountTable, a, asset, type AssetExportOptions } from "./asset.js";

export {
  CMD_SEP,
  CommandRegistry,
  Result,
  cmd,
  command,
  registerBuiltins,
  version,
  type BatchCommandItem,
  type CommandHandler,
  type CommandMeta,
  type CommandParams,
  type CommandRegOptions,
  type RawCommandHandler,
} from "./command.js";

export {
  SchemaRegistry,
  schema,
  type BinSchemaOptions,
  type JsonSchemaOptions,
  type MdSchemaOptions,
  type SchemaFormat,
  type XmlSchemaOptions,
} from "./schema.js";

export {
  NodeClient,
  connect,
  mount,
  unmount,
  type AsyncCallOptions,
  type ChildrenOptions,
  type ConnectOptions,
  type HttpRequestOptions,
  type PushOptions,
  type ReorderSpec,
  type RequestOptions,
  type RpcRunOptions,
  type SocketAdapter,
  type SubscribeOptions,
  type SubscribeTarget,
} from "./rpc.js";

import { Asset, a, asset } from "./asset.js";
import { cmd, command, registerBuiltins, Result, version, type CommandParams } from "./command.js";
import { Data, type SearchOptions, batch, d, data } from "./data.js";
import { schema } from "./schema.js";
import * as rpc from "./rpc.js";
export { rpc };
import { NodeClient, connect, mount, unmount } from "./rpc.js";

export function search(
  pattern: string,
  options: SearchOptions & { root?: string } = {}
): string[] {
  const { root, ...rest } = options;
  const start = root ? d(root, false) : data.root();
  return start ? start.search(pattern, rest) : [];
}

const ve = {
  d,
  a,
  data,
  asset,
  Data,
  Asset,
  rpc,
  NodeClient,
  cmd,
  command,
  registerBuiltins,
  version,
  schema,
  Result,
  batch,
  search,
  connect,
  mount,
  unmount,
  // REPL-style top-level shortcuts
  get: <T = unknown>(path: string = "", defaultValue?: T) => data.root().get<T>(path, defaultValue),
  set: (path: string, value: unknown) => data.root().set(path, value),
  mk: (path: string) => data.root().at(path),
  mkPath: (path: string) => data.root().at(path),
  rm: (path: string) => data.root().erase(path),
  ls: (path: string = "") => d(path, false)?.ls() ?? [],
  tree: (path: string = "", depth: number = -1) => d(path, false)?.dump(depth) ?? "",
  run: <T = unknown>(key: string, params?: CommandParams) => cmd.run<T>(key, params),
};

if (typeof window !== "undefined" && !("ve" in window)) {
  (window as unknown as Record<string, unknown>).ve = ve;
}

export default ve;
