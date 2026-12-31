// ----------------------------------------------------------------------------
// data.h — ve::Data (mutable reactive tree node)
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "object.h"
#include "schema.h"

namespace ve {

class Asset;

// --- Data ------------------------------------------------------------------
//
// children : Vector<Data*>*           flat array, true insertion order (lazy)
// indices  : Hash<SmallVector<int>>*  name → [indices into vector] (lazy)
//
// name  = real child name (no # no /)
// key   = name | name#N | #N
// path  = key/key/...  (separator VE_NODE_PATH_SEP)

class VE_API VE_EMPTY_BASES Data : public Object, public Node<Data>
{
public:
    using NodeT = Node<Data>;
    using Datas = Vector<Data*>;

    struct Ref : NodeT::RefT {
        using NodeT::RefT::RefT;

        Data* data() const { return node(); }
        Data* data(std::string_view path, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) const
        {
            return node(path, path_sep, key_sep);
        }
        Data* data(std::string_view path, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP)
        {
            return node(path, path_sep, key_sep);
        }
    };

    struct ChildEntry {
        Data*       data = nullptr;
        std::string key;
    };
    using ChildEntries = Vector<ChildEntry>;

public:
    explicit Data(const std::string& name = "");
    ~Data();

    // --- signals ---
    // Slot parameter count can be ≤ trigger parameter count.
    //   connect<S>(obs, [](string key, int count) { ... })  — full args
    //   connect<S>(obs, [](string key) { ... })             — partial args OK
    //   connect<S>(obs, []() { ... })                       — just notification
    enum DataSignal : SignalT {
        DATA_CHANGED    = 0xFFFF'0010,  // (Var new_val, Var old_val) — value changed via set()/update()
        DATA_ADDED      = 0xFFFF'0011,  // (string key, int overlap) — key of first added, overlap count (0 = single)
        DATA_REMOVED    = 0xFFFF'0012,  // (string key, int overlap) — key of removed, overlap count; clear: ("#0", count-1)
        DATA_REORDERED  = 0xFFFF'0013,  // () — direct children order changed
        DATA_ACTIVATED  = 0xFFFF'001F,  // (SignalT signal, Data* source) — bubbles up the ancestor chain
    };

    // --- value ---
    Var get() const { return value(); }

    Data* set(const Var& v);
    Data* set(Var&& v);
    using Object::trigger;
    Data* trigger();

    bool update(const Var& v);

    // --- tree navigation (derived ops inherited from Node<Data>) ---
    using NodeT::parent;
    Data* parent() const;

    // --- child ---
    Data* child(int index) const;
    Data* child(const std::string& name, int overlap = 0) const;

    int indexOf(const Data* child_d, int guess = -1) const;

    int count() const;
    int count(const std::string& name) const;

    // Takes a locked snapshot of the pointer list. Callers must keep children alive
    // while using it. Direct iterators also require a stable child list.
    Datas        children() const;
    Datas        children(int offset, int limit) const;
    Datas        children(const std::string& name) const;
    ChildEntries childEntries(int offset = 0, int limit = -1) const;

    Strings childNames() const; // unique non-empty names, insertion order

    void reserve(int child_count, int unique_name_count = -1);
    void reserve(std::pair<int, int> cap) { reserve(cap.first, cap.second); }
    std::pair<int, int> capacity() const;

    // --- child management (by name, no # no /) ---
    // index: 0 = prepend, -1 = append, negative wraps via (index + count + 1)
    bool  insert(Data* child, int index = -1);
    bool  insert(const Datas& children, int index = -1);

    Data* append(const std::string& name, int overlap = 0);
    Data* append(int overlap = 0) { return append("", overlap); }

    Data* take(Data* child);
    Data* take(int index) { return take(child(index)); }
    Data* take(const std::string& name, int overlap = 0) { return take(child(name, overlap)); }

