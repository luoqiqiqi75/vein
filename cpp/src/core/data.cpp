// data.cpp — ve::Data
#include "ve/core/data.h"
#include "ve/core/log.h"

#include <algorithm>
#include <shared_mutex>

namespace ve {

// ============================================================================
// Data::Private
// ============================================================================

struct Data::Private
{
    using SharedLock = std::shared_lock<std::shared_mutex>;
    using UniqueLock = std::unique_lock<std::shared_mutex>;
    using Indices    = Hash<SmallVector<int>>;

    Data*                     parent = nullptr;
    mutable std::shared_mutex children_mtx;
    std::atomic<int>          child_count{0};
    Vector<Data*>*            children = nullptr;  // all children, true insertion order
    Indices*                  indices  = nullptr;  // name → [global indices in children]
    Var                       value;

    Vector<Data*>* ensureChildren()
    {
        if (!children) {
            children = new Vector<Data*>();
        }
        return children;
    }

    Indices* ensureIndices()
    {
        ensureChildren();
        if (!indices) {
            indices = new Indices();
        }
        return indices;
    }

    int indexOfLocked(const Data* child_data, int guess) const
    {
        if (!children) return -1;
        const int sz = children->sizeAsInt();
        if (guess >= 0 && guess < sz && children->at(guess) == child_data) return guess;

        if (!child_data->name().empty()) {
            if (indices) {
                if (const auto* iv = indices->ptr(child_data->name()); iv) {
                    for (const int i : *iv)
                        if (children->value(i, nullptr) == child_data) return i;
                }
            }
            return -1;
        }

        // anonymous: linear scan — use guess for bidirectional expansion
        if (guess >= 0 && guess < sz) {
            for (int d = 1; d < sz; ++d) {
                const int lo = guess - d;
                const int hi = guess + d;
                if (lo >= 0 && children->at(lo) == child_data) return lo;
                if (hi < sz && children->at(hi) == child_data) return hi;
                if (lo < 0 && hi >= sz) break;
            }
        } else {
            for (int i = 0; i < sz; ++i)
                if (children->at(i) == child_data) return i;
        }
        return -1;
    }

    std::string keyOfLocked(const Data* child_data, int guess) const
    {
        const int gi = indexOfLocked(child_data, guess);
        if (gi < 0) return "";
        const auto& nm = child_data->name();
        if (nm.empty()) return Data::toKey("", gi);
        const auto* iv = indices ? indices->ptr(nm) : nullptr;
        if (!iv || iv->sizeAsInt() <= 1) return nm;
        auto it = std::lower_bound(iv->begin(), iv->end(), gi);
        return Data::toKey(nm, static_cast<int>(it - iv->begin()));
    }

    // shift every recorded index that is >= 'from' by 'delta'
    void shiftLocked(int from, int delta)
    {
        if (!indices) return;
        for (auto& [_, ivec] : *indices)
            for (auto& idx : ivec)
                if (idx >= from) idx += delta;
    }

    void rebuildIndicesLocked()
    {
        if (!indices) return;
        for (auto& [_, ivec] : *indices) {
            ivec.clear();
        }
        if (!children) return;
        const int sz = children->sizeAsInt();
        for (int i = 0; i < sz; ++i) {
            const auto& nm = (*children)[i]->name();
            if (!nm.empty()) (*indices)[nm].push_back(i);
        }
    }

    int resolveKeyIndexLocked(std::string_view key, char key_sep) const
    {
        if (!children) return -1;
        std::string_view nm;
        int idx = 0;
        if (!Data::parseKey(key, nm, idx, key_sep)) return -1;
        const int sz = children->sizeAsInt();
        if (nm.empty()) {
            if (idx < 0) idx += sz;
            return (idx >= 0 && idx < sz) ? idx : -1;
        }
        if (idx < 0 || !indices) return -1;
        const auto* iv = indices->ptr(std::string(nm));
        if (!iv || idx >= iv->sizeAsInt()) return -1;
        return (*iv)[idx];
    }

