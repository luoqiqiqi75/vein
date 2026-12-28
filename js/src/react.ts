/**
 * Fine-grained React 18/19 hooks for VE Data, Asset, and Command.
 *
 * Uses useSyncExternalStore + Promise microtask coalescing:
 *  - Multiple synchronous mutations within one turn coalesce into a single re-render
 *    via `Promise.resolve().then(...)` with zero custom batch hooks.
 *  - Updating a single leaf node re-renders ONLY components reading that leaf.
 */

import { useCallback, useRef, useSyncExternalStore } from "react";
import { Asset, a, asset } from "./asset.js";
import { type CommandMeta, _listCommandMeta, cmd } from "./command.js";
import {
  DATA_ADDED,
  DATA_CHANGED,
  DATA_REMOVED,
  DATA_REORDERED,
  Data,
  d,
  splitPath,
} from "./data.js";

const pendingNotifies = new Set<() => void>();
let flushScheduled = false;

function scheduleFlush(): void {
  if (flushScheduled) return;
  flushScheduled = true;
  Promise.resolve().then(() => {
    flushScheduled = false;
    const fns = [...pendingNotifies];
    pendingNotifies.clear();
    for (const fn of fns) {
      try {
        fn();
      } catch (err) {
        console.error("ve react flush error", err);
      }
    }
  });
}

function createCoalescedNotify(onStoreChange: () => void): {
  notify: () => void;
  cancel: () => void;
} {
  let disposed = false;
  const run = () => {
    if (!disposed) onStoreChange();
  };
  return {
    notify() {
      if (disposed) return;
      pendingNotifies.add(run);
      scheduleFlush();
    },
    cancel() {
      disposed = true;
      pendingNotifies.delete(run);
    },
  };
}

function useDataTarget(target: string | Data | null): Data | null {
  const read = useCallback(() => typeof target === "string" ? d(target, false) : target, [target]);
  const subscribe = useCallback((notify: () => void) => {
    if (typeof target !== "string") return () => {};
    // Follow existing ancestors so creating, detaching or reordering a path rebinds the hook.
    const parts = splitPath(target);
    const stops: Array<() => void> = [];
    const clear = () => stops.splice(0).forEach(stop => stop());
    const bind = () => {
      clear();
      let parent = d();
      for (const part of parts) {
        const node = parent;
        const child = node.find(part);
        const refresh = () => {
          if (node.find(part) === child) return;
          bind();
          notify();
        };
        stops.push(node.onAdded(refresh), node.onRemoved(refresh), node.onReordered(refresh));
        if (!child) break;
        parent = child;
      }
    };
    bind();
    return clear;
  }, [target]);
  return useSyncExternalStore(subscribe, read, read);
}

/**
 * Subscribe ONLY to a single Data node's value (DATA_CHANGED).
 * Sibling or child mutations do NOT re-render this component.
 */