    bool  remove(Data* child);
    bool  remove(int index) { return remove(child(index)); }
    bool  remove(const std::string& name, int overlap) { return remove(child(name, overlap)); }
    bool  remove(const std::string& name);

    // Reorder direct children in-place (emits a single DATA_REORDERED signal).
    // from/to: negative indices count from the end; to is the final index.
    // indices/keys/children: full or partial prefix; remaining children keep relative order.
    bool  reorder(int from, int to);
    bool  reorder(const Ints& indices);
    bool  reorder(const Strings& keys, char key_sep = VE_NODE_KEY_SEP);
    bool  reorder(const Datas& children);

    void  clear(bool auto_delete = true);

    // --- copy flags ---
    enum CopyFlag : int {
        COPY_INSERT  = 0x01,  // append children for keys missing here
        COPY_REMOVE  = 0x02,  // remove children whose key does not exist in other
        COPY_UPDATE  = 0x04,  // write value via update() (suppress unchanged signal) instead of set()
        COPY_REPLACE = 0x08,  // copy any source value, including null; without it only fill null targets

        COPY_DEFAULT = COPY_INSERT | COPY_REPLACE,
        COPY_STRICT  = COPY_DEFAULT | COPY_REMOVE,  // dest becomes an exact copy of other
    };

    // Sync from another node by key (name#overlap | #index):
    // 1. COPY_REMOVE missing keys; 2. recursively copy children (+ COPY_INSERT);
    // 3. write value when COPY_REPLACE or null (COPY_UPDATE suppresses no-op signal).
    void  copy(const Data* other, int copy_flags = COPY_DEFAULT, int depth = -1);

    // Populate/sync this mutable Data node from a read-only Asset subtree.
    // Follows the same CopyFlag and depth semantics as copy().
    Data* fromAsset(const Asset* src, int copy_flags = COPY_DEFAULT, int depth = -1);

    // -- key (key = name | name#N | #N; parseKey/toKey/keyIndex/isName inherited from Node<Data>) ---
    std::string keyOf(const Data* child, int guess = -1) const;

    // Single-level key access (const find-only inherited from Node<Data>; non-const ensures exists)
    using NodeT::atKey;
    Data* atKey(int index);
    Data* atKey(std::string_view name, int overlap);
    Data* atKey(std::string_view key,
                char key_sep = VE_NODE_KEY_SEP);        // ensure exists, creates if not found

    // --- path (path = key/key/...; path()/atPath() const/find() inherited from Node<Data>) ---
    using NodeT::atPath;
    Data*       atPath(std::string_view path,
                       char path_sep = VE_NODE_PATH_SEP,
                       char key_sep  = VE_NODE_KEY_SEP);        // ensure exists

    // Global root lookup hook for Node<Data>::RefT(path, path_sep, key_sep)
    static Data* globalAt(std::string_view path,
                          char path_sep = VE_NODE_PATH_SEP,
                          char key_sep  = VE_NODE_KEY_SEP);

    bool        erase(const std::string& path, bool auto_delete = true);

    // --- container interface (operator[] inherited from Node<Data>) ---

    class ChildIterator {
        Data* const* _p = nullptr;
        friend class Data;
        ChildIterator(Data* const* p) : _p(p) {}
    public:
        ChildIterator() = default;
        Data*          operator*() const { return *_p; }
        ChildIterator& operator++() { ++_p; return *this; }
        ChildIterator  operator++(int) { auto t = *this; ++_p; return t; }
        bool operator==(const ChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ChildIterator& o) const { return _p != o._p; }
    };

    class ReverseChildIterator {
        Data* const* _p = nullptr;
        friend class Data;
        ReverseChildIterator(Data* const* p) : _p(p) {}
    public:
        ReverseChildIterator() = default;
        Data*                 operator*() const { return *(_p - 1); }
        ReverseChildIterator& operator++() { --_p; return *this; }
        ReverseChildIterator  operator++(int) { auto t = *this; --_p; return t; }
        bool operator==(const ReverseChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ReverseChildIterator& o) const { return _p != o._p; }
    };