    bool applyOrderLocked(const Ints& picked)
    {
        if (!children) return false;
        const int sz = children->sizeAsInt();
        if (sz <= 1 || picked.empty()) return false;

        Vector<uint8_t> used(static_cast<size_t>(sz), 0);
        Datas next;
        next.reserve(static_cast<size_t>(sz));
        for (int idx : picked) {
            if (idx < 0) idx += sz;
            if (idx < 0 || idx >= sz || used[idx]) continue;
            used[idx] = 1;
            next.push_back((*children)[idx]);
        }
        if (next.empty()) return false;
        for (int i = 0; i < sz; ++i) {
            if (!used[i]) next.push_back((*children)[i]);
        }
        bool changed = false;
        for (int i = 0; i < sz; ++i) {
            if (next[i] != (*children)[i]) { changed = true; break; }
        }
        if (!changed) return false;
        *children = std::move(next);
        rebuildIndicesLocked();
        return true;
    }

    void destroyAll()
    {
        Vector<Data*>* ch  = nullptr;
        Indices*       idx = nullptr;
        {
            UniqueLock lk(children_mtx);
            ch = children;
            idx = indices;
            children = nullptr;
            indices = nullptr;
            child_count.store(0, std::memory_order_release);
        }
        if (ch) {
            for (const auto* c : *ch)
                if (c) { c->_p->parent = nullptr; delete c; }
            delete ch;
        }
        delete idx;
    }
};

// Verify Node<Data> CRTP mixin adds zero bytes via EBO.
static_assert(sizeof(Data) == sizeof(Object) + sizeof(std::unique_ptr<void*>),
              "ve::Node<Data> must have zero-byte EBO overhead");

// ============================================================================
// Data — construction / static
// ============================================================================

Data::Data(const std::string& name) : Object(name), _p(std::make_unique<Private>()) {}
Data::~Data() { _p->destroyAll(); }

// ============================================================================
// Data — value (set / update)
// ============================================================================

Data* Data::set(const Var& v)
{
    Var old = _p->value.exchangeConcurrent(Var(v));
    trigger<DATA_CHANGED>(v, std::move(old));
    if (isWatching()) activate(DATA_CHANGED, this);
    return this;
}

Data* Data::set(Var&& v)
{
    const bool notify = !isSilent() && hasConnection(DATA_CHANGED);
    Var cur;
    if (notify) cur = v;
    Var old = _p->value.exchangeConcurrent(std::move(v));
    if (notify) trigger(DATA_CHANGED, Var(Var::ListV{std::move(cur), std::move(old)}));
    if (isWatching()) activate(DATA_CHANGED, this);
    return this;
}

bool Data::update(const Var& v)
{
    Var old(v);
    if (!_p->value.updateConcurrent(old)) return false;
    trigger<DATA_CHANGED>(v, std::move(old));
    if (isWatching()) activate(DATA_CHANGED, this);
    return true;
}

// ============================================================================
// Data — tree navigation
// ============================================================================

Data* Data::parent() const { return _p->parent; }

// ============================================================================
// Data — child access
// ============================================================================

Data* Data::child(int index) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return nullptr;
    const int sz = _p->children->sizeAsInt();
    if (index < 0) index += sz;
    if (index < 0 || index >= sz) return nullptr;
    return _p->children->at(index);
}

Data* Data::child(const std::string& name, int overlap) const
{
    if (name.empty()) return child(overlap);
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || !_p->indices || overlap < 0) return nullptr;
    if (const auto* iv = _p->indices->ptr(name); iv) {
        return _p->children->value((*iv).value(overlap, -1), nullptr);
    }
    return nullptr;
}

int Data::indexOf(const Data* child_d, int guess) const
{
    if (!child_d) return -1;
    Private::SharedLock lk(_p->children_mtx);
    return _p->indexOfLocked(child_d, guess);
}

int Data::count() const
{
    return _p->child_count.load(std::memory_order_acquire);
}

