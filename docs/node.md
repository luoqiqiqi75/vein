# Node (Data & Asset)

**Node** is Vein's core tree abstraction shared across C++, Python, and JavaScript. Every runtime state tree and read-only binary shard follows the same key, path, and traversal rules (validated across languages by [spec/data_conformance.json](../spec/data_conformance.json)).

Vein splits Node into two complementary forms:

| Concept | Role | Mutability | Typical Use |
| --- | --- | --- | --- |
| **Data** | Live reactive state tree | Mutable, observable | Runtime state, module config, RPC payloads, UI bindings |
| **Asset** | Flat binary tree shard | Immutable, read-only | Large static datasets, catalogs, prebuilt maps/tables, zero-copy `mmap` |

---

## Shared Node Model

Both `Data` and `Asset` implement the same tree addressing semantics:

- **Name**: Raw child label without `/` or `#`. Anonymous children have an empty name (`""`).
- **Key**: Single-level child address:
  - `name` — first child named `name` (same as `name#0`)
  - `name#N` — `N`-th child named `name` (duplicate sibling names are preserved in order)
  - `#N` — `N`-th child by positional index regardless of name
- **Path**: `/`-separated keys (`a/b#1/#0`).
- **Relative navigation**: `cd("..")`, `cd("/abs/path")`, `up()`, `sibling()`, `first()`, `last()`, `prev()`, `next()`.
- **Filesystem-style aliases**: `ls`, `cd`, `pwd`, `tree`, `up` (plus `mk`, `rm`, `cp` on `Data`) align tree manipulation with shell/file operations used in the REPL and AI skills.
- **Global accessors & Refs**:
  - `ve::d("a/b")` / `ve.d("a/b")` resolves against the global `Data` root.
  - `ve::a("mount/sub")` / `ve.a("mount/sub")` resolves against the global `Asset` mount table (longest-prefix match).
  - In C++, `DataRef` and `AssetRef` share `node()` and `node(path)`. Only `DataRef` adds `data()` and `data(path)`. A mutable `DataRef` creates missing nodes. A const `DataRef` or any `AssetRef` returns `nullptr` for a missing path.
  - `Data::normalize(path)` and `Asset::normalize(path)` use the same static `Node` method to trim leading and trailing separators and collapse repeated separators. An alternate separator is optional. For example, `Data::normalize("a.b//c#1/", '.')` returns `"a/b/c#1"`. Without the second argument, the dot stays in the node name.

---

## Data (Mutable Reactive Tree)

### Structure & Values

Each `Data` node holds:
1. **A value** (`Var` in C++, native JSON-compatible values + bytes in Python/JS): `NONE` (null), `BOOL`, `INT` (64-bit), `DOUBLE`, `STRING`, `BIN` (bytes), `LIST`, `DICT` — plus local-only `POINTER`, `CALLABLE`, and `CUSTOM` in C++.
2. **Ordered children**: Preserves exact insertion order, supports duplicate names and anonymous list-style children simultaneously, and supports in-place `reorder(...)`.

Reading missing paths (`find`, `get`, `const at`) never mutates the tree; writing (`set`, `update`, non-const `at`) ensures intermediate nodes exist.

### Observation & Signals

- **Events**: `DATA_CHANGED`, `DATA_ADDED`, `DATA_REMOVED`, `DATA_REORDERED`, and `DATA_ACTIVATED` (ancestor bubbling).
- **Bubbling & silencing**:
  - Enable `watch(true)` / `watchAll(true)` to propagate descendant changes upward as `DATA_ACTIVATED`.
  - Enable `silent(true)` / `silentAll(true)` to suppress signal emission during bulk edits.
  - In Python/JS, `batch(origin)` tags all `DataEvent` emissions within the block with an `origin` string (useful for echo suppression in sync clients).