    ChildIterator        begin()  const;
    ChildIterator        end()    const;
    ReverseChildIterator rbegin() const;
    ReverseChildIterator rend()   const;

    // --- flags (reuses Entity::_flags, higher bits) ---
    enum DataFlag : int {
        WATCHING = 0x02,  // participate in signal bubbling (receive DATA_ACTIVATED from descendants)
    };

    bool isWatching() const { return flags::get(_flags, WATCHING); }
    void watch(bool on) { flags::set(_flags, WATCHING, on); }

    void watchAll(bool on, int depth = -1);
    void silentAll(bool on, int depth = -1);

    // --- activate (signal bubbling) ---
    // Emits DATA_ACTIVATED on this node, then bubbles to parent while parent->isWatching().
    // Insert/remove/clear/set call activate only when this node isWatching()
    // Value change bubbling to ancestors therefore requires watch on the node that changed unless
    // you call activate() explicitly.
    // SILENT stops emission + bubbling at that node.
    void activate(SignalT signal, Data* source = nullptr);

    // --- debug ---
    std::string dump(int depth = -1, int indent = 2, int tree = 2, bool color = false) const;

public:
    // get usage
    template<typename T> T getAs(const T& def = T{}) const { return value().to<T>(def); }

    bool        getBool(bool def = false) const;
    int         getInt(int def = -1) const;
    int64_t     getInt64(int64_t def = -1) const;
    double      getDouble(double def = 0.0) const;
    std::string getString(const std::string& def = "") const;

    // path usage (const at()/find()/sibling/first/last/prev/next inherited from Node<Data>)
    using NodeT::at;
    Data* at(int index) { return atKey(index); }
    Data* at(std::string_view name, int overlap) { return atKey(name, overlap); }
    Data* at(std::string_view path,
             char path_sep = VE_NODE_PATH_SEP,
             char key_sep  = VE_NODE_KEY_SEP) { return atPath(path, path_sep, key_sep); }

    // subpath usage
    Var get(int index) const { if (auto n = child(index)) return n->value(); return Var {}; }
    Var get(const std::string& name, int overlap) const { if (auto n = child(name, overlap)) return n->value(); return Var {}; }
    Var get(const std::string& path) const { if (auto n = find(path)) return n->value(); return Var {}; }

    template<typename T> Data* set(int index, T&& t) { at(index)->set(std::forward<T>(t)); return this; }
    template<typename T> Data* set(const std::string& name, int overlap, T&& t) { at(name, overlap)->set(std::forward<T>(t)); return this; }
    template<typename T> Data* set(const std::string& path, T&& t) { at(path)->set(std::forward<T>(t)); return this; }

    template<typename T> bool update(int index, T&& t)
    {
        if (Data* target = child(index)) {
            if (target->get() == t) return false;
            target->set(std::forward<T>(t));
            return true;
        }
        if (Var() == t) return false;
        set(index, std::forward<T>(t));
        return true;
    }
    template<typename T> bool update(const std::string& name, int overlap, T&& t)
    {
        if (Data* target = child(name, overlap)) {
            if (target->get() == t) return false;
            target->set(std::forward<T>(t));
            return true;
        }
        if (Var() == t) return false;
        set(name, overlap, std::forward<T>(t));
        return true;
    }
    template<typename T> bool update(const std::string& path, T&& t)
    {
        if (Data* target = find(path)) {
            if (target->get() == t) return false;
            target->set(std::forward<T>(t));
            return true;
        }
        if (Var() == t) return false;
        at(path)->set(std::forward<T>(t));
        return true;
    }

    // container usage
    Var::ListV toList() const
    {
        Var::ListV v;
        v.reserve(count());
        for (auto* c : *this) {
            v.push_back(c->get());
        }
        return v;
    }