int Data::count(const std::string& name) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return 0;
    if (name.empty()) {
        if (!_p->indices) return _p->children->sizeAsInt();
        int n = 0;
        for (const auto* c : *_p->children) {
            if (c && c->name().empty()) ++n;
        }
        return n;
    }
    if (!_p->indices) return 0;
    if (const auto* iv = _p->indices->ptr(name)) return iv->sizeAsInt();
    return 0;
}

Vector<Data*> Data::children() const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return {};
    return *_p->children;
}

Vector<Data*> Data::children(int offset, int limit) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || limit == 0) return {};
    const auto& datas = *_p->children;
    const int total = datas.sizeAsInt();
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    Vector<Data*> out;
    out.reserve(static_cast<size_t>(end - offset));
    for (int i = offset; i < end; ++i) out.push_back(datas.at(i));
    return out;
}

Vector<Data*> Data::children(const std::string& name) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return {};
    if (name.empty()) {
        if (!_p->indices) return *_p->children;
        Vector<Data*> out;
        for (auto* c : *_p->children) {
            if (c && c->name().empty()) out.push_back(c);
        }
        return out;
    }
    if (!_p->indices) return {};
    Vector<Data*> out;
    if (const auto* iv = _p->indices->ptr(name); iv) {
        out.reserve(iv->size());
        for (const int i : *iv)
            out.push_back(_p->children->value(i, nullptr));
    }
    return out;
}

Data::ChildEntries Data::childEntries(int offset, int limit) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || limit == 0) return {};
    const auto& datas = *_p->children;
    const int total = datas.sizeAsInt();
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    ChildEntries out;
    out.reserve(static_cast<size_t>(end - offset));
    for (int i = offset; i < end; ++i) {
        Data* c = datas.at(i);
        out.push_back({c, c ? _p->keyOfLocked(c, i) : std::string()});
    }
    return out;
}

Strings Data::childNames() const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || !_p->indices) return {};
    Strings out;
    Hash<char> seen;
    seen.reserve(_p->indices->size());
    for (const auto* n : *_p->children) {
        auto& nm = n->name();
        if (!nm.empty() && !seen.count(nm)) {
            seen[nm] = 0;
            out.push_back(nm);
        }
    }
    return out;
}

// Lazily allocate child storage: child_count >= 0 allocates children,
// unique_name_count >= 0 also allocates indices; both < 0 is a no-op.
void Data::reserve(int child_count, int unique_name_count)
{
    if (child_count < 0 && unique_name_count < 0) return;
    Private::UniqueLock lk(_p->children_mtx);
    auto* datas = _p->ensureChildren();
    if (child_count > 0) datas->reserve(static_cast<size_t>(child_count));
    if (unique_name_count >= 0) {
        auto* idx = _p->ensureIndices();
        if (unique_name_count > 0) idx->reserve(static_cast<size_t>(unique_name_count));
    }
}

// A strict copy rebuilds the container type from the source. clear() keeps it.
void Data::releaseEmptyStorage()
{
    Private::UniqueLock lk(_p->children_mtx);
    if (_p->children && _p->children->empty()) {
        delete std::exchange(_p->indices, nullptr);
        delete std::exchange(_p->children, nullptr);
    }
}

// Returns {children capacity, indices bucket_count}; -1 means not yet lazily allocated.
std::pair<int, int> Data::capacity() const
{
    Private::SharedLock lk(_p->children_mtx);
    return {
        _p->children ? static_cast<int>(_p->children->capacity()) : -1,
        _p->indices  ? static_cast<int>(_p->indices->bucket_count()) : -1,
    };
}

// ============================================================================
// Data — child management
// ============================================================================

