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
   * @typedef {{socketFactory?: (url: string) => SocketAdapter, timeoutMs?: number, signal?: AbortSignal}} ServiceOptions
   * @typedef {{timeoutMs?: number, signal?: AbortSignal}} RequestOptions
   * @typedef {{depth?: number, format?: string, timeoutMs?: number, signal?: AbortSignal}} PullOptions
   * @typedef {{flags?: number, insert?: boolean, replace?: boolean, remove?: boolean, update?: boolean, timeoutMs?: number, signal?: AbortSignal}} PushOptions
   * @typedef {{offset?: number, limit?: number, value?: boolean, meta?: boolean, timeoutMs?: number, signal?: AbortSignal}} ChildrenOptions
   * @typedef {{depth?: number, immediate?: boolean, once?: boolean, timeoutMs?: number, signal?: AbortSignal}} SubscribeOptions
   * @typedef {{waitAsyncResult?: boolean, onAccepted?: () => void, timeoutMs?: number, signal?: AbortSignal}} SendOptions
   * @typedef {{async?: boolean, waitAsyncResult?: boolean, onAccepted?: () => void, timeoutMs?: number, signal?: AbortSignal}} AsyncSendOptions
   * @typedef {Record<string, unknown>} Envelope
   * @typedef {(path: string, data: unknown) => void} Listener
   */

  /** @param {number} code @param {string} [message] @param {unknown} [data] @returns {Error & { code: number, data?: unknown }} */
  function failReply(code, message, data = undefined) {
    /** @type {Error & { code: number, data?: unknown }} */
    const err = Object.assign(new Error(message || ("Operation failed (" + code + ")")), { code });
    if (data !== undefined) err.data = data;
    return err;
  }

  /** @param {AbortSignal | undefined} signal @returns {Error} */
  function abortError(signal) {
    const reason = signal?.reason;
    return reason instanceof Error ? reason : new Error(reason ? String(reason) : "Aborted");
  }

  /**
   * Combine optional AbortSignals and a timeout without relying on AbortSignal.any/timeout (Chromium 116+).
   * @param {number} timeoutMs
   * @param {...(AbortSignal | undefined)} signals
   * @returns {{ signal: AbortSignal, timedOut: () => boolean, cleanup: () => void }}
   */
  function createRequestSignal(timeoutMs, ...signals) {
    const controller = new AbortController();
    let isTimeout = false;
    /** @type {Array<[AbortSignal, () => void]>} */
    const attached = [];
    /** @param {unknown} reason */
    const abortWith = (reason) => {
      if (!controller.signal.aborted) controller.abort(reason);
    };
    for (const sig of signals) {
      if (!sig) continue;
      if (sig.aborted) {
        abortWith(abortError(sig));
        return { signal: controller.signal, timedOut: () => false, cleanup: () => {} };
      }
      const onAbort = () => abortWith(abortError(sig));
      sig.addEventListener("abort", onAbort, { once: true });
      attached.push([sig, onAbort]);
    }
    const timer = timeoutMs > 0 && Number.isFinite(timeoutMs)
      ? setTimeout(() => {
          isTimeout = true;
          abortWith(new Error("Request timeout"));
        }, timeoutMs)
      : null;
    const cleanup = () => {
      if (timer !== null) clearTimeout(timer);
      for (const [sig, onAbort] of attached) sig.removeEventListener("abort", onAbort);
      attached.length = 0;
    };
    return { signal: controller.signal, timedOut: () => isTimeout, cleanup };
  }

  /**
   * @template T
   * @param {Promise<T>} promise
   * @param {number} timeoutMs
   * @param {AbortSignal | undefined} signal
   * @returns {Promise<T>}
   */
  function raceWithSignal(promise, timeoutMs, signal) {
    if (!signal && !(timeoutMs > 0 && Number.isFinite(timeoutMs))) return promise;
    return new Promise((resolve, reject) => {
      const req = createRequestSignal(timeoutMs, signal);
      const onAbort = () => {
        req.cleanup();
        reject(req.timedOut() ? new Error("Connection timeout") : abortError(signal));
      };
      if (req.signal.aborted) {
        onAbort();
        return;
      }
      req.signal.addEventListener("abort", onAbort, { once: true });
      promise.then(
        (val) => { req.cleanup(); resolve(val); },
        (err) => { req.cleanup(); reject(err); },
      );
    });
  }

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
    const code = reply.code;
    if (typeof code !== "number") throw failReply(-1, String(reply.message ?? "Invalid reply code"), reply.data);
    if (code < 0) throw failReply(code, String(reply.message ?? ("Operation failed (" + code + ")")), reply.data);
    return reply.data;
  }

  /** A connection to /ve or WebSocket. No state tree or command discovery. */
  class VeClient {
    static unwrap = unwrap;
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
    /** @type {((err: Error) => void) | null} */
    #abortOpening = null;
    #abort = new AbortController();
    /** @type {Map<string, {handlers: Set<Listener>, once: boolean, depth: number}>} */
    #callbacks = new Map();
    /** @type {Map<string, string>} Canonical event path -> requested subscription key. */
    #aliases = new Map();
    /** @type {Map<number, {
     *   waitAsyncResult?: boolean,
     *   onAccepted?: () => void,
     *   resolve: (reply: Envelope) => void,
     *   reject: (reason: Error) => void,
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

    /** @param {RequestOptions} [options] @returns {Promise<this>} */
    connect(options = {}) {
      if (this.#closed) return Promise.reject(new Error("Closed"));
      if (options.signal?.aborted) return Promise.reject(abortError(options.signal));
      if (this.#connected) return Promise.resolve(this);
      const timeoutMs = options.timeoutMs ?? this.timeoutMs;
      if (this.#opening) {
        return (options.signal || options.timeoutMs !== undefined)
          ? raceWithSignal(this.#opening, timeoutMs, options.signal)
          : this.#opening;
      }
      if (this.httpOnly) {
        this.#connected = true;
        return Promise.resolve(this);
      }
      /** @type {Promise<this>} */
      const opening = new Promise((resolve, reject) => {
        let settled = false;
        const socket = this.#socketFactory(this.url);
        this.#socket = socket;
        /** @type {(() => void) | null} */
        let onSignalAbort = null;
        /** @type {ReturnType<typeof setTimeout> | null} */
        let timer = null;
        const cleanupConnect = () => {
          if (timer !== null) {
            clearTimeout(timer);
            timer = null;
          }
          if (options.signal && onSignalAbort) {
            options.signal.removeEventListener("abort", onSignalAbort);
            onSignalAbort = null;
          }
          if (this.#abortOpening === failOpening) this.#abortOpening = null;
        };
        /** @param {Error} err */
        const failOpening = (err) => {
          cleanupConnect();
          if (!settled) {
            settled = true;
            reject(err);
          }
        };
        /** @param {Error} err */
        const failed = (err) => {
          failOpening(err);
          this.#disconnect(err);
        };
        this.#abortOpening = failOpening;
        if (timeoutMs > 0 && Number.isFinite(timeoutMs)) {
          timer = setTimeout(() => {
            if (settled) return;
            failed(new Error("Connection timeout"));
            socket.close();
          }, timeoutMs);
        }
        if (options.signal) {
          onSignalAbort = () => {
            failed(abortError(options.signal));
            socket.close();
          };
          if (options.signal.aborted) {
            onSignalAbort();
            return;
          }
          options.signal.addEventListener("abort", onSignalAbort, { once: true });
        }
        socket.onOpen(() => {
          cleanupConnect();
          if (this.#closed || settled) return;
          settled = true;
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
            const key = this.#aliases.get(path) ?? path;
            const entry = this.#callbacks.get(key);
            if (entry?.once) {
              this.#callbacks.delete(key);
              this.#aliases.delete(path);
            }
            if (entry) {
              for (const cb of [...entry.handlers]) {
                try {
                  cb(path, msg.data);
                } catch (err) {
                  console.error("veservice listener error", err);
                }
              }
            }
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
          pending.resolve(msg);
        });
      });
      this.#opening = opening;
      return opening;
    }

    /** @param {Error} error */
    #disconnect(error) {
      if (this.#closed) return;
      this.#closed = true;
      this.#connected = false;
      this.#abortOpening?.(error);
      this.#abort.abort();
      for (const entry of [...this.#pending.values()]) {
        entry.reject(error);
      }
      this.#pending.clear();
      this.#callbacks.clear();
      this.#aliases.clear();
      this.onDisconnect?.(error);
    }

    close() {
      this.#disconnect(new Error("Closed"));
      this.#socket?.close();
      this.#socket = null;
    }

    /** @param {Envelope} message @param {SendOptions} [options] @returns {Promise<Envelope>} */
    send(message, options = {}) {
      return this.#send(message, options);
    }

    /**
     * @param {Envelope} message
     * @param {SendOptions} [options]
     * @param {((reply: Envelope) => void)} [onReply]
     * @returns {Promise<Envelope>}
     */
    async #send(message, options = {}, onReply = undefined) {
      if (options.signal?.aborted) throw abortError(options.signal);
      const timeoutMs = options.timeoutMs ?? this.timeoutMs;
      if (!this.connected) await this.connect({ timeoutMs, signal: options.signal });
      if (options.signal?.aborted) throw abortError(options.signal);
      const id = this.#nextId++;
      const body = JSON.stringify({ ...message, id });
      const size = new TextEncoder().encode(body).length;
      if (this.httpOnly) {
        const req = createRequestSignal(timeoutMs, this.#abort.signal, options.signal);
        try {
          const response = await fetch(this.url.replace(/\/+$/, "") + "/ve", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body,
            signal: req.signal,
          });
          if (!response.ok) throw new Error("HTTP " + response.status + " /ve");
          const raw = await response.text();
          this.onTraffic?.(size, new TextEncoder().encode(raw).length);
          const reply = JSON.parse(raw);
          if (reply.accepted) options.onAccepted?.();
          onReply?.(reply);
          return reply;
        } catch (error) {
          if (req.timedOut()) throw new Error("Request timeout");
          if (options.signal?.aborted) throw abortError(options.signal);
          throw error;
        } finally {
          req.cleanup();
        }
      }
      return new Promise((resolve, reject) => {
        if (options.signal?.aborted) {
          reject(abortError(options.signal));
          return;
        }
        let settled = false;
        /** @type {ReturnType<typeof setTimeout> | null} */
        let timer = null;
        const onAbort = options.signal ? () => fail(abortError(options.signal)) : null;
        const cleanup = () => {
          if (timer !== null) clearTimeout(timer);
          if (options.signal && onAbort) options.signal.removeEventListener("abort", onAbort);
        };
        /** @param {Error} err */
        const fail = (err) => {
          if (settled) return;
          settled = true;
          cleanup();
          this.#pending.delete(id);
          reject(err);
        };
        /** @param {Envelope} reply */
        const succeed = (reply) => {
          if (settled) return;
          settled = true;
          cleanup();
          this.#pending.delete(id);
          onReply?.(reply);
          resolve(reply);
        };
        if (options.signal && onAbort) {
          options.signal.addEventListener("abort", onAbort, { once: true });
        }
        if (timeoutMs > 0 && Number.isFinite(timeoutMs)) {
          timer = setTimeout(() => fail(new Error("Request timeout")), timeoutMs);
        }
        this.#pending.set(id, {
          resolve: succeed,
          reject: fail,
          waitAsyncResult: options.waitAsyncResult,
          onAccepted: options.onAccepted,
        });
        try {
          if (!this.#socket) throw new Error("Disconnected");
          this.#socket.send(body);
          this.onTraffic?.(size, 0);
        } catch (error) {
          fail(error instanceof Error ? error : new Error(String(error)));
        }
      });
    }

    /** @param {string} op @param {Envelope} [params] @param {SendOptions} [options] @returns {Promise<any>} */
    async op(op, params = {}, options = {}) {
      return unwrap(await this.send({op, params}, options));
    }

    /**
     * @template [T=unknown]
     * @param {string} [path]
     * @param {T} [defaultValue]
     * @param {RequestOptions} [options]
     * @returns {Promise<T>}
     */
    async get(path = "", defaultValue = undefined, options = {}) {
      const reply = await this.send({op: "get", params: {path: pathOf(path)}}, options);
      if (reply.code === -3 && defaultValue !== undefined) return defaultValue;
      const val = unwrap(reply)?.value;
      return /** @type {T} */ ((val === null || val === undefined)
        ? (defaultValue !== undefined ? defaultValue : null)
        : val);
    }

    /** @param {string} path @param {unknown} value @param {RequestOptions} [options] */
    async set(path, value, options = {}) {
      await this.op("set", {path: pathOf(path), value}, options);
    }

    /** @param {string} [path] @param {number | PullOptions} [options] @returns {Promise<any>} */
    async pull(path = "", options = {}) {
      const opts = typeof options === "number" ? { depth: options } : options;
      const { depth = -1, format, timeoutMs, signal } = opts;
      /** @type {Envelope} */
      const params = { path: pathOf(path), depth };
      if (format) params.format = format;
      const data = await this.op("pull", params, { timeoutMs, signal });
      return format ? data : (data?.tree ?? null);
    }

    /** @param {string} path @param {unknown} tree @param {PushOptions} [options] */
    async push(path, tree, options = {}) {
      const { timeoutMs, signal, ...pushOpts } = options;
      await this.op("push", { ...pushOpts, path: pathOf(path), tree }, { timeoutMs, signal });
    }

    /** @param {string} [path] @param {ChildrenOptions} [options] @returns {Promise<Array<{key: string, value?: unknown, type?: string, count?: number}>>} */
    async children(path = "", options = {}) {
      const { timeoutMs, signal, ...childOpts } = options;
      return (await this.op("children", { ...childOpts, path: pathOf(path) }, { timeoutMs, signal }))?.children ?? [];
    }

    /** @param {string} [path] @param {RequestOptions} [options] @returns {Promise<{type: string, count: number} | null>} */
    async meta(path = "", options = {}) {
      const reply = await this.send({ op: "meta", params: { path: pathOf(path) } }, options);
      if (reply.code === -3) return null;
      return unwrap(reply) ?? null;
    }

    /** @param {string} path @param {RequestOptions} [options] @returns {Promise<boolean>} */
    async erase(path, options = {}) {
      const reply = await this.send({ op: "erase", params: { path: pathOf(path) } }, options);
      if (reply.code === -3) return false;
      unwrap(reply);
      return true;
    }

    /** @param {string} path @param {Envelope} spec @param {RequestOptions} [options] @returns {Promise<Envelope>} */
    async reorder(path, spec, options = {}) {
      return this.op("reorder", { ...spec, path: pathOf(path) }, options);
    }

    /** @param {string} [path] @param {RequestOptions} [options] @returns {Promise<boolean>} */
    async trigger(path = "", options = {}) {
      const reply = await this.send({ op: "trigger", params: { path: pathOf(path) } }, options);
      if (reply.code === -3) return false;
      unwrap(reply);
      return true;
    }

    /** @param {RequestOptions} [options] @returns {Promise<Array<{name: string, help?: string}>>} */
    async commands(options = {}) {
      const list = (await this.op("commands", {}, options))?.commands;
      return Array.isArray(list) ? list : [];
    }

    /** @param {string} name @param {RequestOptions} [options] @returns {Promise<Envelope | null>} */
    async describe(name, options = {}) {
      const reply = await this.send({ op: "describe", params: { name } }, options);
      if (reply.code === -3) return null;
      return unwrap(reply) ?? null;
    }

    /** @param {string} name @param {unknown} [params] @param {AsyncSendOptions} [options] @returns {Promise<unknown>} */
    async command(name, params = {}, options = {}) {
      const { async: isAsync, ...sendOpts } = options;
      /** @type {Envelope} */
      const msg = { cmd: name, params: params === undefined ? {} : params };
      if (isAsync) msg.async = true;
      return unwrap(await this.send(msg, sendOpts));
    }

    /** @param {Envelope[]} items @param {AsyncSendOptions} [options] @returns {Promise<unknown[]>} */
    async batch(items, options = {}) {
      const { async: isAsync, ...sendOpts } = options;
      /** @type {Envelope} */
      const msg = { batch: items };
      if (isAsync) msg.async = true;
      return unwrap(await this.send(msg, sendOpts)) ?? [];
    }

    /** @param {string} path @param {Listener} callback @param {SubscribeOptions} [options] @returns {Promise<() => Promise<void>>} */
    async subscribe(path, callback, options = {}) {
      if (this.httpOnly) throw new Error("Subscriptions require a streaming transport");
      const key = pathOf(path);
      const {depth = -1, once = false, immediate = false, timeoutMs, signal} = options;
      const reqOpts = {timeoutMs, signal};
      const existing = this.#callbacks.get(key);
      if (existing && (existing.depth !== depth || existing.once !== once)) {
        throw new Error("Subscriptions on a path must share depth and once");
      }
      const entry = existing ?? {handlers: new Set(), depth, once};
      entry.handlers.add(callback);
      this.#callbacks.set(key, entry);
      try {
        if (!existing) {
          const reply = await this.#send(
            {op: "subscribe", params: {path: key, depth, once, immediate}},
            reqOpts,
            (rep) => {
              if (rep.code !== 0) return;
              for (const [canonical, requested] of this.#aliases) {
                if (requested === key || canonical === key) this.#aliases.delete(canonical);
              }
              if (typeof rep.path === "string") this.#aliases.set(pathOf(rep.path), key);
            },
          );
          const initial = unwrap(reply);
          if (immediate) callback(String(reply.path ?? key), initial);
        } else if (immediate) {
          const pulled = await this.pull(key, {depth, ...reqOpts});
          let canonical = key;
          for (const [c, r] of this.#aliases) {
            if (r === key) { canonical = c; break; }
          }
          callback(canonical, pulled);
        }
      } catch (error) {
        entry.handlers.delete(callback);
        if (!entry.handlers.size && this.#callbacks.get(key) === entry) this.#callbacks.delete(key);
        throw error;
      }
      return async () => {
        entry.handlers.delete(callback);
        if (!entry.handlers.size && this.#callbacks.get(key) === entry) await this.unsubscribe(key);
      };
    }

    /** @param {string} path @param {RequestOptions} [options] */
    async unsubscribe(path, options = {}) {
      const reqKey = pathOf(path);
      const key = this.#aliases.get(reqKey) ?? reqKey;
      this.#callbacks.delete(key);
      for (const [canonical, requested] of this.#aliases) {
        if (requested === key || canonical === reqKey) this.#aliases.delete(canonical);
      }
      if (this.connected) {
        const reply = await this.#send(
          {op: "unsubscribe", params: {path: reqKey}},
          options,
          (rep) => {
            if (rep.code !== 0) return;
            for (const [canonical, requested] of this.#aliases) {
              if (requested === key || canonical === reqKey) this.#aliases.delete(canonical);
            }
          },
        );
        if (reply.code !== -3) unwrap(reply);
      }
    }
  }

  /** @param {string} url @param {ServiceOptions} [options] */
  function connect(url, options = {}) {
    return new VeClient(url, options).connect({ timeoutMs: options.timeoutMs, signal: options.signal });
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