    template<typename ListT> void toList(ListT& l) const
    {
        Var::ListV v = toList();
        l.reserve(v.size());
        for (const auto& item : v) {
            l.push_back(item.to<typename ListT::value_type>());
        }
    }

    Ints toInts() const { Ints is; toList(is); return is; }
    Doubles toDoubles() const { Doubles ds; toList(ds); return ds; }
    Strings toStrings() const { Strings ss; toList(ss); return ss; }

    Var::DictV toDict() const
    {
        Var::DictV v;
        for (auto* c : *this) {
            v[c->name()] = c->get();
        }
        return v;
    }

    template<typename DictT> void toDict(DictT& d)
    {
        Var::DictV v = toDict();
        d.clear();
        for (const auto& kv : v) {
            d[kv.first] = kv.second.to<typename DictT::mapped_type>();
        }
    }

    template<typename ListT> Data* fromList(const ListT& l)
    {
        int index = 0;
        for (const auto& item : l) set(index++, item);
        while (count() > index) remove(count() - 1);
        return trigger();
    }
    template<typename ListT> Data* fromList(const std::string& path, const ListT& l) { return at(path)->fromList(l); }

    template<typename DictT> Data* fromDict(const DictT& d)
    {
        for (const auto& kv : d) {
            set(kv.first, kv.second);
        }
        return trigger();
    }
    template<typename DictT> Data* fromDict(const std::string& path, const DictT& d) { return at(path)->fromDict(d); }

    // signal usage
    template<typename... Args> void onChanged(Args&&... args)   { connect<DATA_CHANGED>(std::forward<Args>(args)...); }
    template<typename... Args> void onReordered(Args&&... args) { connect<DATA_REORDERED>(std::forward<Args>(args)...); }

    template<typename... Args> void then(Args&&... args) { once<DATA_CHANGED>(std::forward<Args>(args)...); }

    // repl & convenience aliases
    Strings ls(int offset = 0, int limit = -1) const
    {
        Strings out;
        auto entries = childEntries(offset, limit);
        out.reserve(entries.size());
        for (const auto& e : entries) out.push_back(e.key);
        return out;
    }
    Strings keys(int offset = 0, int limit = -1) const { return ls(offset, limit); }
    Strings childrenNames() const { return childNames(); }

    std::string pwd() const { return path(); }
    std::string tree(int depth = -1, int indent = 2, int tr = 2, bool color = false) const
    {
        return dump(depth, indent, tr, color);
    }

    Data* cd(std::string_view p,
             char path_sep = VE_NODE_PATH_SEP,
             char key_sep  = VE_NODE_KEY_SEP) const { return Node<Data>::cd(p, path_sep, key_sep); }
    Data* up(int levels = 1) const { return levels <= 0 ? const_cast<Data*>(this) : parent(levels); }

    Data* mk(std::string_view p,
             char path_sep = VE_NODE_PATH_SEP,
             char key_sep  = VE_NODE_KEY_SEP) { return at(p, path_sep, key_sep); }
    Data* mkPath(std::string_view p,
                 char path_sep = VE_NODE_PATH_SEP,
                 char key_sep  = VE_NODE_KEY_SEP) { return at(p, path_sep, key_sep); }

    bool  rm(const std::string& p) { return erase(p); }
    bool  rm(int index) { return remove(index); }
    bool  rm(Data* child) { return remove(child); }

    Data* cp(const Data* other, int copy_flags = COPY_DEFAULT, int depth = -1)
    {
        copy(other, copy_flags, depth);
        return this;
    }

protected:
    [[nodiscard]] Var value() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

namespace data {

VE_API Data* root(); // --- global data tree accessor ---

using node::KeyPair;
using node::key;
using node::path;

}

// Returns non-null when auto_create is true (default); null only with auto_create=false and path not found.
VE_API Data* d(const std::string& path, bool auto_create = true);

using DataRef = Data::Ref;

} // namespace ve