bool Data::insert(Data* child, int index)
{
    if (!child) {
        veLogE << "<ve.data> insert null child to " << path();
        return false;
    }
    if (child == this || (!child->empty() && child->isAncestorOf(this))) {
        veLogE << "<ve.data> insert would create a cycle on " << path();
        return false;
    }
    Data* old_parent = child->parent();
    {
        const int cur_sz = count() - (old_parent == this ? 1 : 0);
        int resolved = index < 0 ? index + cur_sz + 1 : index;
        if (resolved < 0 || resolved > cur_sz) {
            veLogE << "<ve.data> insert index " << resolved << " out of range [0," << cur_sz << "] on " << path();
            return false;
        }
    }
    if (old_parent) {
        veLogW << "<ve.data> insert child with parent " << child->path() << " to " << path();
        old_parent->take(child);
    }

    std::string key;
    {
        Private::UniqueLock lk(_p->children_mtx);
        const int sz = _p->children ? _p->children->sizeAsInt() : 0;

        // resolve negative index: -1 → append, -2 → before last, ...
        if (index < 0) index += sz + 1;
        if (index < 0 || index > sz) {
            veLogE << "<ve.data> insert index " << index << " out of range [0," << sz << "] on " << path();
            return false;
        }

        auto* datas = _p->ensureChildren();
        auto& nm = child->name();
        int oi = -1; // overlap index within same-name group (-1 = sole)

        if (index == sz) {
            // append — fast path, no shift needed
            datas->push_back(child);
            if (!nm.empty()) {
                auto& iv = (*_p->ensureIndices())[nm];
                iv.push_back(sz);
                if (iv.sizeAsInt() > 1) oi = iv.sizeAsInt() - 1;
            }
        } else {
            // insert at position — shift existing indices
            _p->shiftLocked(index, +1);
            datas->insert(datas->begin() + index, child);
            if (!nm.empty()) {
                auto& iv = (*_p->ensureIndices())[nm];
                auto it = std::lower_bound(iv.begin(), iv.end(), index);
                oi = static_cast<int>(it - iv.begin());
                iv.insert(it, index);
                if (iv.sizeAsInt() <= 1) oi = -1;
            }
        }
        child->_p->parent = this;
        _p->child_count.store(datas->sizeAsInt(), std::memory_order_release);

        // build key (index already known — no indexOf needed)
        key = toKey(nm, nm.empty() ? index : oi);
    }

    trigger<DATA_ADDED>(key, 0);
    if (isWatching()) activate(DATA_ADDED, this);
    return true;
}

bool Data::insert(const Datas& children, int index)
{
    if (children.empty()) return true;

    int owned_here = 0;
    for (auto* c : children) {
        if (!c) {
            veLogE << "<ve.data> batch insert contains null child to " << path();
            return false;
        }
        if (c == this || (!c->empty() && c->isAncestorOf(this))) {
            veLogE << "<ve.data> batch insert would create a cycle on " << path();
            return false;
        }
        if (c->parent() == this) ++owned_here;
    }
    {
        const int cur_sz = count() - owned_here;
        int resolved = index < 0 ? index + cur_sz + 1 : index;
        if (resolved < 0 || resolved > cur_sz) {
            veLogE << "<ve.data> batch insert index " << resolved << " out of range [0," << cur_sz << "] on " << path();
            return false;
        }
    }

    // detach from existing parents (before locking, take() will lock)
    for (auto* c : children) {
        if (c->parent()) {
            veLogW << "<ve.data> batch insert child with parent " << c->path() << " to " << path();
            c->parent()->take(c);
        }
    }

    std::string firstKey;
    int batch = 0;
    {
        Private::UniqueLock lk(_p->children_mtx);
        const int sz = _p->children ? _p->children->sizeAsInt() : 0;
        batch = static_cast<int>(children.size());

        // resolve negative index
        if (index < 0) index += sz + 1;
        if (index < 0 || index > sz) {
            veLogE << "<ve.data> batch insert index " << index << " out of range [0," << sz << "] on " << path();
            return false;
        }

        // Guard against duplicate pointers in batch (all detached children have parent == nullptr).
        for (auto* c : children) {
            if (c->_p->parent == this) {
                for (auto* r : children) if (r->_p->parent == this) r->_p->parent = nullptr;
                veLogE << "<ve.data> batch insert contains duplicate child to " << path();
                return false;
            }
            c->_p->parent = this;
        }

        auto* datas = _p->ensureChildren();

        // shift existing indices >= pos by batch size (once!)
        if (index < sz) _p->shiftLocked(index, +batch);

        // bulk-insert into flat vector
        datas->insert(datas->begin() + index, children.begin(), children.end());

        // update indices for each child in the batch
        int firstOI = -1; // overlap index for first child
        for (int i = 0; i < batch; ++i) {
            auto* c  = children[i];
            int   gi = index + i;
            if (!c->name().empty()) {
                auto& iv = (*_p->ensureIndices())[c->name()];
                auto  it = std::lower_bound(iv.begin(), iv.end(), gi);
                if (i == 0) firstOI = static_cast<int>(it - iv.begin());
                iv.insert(it, gi);
                if (i == 0 && iv.sizeAsInt() <= 1) firstOI = -1;
            }
        }
        _p->child_count.store(datas->sizeAsInt(), std::memory_order_release);

        // build firstKey (index already known)
        auto& nm = children[0]->name();
        firstKey = toKey(nm, nm.empty() ? index : firstOI);
    }

    trigger<DATA_ADDED>(firstKey, batch - 1);
    if (isWatching()) activate(DATA_ADDED, this);
    return true;
}

