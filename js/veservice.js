/*!
MIT License

Copyright (c) 2023-present Thilo and contributors

Permission is hereby granted, free of charge, to any person
obtaining a copy of this software and associated documentation
files (the "Software"), to deal in the Software without
restriction, including without limitation the rights to use,
copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following
conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
*/
;(function (page) {
  "use strict";
  if (page.veservice) return;

  // Client API
  /**
   * @typedef {object} SocketAdapter
   * @property {(text: string) => void} send
   * @property {() => void} close
   * @property {(fn: () => void) => void} onOpen
   * @property {(fn: (text: string) => void) => void} onMessage
   * @property {(fn: () => void) => void} onClose
   * @property {(fn: (err: unknown) => void) => void} onError
   *
   * @typedef {{socketFactory?: (url: string) => SocketAdapter, timeoutMs?: number}} ServiceOptions
   * @typedef {{depth?: number, immediate?: boolean, once?: boolean}} SubscribeOptions
   * @typedef {{waitAsyncResult?: boolean, onAccepted?: () => void}} SendOptions
   * @typedef {Record<string, unknown>} Envelope
   * @typedef {(path: string, data: unknown) => void} Listener
   */

  /** @param {string} url @returns {SocketAdapter} */
  function createWebSocketAdapter(url) {
    const WS = globalThis.WebSocket;
    if (!WS) throw new Error("Global WebSocket not available; provide a custom socketFactory");
    const ws = new WS(url);
    return {
      send: (text) => ws.send(text),
      close: () => ws.close(),
      onOpen: (fn) => {
        ws.addEventListener("open", () => fn());
      },
      onMessage: (fn) => {
        ws.addEventListener("message", (ev) => {
          fn(typeof ev.data === "string" ? ev.data : String(ev.data));
        });
      },
      onClose: (fn) => {
        ws.addEventListener("close", () => fn());
      },
      onError: (fn) => {
        ws.addEventListener("error", (ev) => fn(ev));
      },
    };
  }

  /** @param {string} path */
  function pathOf(path) {
    return path.split("/").filter(Boolean).join("/");
  }

  /** @param {Envelope} reply @returns {any} */
  function unwrap(reply) {
    if (reply.code !== 0) throw new Error(String(reply.message ?? "Operation failed"));
    return reply.data;
  }

  /** A connection to /ve or WebSocket. No state tree or command discovery. */
  class VeClient {
    /** @type {Listener | undefined} */
    onEvent;
    /** @type {((sent: number, received: number) => void) | undefined} */
    onTraffic;
    /** @type {((error: Error) => void) | undefined} */
    onDisconnect;
    /** @type {SocketAdapter | null} */
    #socket = null;
    #socketFactory;
    #connected = false;
    #closed = false;
    #nextId = 1;
    /** @type {Promise<this> | undefined} */
    #opening;
    #abort = new AbortController();
    /** @type {Map<string, {handlers: Set<Listener>, once: boolean, depth: number}>} */
    #callbacks = new Map();
    /** @type {Map<number, SendOptions & {
     *   resolve: (reply: Envelope) => void,
     *   reject: (reason: Error) => void,
     *   timer: ReturnType<typeof setTimeout>
     * }>} */
    #pending = new Map();

    /** @param {string} url @param {ServiceOptions} [options] */
    constructor(url, options = {}) {
      /** @readonly */
      this.url = url;
      /** @readonly */
      this.httpOnly = /^https?:\/\//.test(url);
      this.timeoutMs = options.timeoutMs ?? 15000;
      this.#socketFactory = options.socketFactory ?? createWebSocketAdapter;
    }

    get connected() { return this.#connected; }

    /** @returns {Promise<this>} */
    connect() {
      if (this.#closed) return Promise.reject(new Error("Closed"));
      if (this.#connected) return Promise.resolve(this);
      if (this.#opening) return this.#opening;
      if (this.httpOnly) {
        this.#connected = true;
        return Promise.resolve(this);
      }
      this.#opening = new Promise((resolve, reject) => {
        const socket = this.#socketFactory(this.url);
        this.#socket = socket;
        const timer = setTimeout(() => {
          reject(new Error("Connection timeout"));
          this.close();
        }, this.timeoutMs);
        /** @param {Error} err */
        const failed = (err) => {
          clearTimeout(timer);
          reject(err);
          this.#disconnect(err);
        };
        socket.onOpen(() => {
          clearTimeout(timer);
          if (this.#closed) return;
          this.#connected = true;
          resolve(this);
        });
        socket.onError((err) => {
          failed(err instanceof Error ? err : new Error("WebSocket error"));
          socket.close();
        });
        socket.onClose(() => failed(new Error("Disconnected")));
        socket.onMessage((text) => {
          if (this.#closed) return;
          /** @type {Envelope} */
          let msg;
          try { msg = JSON.parse(text); } catch { return; }
          if (!msg || typeof msg !== "object") return;
          this.onTraffic?.(0, new TextEncoder().encode(text).length);
          if (msg.event === "data.changed") {
            const path = pathOf(String(msg.path ?? ""));
            this.onEvent?.(path, msg.data);
            const entry = this.#callbacks.get(path);
            if (entry?.once) this.#callbacks.delete(path);
            if (entry) for (const cb of entry.handlers) cb(path, msg.data);
            return;
          }
          const id = msg.id;
          if (typeof id !== "number") return;
          const pending = this.#pending.get(id);
          if (!pending || !("code" in msg)) return;
          if (msg.accepted === true) {
            pending.onAccepted?.();
            if (pending.waitAsyncResult) return;
          }
          clearTimeout(pending.timer);
          this.#pending.delete(id);
          pending.resolve(msg);
        });
      });
      return this.#opening;
    }

    /** @param {Error} error */
    #disconnect(error) {
      if (this.#closed) return;
      this.#closed = true;
      this.#connected = false;
      this.#abort.abort();
      for (const entry of this.#pending.values()) {
        clearTimeout(entry.timer);
        entry.reject(error);
      }
      this.#pending.clear();
      this.#callbacks.clear();
      this.onDisconnect?.(error);
    }

    close() {
      this.#disconnect(new Error("Closed"));
      this.#socket?.close();
      this.#socket = null;
    }

    /** @param {Envelope} message @param {SendOptions} [options] @returns {Promise<Envelope>} */
    async send(message, options = {}) {
      if (!this.connected) await this.connect();
      const id = this.#nextId++;
      const body = JSON.stringify({ ...message, id });
      const size = new TextEncoder().encode(body).length;
      if (this.httpOnly) {
        const response = await fetch(this.url.replace(/\/+$/, "") + "/ve", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body,
          signal: AbortSignal.any([this.#abort.signal, AbortSignal.timeout(this.timeoutMs)]),
        });
        if (!response.ok) throw new Error("HTTP " + response.status + " /ve");
        const raw = await response.text();
        this.onTraffic?.(size, new TextEncoder().encode(raw).length);
        const reply = JSON.parse(raw);
        if (reply.accepted) options.onAccepted?.();
        return reply;
      }
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          this.#pending.delete(id);
          reject(new Error("Request timeout"));
        }, this.timeoutMs);
        this.#pending.set(id, {resolve, reject, timer, ...options});
        try {
          if (!this.#socket) throw new Error("Disconnected");
          this.#socket.send(body);
          this.onTraffic?.(size, 0);
        } catch (error) {
          clearTimeout(timer);
          this.#pending.delete(id);
          reject(error);
        }
      });
    }

    /** @param {string} op @param {Envelope} [params] @returns {Promise<any>} */
    async op(op, params = {}) {
      return unwrap(await this.send({op, params}));
    }

    /** @param {string} [path] @param {unknown} [defaultValue] @returns {Promise<unknown>} */
    async get(path = "", defaultValue = null) {
      const reply = await this.send({op: "get", params: {path: pathOf(path)}});
      if (reply.code === -3) return defaultValue;
      return unwrap(reply)?.value ?? defaultValue;
    }

    /** @param {string} path @param {unknown} value */
    async set(path, value) {
      await this.op("set", {path: pathOf(path), value});
    }

    /** @param {string} [path] @param {number} [depth] @returns {Promise<unknown>} */
    async pull(path = "", depth = -1) {
      return (await this.op("pull", {path: pathOf(path), depth}))?.tree;
    }

    /** @param {string} path @param {unknown} tree @param {Envelope} [options] */
    async push(path, tree, options = {}) {
      await this.op("push", {...options, path: pathOf(path), tree});
    }

    /** @param {string} [path] @param {Envelope} [options] @returns {Promise<Envelope[]>} */
    async children(path = "", options = {}) {
      return (await this.op("children", {...options, path: pathOf(path)}))?.children ?? [];
    }

    /** @param {string} [path] @returns {Promise<Envelope>} */
    async meta(path = "") {
      return this.op("meta", {path: pathOf(path)});
    }

    /** @param {string} path */
    async erase(path) {
      await this.op("erase", {path: pathOf(path)});
    }

    /** @param {string} path @param {Envelope} spec @returns {Promise<Envelope>} */
    async reorder(path, spec) {
      return this.op("reorder", {...spec, path: pathOf(path)});
    }

    /** @param {string} path */
    async trigger(path) {
      await this.op("trigger", {path: pathOf(path)});
    }

    /** @returns {Promise<Envelope[]>} */
    async commands() {
      return (await this.op("commands"))?.commands ?? [];
    }

    /** @param {string} name @returns {Promise<Envelope>} */
    async describe(name) {
      return this.op("describe", {name});
    }

    /** @param {string} name @param {Envelope} [params] @returns {Promise<unknown>} */
    async command(name, params = {}) {
      return unwrap(await this.send({cmd: name, params}));
    }

    /** @param {Envelope[]} items @returns {Promise<unknown[]>} */
    async batch(items) {
      return unwrap(await this.send({batch: items})) ?? [];
    }

    /** @param {string} path @param {Listener} callback @param {SubscribeOptions} [options] @returns {Promise<() => Promise<void>>} */
    async subscribe(path, callback, options = {}) {
      if (this.httpOnly) throw new Error("Subscriptions require a streaming transport");
      const key = pathOf(path);
      const {depth = -1, once = false, immediate = false} = options;
      const existing = this.#callbacks.get(key);
      if (existing && (existing.depth !== depth || existing.once !== once)) {
        throw new Error("Subscriptions on a path must share depth and once");
      }
      const entry = existing ?? {handlers: new Set(), depth, once};
      entry.handlers.add(callback);
      this.#callbacks.set(key, entry);
      try {
        if (!existing) {
          const initial = await this.op("subscribe", {path: key, depth, once, immediate});
          if (immediate) callback(key, initial);
        } else if (immediate) callback(key, await this.pull(key, depth));
      } catch (error) {
        entry.handlers.delete(callback);
        if (!entry.handlers.size) this.#callbacks.delete(key);
        throw error;
      }
      return async () => {
        entry.handlers.delete(callback);
        if (!entry.handlers.size && this.#callbacks.get(key) === entry) await this.unsubscribe(key);
      };
    }

    /** @param {string} path */
    async unsubscribe(path) {
      this.#callbacks.delete(pathOf(path));
      if (this.connected) await this.op("unsubscribe", {path: pathOf(path)});
    }
  }

  /** @param {string} url @param {ServiceOptions} [options] */
  function connect(url, options = {}) {
    return new VeClient(url, options).connect();
  }

  // Browser entry
  page.veservice = { VeClient, connect };
  if (typeof page.veServiceCallback === "function") {
    const url = page._ve_ws_url || "ws://127.0.0.1:12100";
    page.veService = new VeClient(url);
    page.veService.connect()
      .then(client => page.veServiceCallback(client))
      .catch(error => console.error("veservice", error));
  }
})(globalThis);