export function useData<T = unknown>(target: string | Data | null, defaultValue?: T): T {
  const node = useDataTarget(target);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      const { notify, cancel } = createCoalescedNotify(onStoreChange);
      const unsub = node.on(DATA_CHANGED, notify);
      return () => {
        cancel();
        unsub();
      };
    },
    [node]
  );
  const getSnapshot = useCallback(() => {
    if (!node) return defaultValue as T;
    const v = node.get<T>();
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [node, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe ONLY to direct child structural mutations (DATA_ADDED / DATA_REMOVED / DATA_REORDERED).
 * Leaf value updates inside children do NOT re-render this list component.
 */
export function useChildren(
  target: string | Data | null
): Array<{ key: string; data: Data }> {
  const node = useDataTarget(target);
  const cacheRef = useRef<{
    node: Data | null;
    version: number;
    list: Array<{ key: string; data: Data }>;
  }>({
    node: null,
    version: -1,
    list: [],
  });
  const versionRef = useRef(0);

  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      const { notify, cancel } = createCoalescedNotify(onStoreChange);
      const onMutate = () => {
        versionRef.current += 1;
        notify();
      };
      const u1 = node.on(DATA_ADDED, onMutate);
      const u2 = node.on(DATA_REMOVED, onMutate);
      const u3 = node.on(DATA_REORDERED, onMutate);
      if (cacheRef.current.node === node) {
        const live = node.childEntries();
        const prev = cacheRef.current.list;
        if (
          live.length !== prev.length ||
          live.some((e, i) => e.data !== prev[i].data || e.key !== prev[i].key)
        ) {
          versionRef.current += 1;
          cacheRef.current = { node, version: versionRef.current, list: live };
          onStoreChange();
        }
      }
      return () => {
        cancel();
        u1();
        u2();
        u3();
      };
    },
    [node]
  );

  const getSnapshot = useCallback(() => {
    if (cacheRef.current.node !== node || cacheRef.current.version !== versionRef.current) {
      cacheRef.current = {
        node,
        version: versionRef.current,
        list: node?.childEntries() ?? [],
      };
    }
    return cacheRef.current.list;
  }, [node]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Explicitly subscribe to activation on a node (defaults to `depth = 0`, single-node `watch(true)`
 * rather than subtree-wide `watchAll`, avoiding accidental whole-tree watching).
 * Pass a positive `depth` (e.g. `depth = 1`) only when bounded subtree bubbling is intentionally required.
 */
export function useWatch(target: string | Data | null, depth: number = 0): number {
  const node = useDataTarget(target);
  const revRef = useRef(0);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      if (depth === 0) node.watch(true);
      else node.watchAll(true, depth);
      const { notify, cancel } = createCoalescedNotify(() => {
        revRef.current += 1;
        onStoreChange();
      });
      const unsub = node.onActivated((ev) => {
        if (depth !== 0 && ev.signal === DATA_ADDED) {
          let dist = 1;
          let p = ev.source;
          while (p && p !== node) {
            dist++;
            p = p.parent()!;
          }
          if (depth < 0 || dist <= depth) {
            const childDepth = depth < 0 ? -1 : depth - dist;
            const count = ev.overlap > 0 ? ev.overlap + 1 : 1;
            if (count > 1 && ev.index >= 0) {
              for (let i = 0; i < count; i++) {
                ev.source.child(ev.index + i)?.watchAll(true, childDepth);
              }
            } else if (ev.value instanceof Data) {
              ev.value.watchAll(true, childDepth);
            }
          }
        }
        notify();
      });
      return () => {
        cancel();
        unsub();
      };
    },
    [node, depth]
  );
  const getSnapshot = useCallback(() => revRef.current, []);
  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Read-only Asset lookup. Zero per-node subscription overhead;
 * updates ONLY if the mount table mounts/unmounts a shard.
 */
export function useAsset<T = unknown>(target: string | Asset | null, defaultValue?: T): T {
  const subscribe = useCallback((onStoreChange: () => void) => {
    if (typeof target !== "string") return () => {};
    return asset.onChange(() => onStoreChange());
  }, [target]);
  const getSnapshot = useCallback(() => {
    const node = typeof target === "string" ? a(target) : target;
    const v = node ? node.get<T>() : null;
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [target, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe to the live Command registry (local + remote CRUD).
 */
export function useCommands(prefix: string = ""): CommandMeta[] {
  const cacheRef = useRef<{ prefix: string; version: number; list: CommandMeta[] }>({
    prefix: "",
    version: -1,
    list: [],
  });
  const versionRef = useRef(0);

  const subscribe = useCallback((onStoreChange: () => void) => {
    const { notify, cancel } = createCoalescedNotify(onStoreChange);
    const unsub = cmd.onChange(() => {
      versionRef.current += 1;
      notify();
    });
    if (cacheRef.current.version >= 0) {
      const pfx = cacheRef.current.prefix;
      const all = _listCommandMeta(cmd);
      const live = pfx ? all.filter((m) => m.name.startsWith(pfx)) : all;
      const prev = cacheRef.current.list;
      if (
        live.length !== prev.length ||
        live.some((m, i) => m.name !== prev[i].name || m.description !== prev[i].description || m.origin !== prev[i].origin)
      ) {
        versionRef.current += 1;
        cacheRef.current = { prefix: pfx, version: versionRef.current, list: live };
        onStoreChange();
      }
    }
    return () => {
      cancel();
      unsub();
    };
  }, []);

  const getSnapshot = useCallback(() => {
    if (cacheRef.current.prefix !== prefix || cacheRef.current.version !== versionRef.current) {
      const all = _listCommandMeta(cmd);
      cacheRef.current = {
        prefix,
        version: versionRef.current,
        list: prefix ? all.filter((m) => m.name.startsWith(prefix)) : all,
      };
    }
    return cacheRef.current.list;
  }, [prefix]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}