Data* Data::append(const std::string& name, int overlap)
{
    if (overlap < 0) return nullptr;
    if (overlap == 0) {
        auto* c = new Data(name);
        insert(c);          // insert(child, -1) → append
        return c;
    }
    // batch: create 1 + overlap nodes, single batch insert
    Datas batch;
    batch.reserve(1 + overlap);
    for (int i = 0; i <= overlap; ++i)
        batch.push_back(new Data(name));
    insert(batch);            // batch insert at end (-1)
    return batch.front();
}

Data* Data::take(Data* child)
{
    if (!child) return nullptr;

    std::string key;
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children) return nullptr;

        auto& nm = child->name();
        int pos = -1;
        int oi  = -1; // overlap index (-1 = sole)

        if (nm.empty()) {
            // anonymous: linear scan (only way without extra indexing)
            for (int i = 0; i < _p->children->sizeAsInt(); ++i) {
                if (_p->children->at(i) == child) { pos = i; break; }
            }
        } else if (_p->indices) {
            // named: one-pass → find pos + overlap index + erase from indices
            auto it = _p->indices->find(nm);
            if (it != _p->indices->end()) {
                auto& ivec = it->second;
                for (uint32_t j = 0; j < ivec.size(); ++j) {
                    if (_p->children->value(ivec[j], nullptr) == child) {
                        pos = ivec[j];
                        if (ivec.sizeAsInt() > 1) oi = static_cast<int>(j);
                        ivec.erase(j);
                        break;
                    }
                }
                if (ivec.empty()) _p->indices->erase(it);
            }
        }

        if (pos < 0) return nullptr;

        // build key before removal (pos/oi already known)
        key = nm.empty() ? toKey("", pos) : toKey(nm, oi);

        // remove from flat vector + shift remaining indices
        _p->children->erase(_p->children->begin() + pos);
        _p->shiftLocked(pos, -1);

        child->_p->parent = nullptr;
        _p->child_count.store(_p->children->sizeAsInt(), std::memory_order_release);
    }

    trigger<DATA_REMOVED>(key, 0);
    if (isWatching()) activate(DATA_REMOVED, this);
    return child;
}

bool Data::remove(Data* child)
{
    if (auto* n = take(child)) { delete n; return true; }
    return false;
}

bool Data::remove(const std::string& name)
{
    if (name.empty()) return remove(last());
    bool removed = false;
    while (const auto* n = take(name)) {
        delete n;
        removed = true;
    }
    return removed;
}