- **Copy / Merge semantics (`copy`)**: Syncs one subtree into another using bitflags:
  - `COPY_INSERT` — create missing keys
  - `COPY_REMOVE` — delete keys absent from source
  - `COPY_REPLACE` — write the source value at every visited node, including the root. This includes null, empty strings, byte buffers, lists and dictionaries. Without this flag, only null targets are filled.
  - `COPY_UPDATE` — suppress `DATA_CHANGED` when value is unchanged
  - `COPY_DEFAULT = INSERT | REPLACE` adds missing children and preserves unmatched destination children. `COPY_STRICT = COPY_DEFAULT | REMOVE` also deletes unmatched children.

For example, copying `{"x": null, "new": []}` onto `{"x": 42, "keep": 7}` produces `{"x": null, "keep": 7, "new": []}` by default. Strict copy drops `keep`. Replacing a node's own value with null preserves its children unless removal is enabled. The same rules apply to `fromAsset` and `from_asset`.

In C++, `Var::isNull()` is true only for `NONE`. `Var::isEmpty()` also recognizes an empty string, byte buffer, list or dictionary. Neither `0` nor `false` is empty. `Data::empty()` checks the child count independently of the node's value.

For repeated named children, use `tag#1` to select the second occurrence. In a literal HTTP URL, write `/d/items/tag%231`. Pass the original path `items/tag#1` to `fetchData` or `fetch_data`. The SDK encodes each segment.

In C++, range iteration over `Data` requires a stable child list. `children()` takes a snapshot of that list under a shared lock. The pointers remain non-owning, so synchronize removal or destruction separately. See [data_semantics.py](../examples/data_semantics.py) for change notifications and the two merge modes.

### Serialization Formats

JSON and Var imports preserve the distinction between `null`, `[]` and `{}` using lazy child/name storage reservation (`reserve(0)` for an empty list, `reserve(0, 0)` for an empty dict) while keeping the node's own value null unless an explicit `_value` is provided. This preserves the container type even when empty or after its last child is removed. When copying onto a node that holds a local callable, omit `COPY_REPLACE` if the callable should survive.

`Data` converts bidirectionally with multiple formats through `schema` (`schema::fromData<F>` / `schema::toData<F>` in C++, `schema` modules in JS/Python) and a runtime format registry (`registerSchemaFormat` for plugin formats like YAML / QJson):

| Format | Key Rules |
| --- | --- |
| **JSON** (`JsonS`) | Leaf -> `Var` JSON. Non-leaf shape follows first child: named -> JSON object (optional `"_value"` if parent also holds a value; repeated sibling names export first only), anonymous -> JSON array. |
| **XML** (`XmlS`) | Attributes become `@attr` child nodes; text content becomes node value; repeated elements keep `name#N`. |
| **Markdown** (`MdS`) | Headings map to child nodes (`name` = cleaned heading, value = body text); modified titles store `_title`; skipped heading levels store `_level`. |
| **Binary** (`BinS`) | Unified flat indexed binary tree (40-byte BFS node records + string, payload, and hash pools, magic `"VEIN"`, shared identically with `Asset`), with optional GZIP compression and FNV-1a checksum. |
| **Var / Native** (`VarS`) | Converts between `Data` subtrees and nested `Var` (`ListV`/`DictV`) or native JS/Python dicts & lists. |

#### C++ Serialization Chain: `Schema -> Node -> Var -> Convert`

In C++, tree serialization and leaf value conversion compose in four layers:

```text
Schema (JsonS / XmlS / MdS / BinS)  <-->  Node (Data / Asset)  <-->  Var  <-->  Convert (parse / Convert<T>)
```

- `Schema` walks the `Node` tree and emits/parses the target document format.
- Each `Node` holds a `Var` leaf value; any custom C++ type passed to `node->set(val)` is stored as `Var::CUSTOM` with type-erased hooks bound to `Convert<T>`.
- Providing plain ADL `parse(const Abc&, std::string&)` and `parse(const std::string&, Abc&)` overloads in `Abc`'s namespace (or specializing `ve::Convert<Abc>`) lets custom structs participate directly in `schema::fromData<JsonS/XmlS/MdS/BinS>` and `Asset::fromData`, and round-trip back via `node->getAs<Abc>()`:

```cpp
namespace my {
struct Abc { int x = 0; int y = 0; };
inline bool parse(const Abc& v, std::string& out) { out = std::to_string(v.x) + "," + std::to_string(v.y); return true; }
inline bool parse(const std::string& s, Abc& out) { /* ... */ return true; }
}

node->set(my::Abc{3, 4});
std::string json = ve::schema::fromData<ve::schema::JsonS>(node);  // "3,4"
ve::schema::toData<ve::schema::JsonS>(dst, json);
my::Abc restored = dst->getAs<my::Abc>();                           // {3, 4}
```

---

## Asset (Immutable Read-Only Shard)

`Asset` is designed for large read-only trees (reference catalogs, static configs, geometry/map indices, documentation) where per-node heap allocations, locks, and accidental mutation are undesirable.

- **Unified binary slab**: Every `Asset` node is a fixed 40-byte standard-layout record with zero stored pointers, stored contiguously alongside string, payload, and open-addressed hash tables. The same binary format is readable from C++, Python, and JavaScript.
- **Zero-copy & deterministic lifetime**:
  - In C++, `Asset::open(path, /*use_mmap=*/true)` maps the file directly into memory; `Asset::Pack` is a move-only RAII owner (no `shared_ptr`).
  - Mount shards into the global mount table with `asset::mount("wiki/en", std::move(pack))` and query with `ve::a("wiki/en/intro")` or scoped `asset::with(...)` (which coordinates safely with concurrent `asset::unmount(...)`).
- **Interoperability with `Data` & `schema`**:
  - Every built-in format (`JsonS`, `XmlS`, `MdS`, `VarS`, `BinS`) overloads `fromNode(const Data* | const Asset*, ...)` (with inline `fromData` / `fromAsset` aliases) alongside `schema::fromNode<F>` and runtime `schema::schemaFromNode`, exporting any `Asset` directly without constructing a temporary `Data` tree.
  - `schema::toAsset<F>(...)` (and `schema::schemaToAsset`) parses input directly into a new immutable `Asset::Pack` (`BinS::toAsset` decodes zero-intermediate-`Data` via `Asset::fromBytes`; text formats parse and freeze).
  - `Asset::fromData(const Data*)` / `Asset::fromAsset(const Asset*)` build immutable shards; `Data::fromAsset(const Asset*)` materializes any `Asset` subtree into a mutable `Data` node with full `CopyFlag` semantics.
  - In the Terminal REPL, `asset` / `data` switches between mutable `Data` (`/> `) and read-only `Asset` (`asset:/> `) browsing (`cd`, `ls`, `get`, `schema`, plus `asset ls|mount|unmount|from|to`).

---

## C++ Details & Cross-Language Mapping

| Capability | C++ (`cpp/include/ve/core/`) | Python (`py/ve/`) | JavaScript (`js/src/`) |
| --- | --- | --- | --- |
| Reactive node | `ve::Data` (`data.h`), `ve::d()` | `Data` (`data.py`), `ve.d()` | `Data` (`data.ts`), `ve.d()` |
| Read-only shard | `ve::Asset` + `Asset::Pack` (`asset.h`), `ve::a()` | `Asset` (`asset.py`), `ve.a()` | `Asset` (`asset.ts`), `ve.a()` |
| Shared tree ops | `ve::Node<DerivedT>` CRTP mixin (`base.h`) | shared helpers (`tree_util.py`) | shared helpers (`tree_util.ts`) |
| Formats | `schema::JsonS/XmlS/MdS/BinS/VarS` (`schema.h`) | `schema.py`, `text_formats.py`, `bin_format.py` | `schema.ts`, `text-formats.ts`, `bin-format.ts` |
| Signals & scheduling | `ve::Object` thread-safe signals, per-connection `Loop*`, timers (`object.h`, `loop.h`) | callbacks + `batch()` | callbacks + `batch()` |
| Value codec | `ve::Var` + `ve::Convert<T>` / `convert::parse` (`var.h`, `convert.h`) | native Python values | native JS values |

See individual C++ headers (`data.h`, `asset.h`, `object.h`, `var.h`, `convert.h`, `schema.h`, `impl/*.h`) for C++-specific memory, concurrency, and ADL extension details.
