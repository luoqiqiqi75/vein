# Vein (VersatileEngine / VE) Engineering Principles

> This document captures high-level architectural principles and engineering discipline for contributors and agents working on this repository. Keep it timeless and principle-driven; inspect current headers, tests, and documentation for concrete APIs and wire formats.

## Architecture & Core Identity

- **Single reactive tree as source of truth**: Expose configuration and runtime state through one observable, ordered tree rather than scattered private state and ad-hoc glue.
- **Glue layer, not a business framework**: Translate cleanly at boundaries instead of replacing host frameworks or domain ecosystems.
- **Clear top-level separation**: Keep state representation and command execution distinct, and keep mutable reactive trees separate from immutable read-only shards (different performance, mutability, and lifetime trade-offs).
- **One model across runtimes and transports**: Align semantics across languages and transports while respecting each language's native idioms instead of forcing C++-specific mechanisms everywhere.
- **Runtime-first observability**: Systems should be inspectable and controllable live without requiring heavyweight editors or external toolchains.

## Layering & Boundaries

- **Pure, portable core**: Keep the C++17 core headless, host-framework-free, and exception-free for domain errors (signal failures through structured return values).
- **Strict dependency direction**: Core must never depend on service, transport, CLI, or adapter concerns. Isolate OS-specific code in the platform layer and framework integrations in adapters.
- **Metadata is non-intrusive**: Command instructions and schemas exist for discovery, documentation, AI tool descriptions, and CLI parsing—never as mandatory runtime gates inside core command execution.
- **Strict external standards compliance**: Every external-facing surface—schemas exposed to AI and tool hosts, HTTP semantics, wire envelopes, POSIX-style CLI syntax, and cross-language contracts—must strictly conform to its governing standard and documented specification. Always verify against external standards before changing behavior; never introduce non-standard extensions, ad-hoc wrappers, or spec-violating shortcuts to fix a bug.
- **Separate data schemas from CLI metadata**: Keep command input/output schemas pure standard JSON Schema, place CLI and presentation metadata outside the schema object, and model multi-operation commands as subcommand trees instead of generic untyped argument bags. Structured JSON input covers complex or nested payloads.
- **Clean protocol boundaries**: Keep CLI token parsing strictly at the interactive terminal boundary. Network and programmatic command calls pass structured named objects or positional arrays directly without legacy wrapper conventions.

## Data-Driven Discipline

- **Tree semantics**: Preserve child insertion order; treat duplicate sibling names and anonymous children as first-class; allow a node to hold both a value and children.
- **Read vs. write**: Reads are observational and must never mutate or auto-create structure; writes create missing paths as needed. Prefer bounded reads over full-tree dumps.
- **No shadow state**: Store configuration and runtime state on the tree rather than duplicating them into parallel stats structs, redundant getters, or bespoke state callbacks.

## Root-Cause Fixes & Minimalism

- **Fix at the source without breaking contracts**: Diagnose root causes globally and repair the broken contract in place while checking external standards and docs first. Do not work around flaws by adding parallel wrapper functions, extra constructor/helper parameters, per-caller local patches, or spec-violating shortcuts.
- **Reuse and fix in place—never duplicate**: Never reinvent or copy-rewrite existing internal layers or methods to work around gaps in them. When an existing abstraction is incomplete or inconsistent, raise the gap explicitly and repair the underlying layer in place so higher layers stay thin delegators.
- **Dogfood or don't ship**: Only retain abstractions backed by real consumers. Delete dead fields, unused fallbacks, and obsolete compatibility shims promptly.
- **Zero concept bloat**: Reuse core primitives and standard language types instead of inventing thin wrapper classes or redundant typedefs.

## Concurrency & Runtime Hygiene

- **No speculative locks**: Never introduce synchronization primitives where there is no genuine concurrent access.
- **No polling or surprise timers**: Strictly forbid polling loops—including sleep-based wait, retry, or backpressure loops—and unrequested background timers or heartbeats. Always drive progress through event-loop callbacks, completion hooks, or condition notifications, and follow underlying transport defaults unless explicitly configured.

## C++ Hygiene

- **No defensive null checks on guaranteed non-null invariants**: Do not add redundant null checks for internal nodes, contexts, or owned objects that are guaranteed non-null by construction or invariant.
- **Minimalist style**: Rely on shared project headers instead of repeating standard library includes; follow C++ naming strictly (`PascalCase` types, `camelCase` functions/methods, `snake_case` for all variables—members, parameters, and locals—with optional leading `_` on private class fields, `UPPER_SNAKE_CASE` constants/macros); avoid single-line wrapper helpers; keep core comments free of references to external host frameworks.
- **Consistent naming**: Use `ve` / `VE` for code, configuration, and build artifacts, reserving `Vein` for the project and package namespace.

## Collaboration & Verification

- **Contract-first modular delegation**: Structure multi-module work around Vein's Data tree, Command, and Factory boundaries. The coordinator owns module decomposition, inter-module contracts, architectural review, and cross-module verification; module engineers work independently within strictly isolated module directories without crossing boundaries.
- **State context clearly**: When proposing fixes or pointing out issues, explain the full architectural context and trade-offs concisely so reviewers never have to reverse-engineer intent.
- **Verify thoroughly**: Build and run all affected test suites before concluding work, and exercise real end-to-end entry points for interactive, protocol, or schema changes instead of relying solely on isolated unit tests.