bool Data::reorder(int from, int to)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children) return false;
        auto& v = *_p->children;
        const int sz = v.sizeAsInt();
        if (sz <= 1) return false;
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (from < 0 || from >= sz || to < 0 || to >= sz || from == to) return false;

        if (from < to) {
            std::rotate(v.begin() + from, v.begin() + from + 1, v.begin() + to + 1);
        } else {
            std::rotate(v.begin() + to, v.begin() + from, v.begin() + from + 1);
        }
        _p->rebuildIndicesLocked();
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Ints& indices)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->applyOrderLocked(indices)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Strings& keys, char key_sep)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || keys.empty()) return false;
        if (_p->children->sizeAsInt() <= 1) return false;
        Ints picked;
        picked.reserve(keys.size());
        for (const auto& k : keys) {
            const int idx = _p->resolveKeyIndexLocked(k, key_sep);
            if (idx >= 0) picked.push_back(idx);
        }
        if (!_p->applyOrderLocked(picked)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Datas& children)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || children.empty()) return false;
        if (_p->children->sizeAsInt() <= 1) return false;
        Ints picked;
        picked.reserve(children.size());
        for (const auto* c : children) {
            if (!c) continue;
            const int idx = _p->indexOfLocked(c, -1);
            if (idx >= 0) picked.push_back(idx);
        }
        if (!_p->applyOrderLocked(picked)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

void Data::clear(bool auto_delete)
{
    Datas detached;
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || _p->children->empty()) return;
        detached = *_p->children;
        _p->children->clear();
        if (_p->indices) _p->indices->clear();
        _p->child_count.store(0, std::memory_order_release);
    }
    const int cnt = detached.sizeAsInt();
    for (Data* c : detached) {
        if (c) {
            c->_p->parent = nullptr;
            if (auto_delete) delete c;
        }
    }
    if (cnt > 0) {
        trigger<DATA_REMOVED>(std::string("#0"), cnt - 1);
        if (isWatching()) activate(DATA_REMOVED, this);
    }
}

namespace {

// Walk children, calling fn(child, name, overlap, index) with each child's key parts
// (key = name#overlap for named children, #index for anonymous ones).
template <typename Fn>
void forEachKeyed(const Data::Datas& children, Fn fn)
{
    Hash<int> seen;
    for (int i = 0; i < children.sizeAsInt(); ++i) {
        auto* c = children[i];
        if (!c) continue;
        const int overlap = c->name().empty() ? 0 : seen[c->name()]++;
        fn(c, c->name(), overlap, i);
    }
}

} // namespace

void Data::copy(const Data* other, int copy_flags, int depth)
{
    if (!other || other == this) return;

    const bool do_insert  = flags::get(copy_flags, COPY_INSERT);
    const bool do_remove  = flags::get(copy_flags, COPY_REMOVE);
    const bool do_replace = flags::get(copy_flags, COPY_REPLACE);
    const bool do_update  = flags::get(copy_flags, COPY_UPDATE);

    if (depth != 0) {
        // 1. remove children whose key does not exist in other
        if (do_remove)
            forEachKeyed(children(), [&](Data* d, const std::string& name, int overlap, int index) {
                // A named child at position i does not own the anonymous key #i.
                const auto* match = name.empty() ? other->child(index) : other->child(name, overlap);
                if (!match || (name.empty() && !match->name().empty())) remove(d);
            });

        // 2. reserve matching capacity when inserting, then copy children recursively
        if (do_insert) {
            if (do_remove && do_replace) releaseEmptyStorage();
            const auto [cc, nc] = other->capacity();
            reserve(cc, nc);
        }
        const auto other_children = other->children();
        forEachKeyed(other_children, [&, next = depth > 0 ? depth - 1 : -1] (Data* s, const std::string& name, int overlap, int index) {
            auto* d = name.empty() ? child(index) : child(name, overlap);
            if (!d) {
                if (!do_insert) return;
                d = append(name);
                if (!d) return;
            }
            d->copy(s, copy_flags, next);
        });
    }

    // 3. Replace the node's own value independently of child insertion/removal.
    if (do_replace || get().isNull()) {
        if (do_update) {
            update(other->get());
        } else {
            set(other->get());
        }
    }
}

// ============================================================================
// Data — key (parseKey/toKey/keyIndex/isName inherited from Node<Data>)
// ============================================================================

std::string Data::keyOf(const Data* child, int guess) const
{
    if (!child) return "";
    Private::SharedLock lk(_p->children_mtx);
    return _p->keyOfLocked(child, guess);
}

// ============================================================================
// Data — mutable atKey / atPath (const find-only inherited from Node<Data>)
// ============================================================================

Data* Data::atKey(int index)
{
    if (Data* c = const_cast<const Data*>(this)->atKey(index)) return c;

    if (index < 0) return nullptr;
    if (!append(index - count())) {
        veLogE << "<ve.data> at index failed append to " << path() << ", index = " << index << ", count = " << count();
        return nullptr;
    }
    Data* c = child(index); // rematch
    if (!c) veLogE << "<ve.data> at index failed on " << path() << " with index " << index;
    return c;
}

Data* Data::atKey(std::string_view name, int overlap)
{
    if (name.empty()) return atKey(overlap);
    if (Data* c = const_cast<const Data*>(this)->atKey(name, overlap)) return c;

    if (overlap < 0) return nullptr;
    const std::string name_str(name);
    if (!append(name_str, overlap - count(name_str))) {
        veLogE << "<ve.data> at index failed append to " << path() << ", key = " << toKey(name, overlap) << ", count = " << count(name_str);
        return nullptr;
    }
    Data* c = child(name_str, overlap); // rematch
    if (!c) veLogE << "<ve.data> at index failed on " << path() << " with key " << toKey(name, overlap);
    return c;
}

Data* Data::atKey(std::string_view key, char key_sep)
{
    std::string_view nm; int idx;
    if (!parseKey(key, nm, idx, key_sep)) return nullptr;
    return (nm.empty() && idx >= 0) ? at(idx) : at(nm, idx);
}

Data* Data::atPath(std::string_view path, char path_sep, char key_sep)
{
    if (path.empty()) return this;
    Data* cur = this;

    while (!path.empty() && cur) {
        auto slash = path.find(path_sep);
        auto seg = (slash == std::string_view::npos) ? path : path.substr(0, slash);
        path = (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        if (seg.empty()) continue;

        cur = cur->atKey(seg, key_sep);
    }
    return cur;
}

Data* Data::globalAt(std::string_view path, char path_sep, char key_sep)
{
    return data::root()->atPath(path, path_sep, key_sep);
}

bool Data::erase(const std::string& path, bool auto_delete)
{
    auto* t = find(path);
    if (!t || t == this || !t->_p->parent) return false;
    if (auto_delete) return t->_p->parent->remove(t);
    return t->_p->parent->take(t) != nullptr;
}

// ============================================================================
// Data — container interface (iterators)
// ============================================================================

Data::ChildIterator Data::begin() const
{
    if (!_p->children || _p->children->empty()) return ChildIterator(nullptr);
    return ChildIterator(_p->children->data());
}

Data::ChildIterator Data::end() const
{
    if (!_p->children || _p->children->empty()) return ChildIterator(nullptr);
    auto& v = *_p->children;
    return ChildIterator(v.data() + v.size());
}

Data::ReverseChildIterator Data::rbegin() const
{
    if (!_p->children || _p->children->empty()) return ReverseChildIterator(nullptr);
    auto& v = *_p->children;
    return ReverseChildIterator(v.data() + v.size());
}

Data::ReverseChildIterator Data::rend() const
{
    if (!_p->children || _p->children->empty()) return ReverseChildIterator(nullptr);
    return ReverseChildIterator(_p->children->data());
}

// ============================================================================
// Data — flags & signal bubbling (watchAll / silentAll / activate)
// ============================================================================

void Data::watchAll(bool on, int depth)
{
    watch(on);
    if (depth == 0) return;
    const int next = depth < 0 ? -1 : depth - 1;
    for (auto* c : *this) c->watchAll(on, next);
}

void Data::silentAll(bool on, int depth)
{
    silent(on);
    if (depth == 0) return;
    const int next = depth < 0 ? -1 : depth - 1;
    for (auto* c : *this) c->silentAll(on, next);
}

void Data::activate(SignalT signal, Data* source)
{
    if (isSilent()) return;  // silent: suppress emission + stop bubbling

    // Trigger DATA_ACTIVATED on this node with (signal, source)
    trigger<DATA_ACTIVATED>(Var::ListV{signal, static_cast<void*>(source)});

    // Bubble up to parent only if parent is watching
    if (auto* p = parent()) {
        if (p->isWatching())
            p->activate(signal, source);
    }
}

// ============================================================================
// Data — debug
// ============================================================================

static std::string dumpImpl(const Data* n, bool color, int depth, int indent, int tree)
{
    const char* dim   = color ? "\x1b[2m"  : "";
    const char* cyan  = color ? "\x1b[36m" : "";
    const char* green = color ? "\x1b[32m" : "";
    const char* reset = color ? "\x1b[0m"  : "";

    std::string out;
    if (!n->get().isNull())
        out += "= " + std::string(green) + n->get().toString() + reset + "\n";
    else
        out += std::string(dim) + "(none)" + reset + "\n";

    if (depth == 0) return out;

    auto entries = n->childEntries();
    int total = entries.sizeAsInt();
    if (total == 0) return out;

    const int safe_indent = indent < 0 ? 0 : indent;
    const int safe_tree   = tree < 1 ? 1 : tree;
    std::string pad(static_cast<std::size_t>(safe_indent), ' ');
    std::string bar;
    for (int t = 1; t < safe_tree; ++t) bar += "\xe2\x94\x80";
    std::string connMid  = pad + "\xe2\x94\x9c" + bar;
    std::string connLast = pad + "\xe2\x94\x94" + bar;
    std::string contMid  = pad + "\xe2\x94\x82" + std::string(static_cast<std::size_t>(safe_tree - 1), ' ');
    std::string contLast(static_cast<std::size_t>(safe_indent + safe_tree), ' ');

    int next = depth > 0 ? depth - 1 : depth;
    for (int i = 0; i < total; ++i) {
        auto* ch = entries[i].data;
        if (!ch) continue;
        bool last = (i == total - 1);
        std::string key = entries[i].key;
        if (key.empty()) key = "(anon)";

        const std::string& conn = last ? connLast : connMid;
        const std::string& cont = last ? contLast : contMid;

        std::string sub = dumpImpl(ch, color, next, indent, tree);
        size_t nl = sub.find('\n');

        out += std::string(dim) + conn + reset
             + std::string(cyan) + key + reset + " "
             + sub.substr(0, nl + 1);

        size_t pos = nl + 1;
        while (pos < sub.size()) {
            size_t end = sub.find('\n', pos);
            if (end == std::string::npos) break;
            out += std::string(dim) + cont + reset + sub.substr(pos, end - pos + 1);
            pos = end + 1;
        }
    }
    return out;
}

std::string Data::dump(int depth, int indent, int tree, bool color) const
{
    return dumpImpl(this, color, depth, indent, tree);
}

// ============================================================================
// Data — typed getters & value()
// ============================================================================

bool Data::getBool(bool def) const { return _p->value.loadConcurrent(def); }
int Data::getInt(int def) const { return _p->value.loadConcurrent(def); }
int64_t Data::getInt64(int64_t def) const { return _p->value.loadConcurrent(def); }
double Data::getDouble(double def) const { return _p->value.loadConcurrent(def); }
std::string Data::getString(const std::string& def) const  { return value().toString(def); }

Var Data::value() const { return _p->value.loadConcurrent(); }

// ============================================================================
// Data — global data tree
// ============================================================================

namespace data {

Data* root() { static auto* s = new Data(); return s; }

}

Data* d(const std::string& path, bool auto_create)
{
    return auto_create ? data::root()->at(path) : data::root()->find(path);
}

} // namespace ve
