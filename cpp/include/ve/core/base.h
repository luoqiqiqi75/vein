// ----------------------------------------------------------------------------
// base.h — Type traits, containers, Entity, and Node mixin
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"
#include "impl/ordered_hashmap.h"
#include "impl/small_vector.h"

#ifndef VE_NODE_KEY_SEP
#define VE_NODE_KEY_SEP '#'
#endif
#ifndef VE_NODE_PATH_SEP
#define VE_NODE_PATH_SEP '/'
#endif

#define VE_DECLARE_T_CHECKER(Checker, ...) \
template<typename T, typename dummy = void> struct Checker : std::false_type {}; \
template<typename T> struct Checker<T, __VA_ARGS__> : std::true_type {}

#define VE_DECLARE_T_FUNC_CHECKER(Checker, Ret, ...) \
VE_DECLARE_T_CHECKER(Checker, std::enable_if_t<std::is_same_v<__VA_ARGS__, Ret>, void>)

namespace ve {

namespace basic {

template<typename L, typename R, class = void> struct is_comparable : std::false_type {};
template<typename L, typename R>
struct is_comparable<L, R, std::void_t<decltype(std::declval<L>() == std::declval<R>())>> : std::true_type {};

template<typename L, typename R, class = void> struct is_less_than_comparable : std::false_type {};
template<typename L, typename R>
struct is_less_than_comparable<L, R, std::void_t<decltype(std::declval<L>() < std::declval<R>())>> : std::true_type {};

template<typename L, typename R> inline constexpr bool is_comparable_v = is_comparable<L, R>::value;
template<typename L, typename R> inline constexpr bool is_less_than_comparable_v = is_less_than_comparable<L, R>::value;

template<typename T>
static bool equals(const T& t1, const T& t2) {
    if constexpr (is_comparable_v<T, T>) return t1 == t2;
    else return false;
}

// type list (for FnTraits arg access)

template<typename...> struct _t_list { using FirstT = void; static constexpr std::size_t Size = 0; };
template<typename T0, typename... T> struct _t_list<T0, T...> { using FirstT = T0; using RestT = _t_list<T...>; static constexpr std::size_t Size = 1 + sizeof...(T); };
template<typename T0, typename T1, typename... T> struct _t_list<T0, T1, T...> { using FirstT = T0; using SecondT = T1; using RestT = _t_list<T...>; static constexpr std::size_t Size = 2 + sizeof...(T); };

template<std::size_t N, typename List> struct _t_list_at;
template<std::size_t N, typename T0, typename... Ts>
struct _t_list_at<N, _t_list<T0, Ts...>> : _t_list_at<N - 1, _t_list<Ts...>> {};
template<typename T0, typename... Ts>
struct _t_list_at<0, _t_list<T0, Ts...>> { using type = T0; };
template<std::size_t N, typename List>
using _t_list_at_t = typename _t_list_at<N, List>::type;

template<typename T> struct _t_static_var_helper { static inline T var; };

VE_DECLARE_T_FUNC_CHECKER(is_outputable, std::ostream, std::remove_reference_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>);
VE_DECLARE_T_FUNC_CHECKER(is_inputable, std::istream, std::remove_reference_t<decltype(std::declval<std::istream&>() >> std::declval<T&>())>);

template<typename T> inline constexpr bool is_outputable_v = is_outputable<T>::value;
template<typename T> inline constexpr bool is_inputable_v = is_inputable<T>::value;

// FnTraits<F> — unified callable introspection
//
// Non-decayed F (e.g. void (&)(int)) forwards to FnTraits<std::decay_t<F>> so function references
// match Ret (*)(Args...) specializations. _t_functional is only used after decay.

template<typename T> static decltype(&T::operator()) _t_functional(int);
template<typename T> static void _t_functional(short);

template<typename F>
struct FnTraits : public std::conditional_t<
    std::is_same_v<F, std::decay_t<F>>,
    FnTraits<decltype(_t_functional<F>(0))>,
    FnTraits<std::decay_t<F>>> {};
template<> struct FnTraits<void> { enum { IsFunction = false }; };

template<typename Ret, typename... Args> struct FnTraits<Ret (*) (Args...)>
{
    using RetT      = Ret;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (*)(Args...);
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = false, IsNoexcept = false, ArgCnt = sizeof...(Args) };
};

template<typename Ret, typename Class, typename... Args> struct FnTraits<Ret (Class::*) (Args...)>
{
    using RetT      = Ret;
    using ClassT    = Class;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (Class::*)(Args...);
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = true, IsNoexcept = false, ArgCnt = sizeof...(Args) };
};

template<typename Ret, typename Class, typename... Args> struct FnTraits<Ret (Class::*) (Args...) const>
{
    using RetT      = Ret;
    using ClassT    = Class;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (Class::*)(Args...) const;
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = true, IsNoexcept = false, ArgCnt = sizeof...(Args) };
};

template<typename Ret, typename... Args> struct FnTraits<Ret (*) (Args...) noexcept>
{
    using RetT      = Ret;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (*)(Args...) noexcept;
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = false, IsNoexcept = true, ArgCnt = sizeof...(Args) };
};
template<typename Ret, typename Class, typename... Args> struct FnTraits<Ret (Class::*) (Args...) noexcept>
{
    using RetT      = Ret;
    using ClassT    = Class;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (Class::*)(Args...) noexcept;
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = true, IsNoexcept = true, ArgCnt = sizeof...(Args) };
};
template<typename Ret, typename Class, typename... Args> struct FnTraits<Ret (Class::*) (Args...) const noexcept>
{
    using RetT      = Ret;
    using ClassT    = Class;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = Ret (Class::*)(Args...) const noexcept;
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = true, IsNoexcept = true, ArgCnt = sizeof...(Args) };
};

template<typename Ret, typename... Args> struct FnTraits<std::function<Ret(Args...)>>
{
    using RetT      = Ret;
    using ArgsT     = _t_list<Args...>;
    using ArgsTuple = std::tuple<Args...>;
    template<size_t I> using ArgAt = std::tuple_element_t<I, ArgsTuple>;
    using FptrT     = Ret (*)(Args...);
    using FuncT     = std::function<Ret(Args...)>;
    using FunctionT = std::function<Ret(Args...)>;
    enum { IsFunction = true, IsMember = false, IsNoexcept = false, ArgCnt = sizeof...(Args) };
};

template<typename F> using FInfo = FnTraits<F>;

template<typename T> using _t_remove_rc  = std::remove_const_t<std::remove_reference_t<T>>;
template<typename T> using _t_remove_rcv = std::remove_cv_t<std::remove_reference_t<T>>;
template<typename T> using _t_bare       = std::remove_cv_t<std::remove_pointer_t<std::remove_reference_t<T>>>;

VE_API std::string _t_demangle(const char* type_name);

// Meta<T> — compile-time + runtime type descriptor
template<typename T> struct Meta
{
    using TypeT    = T;
    using NoCVRefT = std::remove_cv_t<std::remove_reference_t<T>>;
    using BareT    = _t_bare<T>;
    using DecayT   = std::decay_t<T>;

    static const std::type_info& typeId()     { return typeid(T); }
    static const std::type_info& bareTypeId() { return typeid(BareT); }
    static const char*           typeIdName() { return typeid(T).name(); }
    static std::string           typeName()   { return _t_demangle(typeid(T).name()); }
    static std::string           bareName()   { return _t_demangle(typeid(BareT).name()); }

    // qualifiers
    static constexpr bool is_const    = std::is_const_v<std::remove_reference_t<T>>;
    static constexpr bool is_volatile = std::is_volatile_v<std::remove_reference_t<T>>;
    static constexpr bool is_lref     = std::is_lvalue_reference_v<T>;
    static constexpr bool is_rref     = std::is_rvalue_reference_v<T>;
    static constexpr bool is_ref      = std::is_reference_v<T>;
    static constexpr bool is_ptr      = std::is_pointer_v<std::remove_reference_t<T>>;

    // category
    static constexpr bool is_void       = std::is_void_v<BareT>;
    static constexpr bool is_arithmetic = std::is_arithmetic_v<BareT>;
    static constexpr bool is_integral   = std::is_integral_v<BareT>;
    static constexpr bool is_floating   = std::is_floating_point_v<BareT>;
    static constexpr bool is_enum       = std::is_enum_v<BareT>;
    static constexpr bool is_class      = std::is_class_v<BareT>;
    static constexpr bool is_numeric    = std::is_arithmetic_v<NoCVRefT>;
    static constexpr bool is_string     = std::is_same_v<NoCVRefT, std::string>
                                       || std::is_same_v<NoCVRefT, const char*>
                                       || std::is_same_v<NoCVRefT, char*>;

    // capability
    static constexpr bool is_copyable    = std::is_copy_constructible_v<BareT>;
    static constexpr bool is_movable     = std::is_move_constructible_v<BareT>;
    static constexpr bool is_trivial     = std::is_trivially_copyable_v<BareT>;
    static constexpr bool is_abstract    = std::is_abstract_v<BareT>;
    static constexpr bool is_polymorphic = std::is_polymorphic_v<BareT>;

    // callable
    static constexpr bool is_function_ptr        = std::is_pointer_v<NoCVRefT>
                                                && std::is_function_v<std::remove_pointer_t<NoCVRefT>>;
    static constexpr bool is_member_function_ptr = std::is_member_function_pointer_v<NoCVRefT>;
    static constexpr bool is_callable            = FnTraits<NoCVRefT>::IsFunction;
    static constexpr bool is_raw_pointer         = std::is_pointer_v<NoCVRefT>
                                                && !is_function_ptr
                                                && !is_string;

    static constexpr size_t typeSize() {
        if constexpr (is_void) return 0;
        else return sizeof(T);
    }
    static constexpr size_t typeAlign() {
        if constexpr (is_void) return 0;
        else return alignof(T);
    }

    static std::string describe() {
        std::string s = typeName();
        std::string q;
        if constexpr (is_const)    q += "const ";
        if constexpr (is_volatile) q += "volatile ";
        if constexpr (is_lref)     q += "& ";
        if constexpr (is_rref)     q += "&& ";
        if constexpr (is_ptr)      q += "* ";
        if (!q.empty()) q.pop_back();

        std::string c;
        if      constexpr (is_void)         c = "void";
        else if constexpr (is_callable)     c = "callable";
        else if constexpr (is_integral)     c = "integral";
        else if constexpr (is_floating)     c = "floating";
        else if constexpr (is_enum)         c = "enum";
        else if constexpr (is_class)        c = "class";
        else if constexpr (is_raw_pointer)  c = "pointer";
        else if constexpr (is_ptr)          c = "pointer";

        if constexpr (!is_void) {
            c += ", " + std::to_string(typeSize()) + "B";
        }

        if (!q.empty() || !c.empty()) {
            s += " [";
            if (!q.empty()) s += q;
            if (!q.empty() && !c.empty()) s += "] (";
            else if (!c.empty()) s += "(";
            if (!c.empty()) s += c + ")";
            else s += "]";
        }
        return s;
    }
};

// detection traits

template<typename T, class = void> struct is_hashable : std::false_type {};
template<typename T>
struct is_hashable<T, std::void_t<decltype(std::hash<T>{}(std::declval<T>()))>> : std::true_type {};
template<typename T> inline constexpr bool is_hashable_v = is_hashable<T>::value;

template<typename T, class = void> struct is_iterable : std::false_type {};
template<typename T>
struct is_iterable<T, std::void_t<
    decltype(std::begin(std::declval<T&>())),
    decltype(std::end(std::declval<T&>()))>> : std::true_type {};
template<typename T> inline constexpr bool is_iterable_v = is_iterable<T>::value;

template<typename T, class = void> struct is_string_like : std::false_type {};
template<typename T>
struct is_string_like<T, std::void_t<decltype(std::string(std::declval<T>()))>> : std::true_type {};
template<typename T> inline constexpr bool is_string_like_v = is_string_like<T>::value;

// enum traits

template<typename T, class = void>
struct is_scoped_enum : std::false_type {};
template<typename T>
struct is_scoped_enum<T, std::enable_if_t<
    std::is_enum_v<T> && !std::is_convertible_v<T, std::underlying_type_t<T>>>> : std::true_type {};
template<typename T> inline constexpr bool is_scoped_enum_v = is_scoped_enum<T>::value;

template<typename E>
constexpr auto to_underlying(E e) noexcept
    -> std::enable_if_t<std::is_enum_v<E>, std::underlying_type_t<E>>
{ return static_cast<std::underlying_type_t<E>>(e); }

// smart pointer detection

template<typename T> struct is_smart_pointer : std::false_type {};
template<typename T> struct is_smart_pointer<std::shared_ptr<T>> : std::true_type {};
template<typename T> struct is_smart_pointer<std::unique_ptr<T>> : std::true_type {};
template<typename T> struct is_smart_pointer<std::weak_ptr<T>> : std::true_type {};
template<typename T> inline constexpr bool is_smart_pointer_v = is_smart_pointer<T>::value;

// callable / pointer classification (from Meta<T>)

template<typename T> inline constexpr bool is_callable_v     = Meta<T>::is_callable;
template<typename T> inline constexpr bool is_function_ptr_v = Meta<T>::is_function_ptr;
template<typename T> inline constexpr bool is_raw_pointer_v  = Meta<T>::is_raw_pointer;

// SFINAE helpers for function signature matching

template<typename Func1, typename Func2, typename Type>
using FIfSame = std::enable_if_t<std::is_same_v<typename FnTraits<Func1>::FptrT, typename FnTraits<Func2>::FptrT>, Type>;

template<typename Func1, typename Func2, typename Type>
using FIfConvertible = std::enable_if_t<std::is_convertible_v<Func1, Func2> && std::is_convertible_v<typename FnTraits<Func1>::RetT, typename FnTraits<Func2>::RetT>, Type>;

} // namespace basic

namespace flags {

inline bool get(int flags, int f) { return (flags & f) == f; }
inline int set(int& flags, int f, bool on_off) { return flags = on_off ? flags | f : flags & ~f; }

inline bool get(const std::atomic_int& flags, int f) { return get(flags.load(std::memory_order_relaxed), f); }
inline int set(std::atomic_int& flags, int f, bool on_off)
{
    return on_off ? flags.fetch_or(f, std::memory_order_relaxed) | f
                  : flags.fetch_and(~f, std::memory_order_relaxed) & ~f;
}

}

// container mixin: inherits constructors + adds converting ctors
#define VE_INHERIT_CONSTRUCTOR(CONSTRUCTOR, CLASS, ...) \
public: \
using __VA_ARGS__::CONSTRUCTOR; \
using BaseT = __VA_ARGS__; \
CLASS() : BaseT() {} \
CLASS(const BaseT& other) noexcept : BaseT(other) {} \
CLASS(BaseT&& other) noexcept : BaseT(std::move(other)) {}

namespace basic {

// sequential container CRTP mixin

template<typename DerivedT, typename ValueT>
class TContainer
{
public:
    using ListLike = std::true_type;

protected:
    const DerivedT* dPtr() const { return static_cast<const DerivedT*>(this); }
    DerivedT* dPtr() { return static_cast<DerivedT*>(this); }

public:
    int sizeAsInt() const { return static_cast<int>(dPtr()->size()); }
    bool has(int index) const { return index >= 0 && index < sizeAsInt(); }
    ValueT value(int index) const { return has(index) ? dPtr()->operator[](index) : ValueT(); }
    ValueT value(int index, const ValueT& default_value) const { return has(index) ? dPtr()->operator[](index) : default_value; }
    ValueT* ptr(int index) { return has(index) ? &dPtr()->operator[](index) : nullptr; }
    const ValueT* ptr(int index) const { return has(index) ? &dPtr()->operator[](index) : nullptr; }

    DerivedT& insertOne(int index, const ValueT& value) { auto d = dPtr(); d->insert(d->begin() + index, value); return *d; }
    DerivedT& insertOne(int index, ValueT&& value) { auto d = dPtr(); d->insert(d->begin() + index, std::move(value)); return *d; }
    DerivedT& prepend(const ValueT& value) { auto d = dPtr(); d->insert(d->begin(), value); return *d; }
    DerivedT& prepend(ValueT&& value) { auto d = dPtr(); d->insert(d->begin(), std::move(value)); return *d; }
    DerivedT& append(const ValueT& value) { auto d = dPtr(); d->push_back(value); return *d; }
    DerivedT& append(ValueT&& value) { auto d = dPtr(); d->push_back(std::move(value)); return *d; }
    template<typename F> DerivedT& every(F&& f) { auto d = dPtr(); std::for_each(d->begin(), d->end(), std::forward<F>(f)); return *d; }
    template<typename F> const DerivedT& every(F&& f) const { const auto d = dPtr(); std::for_each(d->cbegin(), d->cend(), std::forward<F>(f)); return *d; }

    std::string toString(const std::string& sep = "") const
    {
        int s = sizeAsInt() - 1;
        if (s < 0) return "";
        std::ostringstream ss;
        int i = 0;
        every([&] (const ValueT& v) { (i++ < s) ? (ss << v << sep) : (ss << v); });
        return ss.str();
    }
};

template<typename T, typename = void>
struct is_list_like : std::false_type {};

template<typename T>
struct is_list_like<T, std::void_t<typename T::ListLike>> : std::is_same<typename T::ListLike, std::true_type> {};

}

template<typename T, std::size_t N> class Array : public std::array<T, N>, public basic::TContainer<Array<T, N>, T>
{
    VE_INHERIT_CONSTRUCTOR(array, Array, std::array<T, N>)
};

template<typename T> class Vector : public std::vector<T>, public basic::TContainer<Vector<T>, T>
{
    VE_INHERIT_CONSTRUCTOR(vector, Vector, std::vector<T>)
};

template<typename T> class List : public std::deque<T>, public basic::TContainer<List<T>, T>
{
    VE_INHERIT_CONSTRUCTOR(deque, List, std::deque<T>)
};

// SmallVector: SBO vector (default N = 1), same API as Vector

template<typename T, uint32_t N = 1>
class SmallVector : public impl::SmallVectorImpl<T, N>, public basic::TContainer<SmallVector<T, N>, T>
{
    VE_INHERIT_CONSTRUCTOR(SmallVectorImpl, SmallVector, impl::SmallVectorImpl<T, N>)
};

namespace basic {

// KV container CRTP mixin

template<typename DerivedT, typename KeyT, typename ValueT>
class KVContainer
{
public:
    using MapLike = std::true_type;
    using DictLike = std::integral_constant<bool, std::is_same_v<KeyT, std::string>>;

protected:
    const DerivedT* dPtr() const { return static_cast<const DerivedT*>(this); }
    DerivedT* dPtr() { return static_cast<DerivedT*>(this); }
    void fromKVVectors(const Vector<KeyT>& keys, const Vector<ValueT>& values)
    {
        for (size_t i = 0; i < std::min(keys.size(), values.size()); ++i) {
            dPtr()->operator[](keys[i]) = values[i];
        }
    }

public:
    int sizeAsInt() const { return static_cast<int>(dPtr()->size()); }
    bool has(const KeyT& key) const { return dPtr()->find(key) != dPtr()->end(); }
    Vector<KeyT> keys() const
    {
        Vector<KeyT> vec;
        vec.reserve(dPtr()->size());
        for (const auto& kv : *dPtr()) vec.push_back(kv.first);
        return vec;
    }
    Vector<ValueT> values() const
    {
        Vector<ValueT> vec;
        vec.reserve(dPtr()->size());
        for (const auto& kv : *dPtr()) vec.push_back(kv.second);
        return vec;
    }

    ValueT value(const KeyT& key) const
    {
        const auto it = dPtr()->find(key);
        return it == dPtr()->end() ? ValueT() : it->second;
    }
    ValueT value(const KeyT& key, const ValueT& default_value) const
    {
        const auto it = dPtr()->find(key);
        return it == dPtr()->end() ? default_value : it->second;
    }
    ValueT* ptr(const KeyT& key)
    {
        auto it = dPtr()->find(key);
        return it == dPtr()->end() ? nullptr : &it->second;
    }
    const ValueT* ptr(const KeyT& key) const
    {
        const auto it = dPtr()->find(key);
        return it == dPtr()->end() ? nullptr : &it->second;
    }

    DerivedT& insertOne(const KeyT& key, const ValueT& value) { auto d = dPtr(); d->operator[](key) = value; return *d; }
    DerivedT& insertOne(const KeyT& key, ValueT&& value) { auto d = dPtr(); d->operator[](key) = std::move(value); return *d; }
};

template<typename T, typename = void>
struct is_dict_like : std::false_type {};

template<typename T>
struct is_dict_like<T, std::void_t<typename T::DictLike>> : std::integral_constant<bool, T::DictLike::value> {};

}

template<typename K, typename V>
class Map : public std::map<K, V>, public basic::KVContainer<Map<K, V>, K, V>
{
    VE_INHERIT_CONSTRUCTOR(map, Map, std::map<K, V>)
    Map(const Vector<K>& keys, const Vector<V>& values) { this->fromKVVectors(keys, values); }
};

template<typename K, typename V>
class UnorderedHashMap : public std::unordered_map<K, V>, public basic::KVContainer<UnorderedHashMap<K, V>, K, V>
{
    VE_INHERIT_CONSTRUCTOR(unordered_map, UnorderedHashMap, std::unordered_map<K, V>)
    UnorderedHashMap(const Vector<K>& keys, const Vector<V>& values) { this->fromKVVectors(keys, values); }
};

template<typename V>
using Hash = UnorderedHashMap<std::string, V>;

// OrderedHashMap: insertion-ordered Robin Hood hash map
template<typename K, typename V, typename Hasher = impl::HashMapHasherDefault, typename Comparator = impl::HashMapComparatorDefault<K>>
class OrderedHashMap
    : public impl::InsertionOrderedHashMap<K, V, Hasher, Comparator>, public basic::KVContainer<OrderedHashMap<K, V, Hasher, Comparator>, K, V>
{
    using ImplBase = impl::InsertionOrderedHashMap<K, V, Hasher, Comparator>;
public:
    VE_INHERIT_CONSTRUCTOR(InsertionOrderedHashMap, OrderedHashMap, ImplBase)
    OrderedHashMap(const Vector<K>& keys, const Vector<V>& values) { this->fromKVVectors(keys, values); }

    using ImplBase::has;
    bool empty() const { return this->is_empty(); }
};

template<typename T>
inline constexpr bool is_list_like_v = basic::is_list_like<T>::value;

using Ints = Vector<int>;
using Doubles = Vector<double>;
using Strings = Vector<std::string>;

using Bytes = Vector<std::uint8_t>;

template<typename T>
inline constexpr bool is_dict_like_v = basic::is_dict_like<T>::value;

template<typename V>
using Dict = OrderedHashMap<std::string, V>;

class VE_API Entity
{
public:
    explicit Entity(const std::string& name = "") : _name(name) {}
    virtual ~Entity() = default;

    Entity(const Entity&) = delete;
    Entity& operator=(const Entity&) = delete;

    const std::string& name() const { return _name; }

protected:
    std::atomic_int _flags{0};   // read on hot paths from any thread

private:
    std::string _name;
};

using Task = std::function<void()>;

// ============================================================================
// ve::node & ve::Node<DerivedT> — shared tree-structure CRTP mixin
// ============================================================================
//
// Owns key/path syntax (VE_NODE_PATH_SEP / VE_NODE_KEY_SEP), tree navigation,
// read-only key/path resolution, and the shared node reference.
//
// DerivedT supplies only storage primitives:
//   name()                        -> const std::string& or std::string_view
//   parent() const                -> DerivedT*
//   child(int) const              -> DerivedT*
//   child(name, int) const        -> DerivedT*  (string_view or const string&)
//   count() const                 -> int
//   indexOf(const DerivedT*, int) -> int
//   keyOf(const DerivedT*, int)   -> std::string
//   globalAt(sv, char, char)      -> static DerivedT* (used by RefT(path))

namespace node {

// Core key parser:
//   "name#N" -> (name, N),  "#N" -> ("", N),  "name" -> (name, 0)
//   "name#"  -> (name, 0),  "#"  -> ("", 0),  "#abc" -> false
inline bool parseKey(std::string_view key, std::string_view& name, int& index,
                     char key_sep = VE_NODE_KEY_SEP)
{
    index = 0;
    if (key.empty()) { name = {}; return false; }

    auto pos = key.rfind(key_sep);
    if (pos == std::string_view::npos) { name = key; return true; }

    auto dp = key.substr(pos + 1);
    if (dp.empty()) { name = key.substr(0, pos); return true; }

    int val = 0;
    auto [ptr, ec] = std::from_chars(dp.data(), dp.data() + dp.size(), val);
    if (ec != std::errc{} || ptr != dp.data() + dp.size() || val < 0) return false;

    index = val;
    name  = key.substr(0, pos);
    return true;
}

// Inverse of parseKey: (name, -1) -> "name", ("", N) -> "#N", (name, N) -> "name#N"
inline std::string toKey(std::string_view name, int index,
                         char key_sep = VE_NODE_KEY_SEP)
{
    char buf[16];
    if (name.empty()) {
        auto [p, _] = std::to_chars(buf, buf + sizeof(buf), index);
        std::string r;
        r.reserve(1 + static_cast<size_t>(p - buf));
        r.push_back(key_sep);
        r.append(buf, p);
        return r;
    }
    if (index < 0) return std::string(name);
    auto [p, _] = std::to_chars(buf, buf + sizeof(buf), index);
    std::string r;
    r.reserve(name.size() + 1 + static_cast<size_t>(p - buf));
    r.append(name);
    r.push_back(key_sep);
    r.append(buf, p);
    return r;
}

inline int keyIndex(std::string_view key, char key_sep = VE_NODE_KEY_SEP)
{
    std::string_view nm; int idx;
    return parseKey(key, nm, idx, key_sep) ? idx : -1;
}

inline bool isName(std::string_view name,
                   char path_sep = VE_NODE_PATH_SEP,
                   char key_sep  = VE_NODE_KEY_SEP)
{
    if (name.empty()) return false;
    return name.find(path_sep) == std::string_view::npos
        && name.find(key_sep)  == std::string_view::npos;
}

using KeyPair = std::pair<std::string, int>;

inline std::string key(int index) { return toKey("", index); }
inline std::string key(std::string_view name, int overlap = 0) { return toKey(name, overlap); }
inline std::string key(const KeyPair& k) { return toKey(k.first, k.second); }

template<typename T>
std::string path(const T& t) { return key(t); }

template<typename T1, typename T2, typename... Ts>
std::string path(const T1& t1, const T2& t2, const Ts&... ts)
{
    std::string r = key(t1);
    r.push_back(VE_NODE_PATH_SEP);
    r += path(t2, ts...);
    return r;
}

} // namespace node

namespace basic {

template<typename T, typename = void>
struct is_node_like : std::false_type {};

template<typename T>
struct is_node_like<T, std::void_t<typename T::NodeLike>>
    : std::is_same<typename T::NodeLike, std::true_type> {};

template<typename T, typename = void>
struct has_sv_child : std::false_type {};

template<typename T>
struct has_sv_child<T, std::void_t<decltype(std::declval<const T*>()->child(std::string_view{}, 0))>>
    : std::true_type {};

} // namespace basic

template<typename T>
inline constexpr bool is_node_like_v = basic::is_node_like<T>::value;

template<typename DerivedT>
class Node
{
public:
    using NodeLike = std::true_type;
    using NodeT    = Node<DerivedT>;

    // Non-owning reference to a node and its relative paths.
    struct RefT
    {
    protected:
        DerivedT* _d = nullptr;

    public:
        RefT() = default;
        RefT(DerivedT* d) : _d(d) {}

        template<typename P, typename = std::enable_if_t<std::is_same_v<std::remove_const_t<P>, DerivedT>>>
        RefT(P* base, std::string_view path,
             char path_sep = VE_NODE_PATH_SEP,
             char key_sep  = VE_NODE_KEY_SEP)
            : _d(base ? base->atPath(path, path_sep, key_sep) : nullptr)
        {}

        explicit RefT(std::string_view path,
                      char path_sep = VE_NODE_PATH_SEP,
                      char key_sep  = VE_NODE_KEY_SEP)
            : _d(DerivedT::globalAt(path, path_sep, key_sep))
        {}

        DerivedT* node() const { return _d; }
        DerivedT* operator->() const { return _d; }
        explicit operator bool() const { return _d != nullptr; }

        // Path-based child lookup under this RefT.
        // const version: find-only (nullptr if missing)
        // non-const version: calls DerivedT::atPath (ensure-exists on Data; find-only on Asset)
        DerivedT* node(std::string_view key,
                       char path_sep = VE_NODE_PATH_SEP,
                       char key_sep  = VE_NODE_KEY_SEP) const
        {
            return _d ? static_cast<const DerivedT*>(_d)->atPath(key, path_sep, key_sep) : nullptr;
        }
        DerivedT* node(std::string_view key,
                       char path_sep = VE_NODE_PATH_SEP,
                       char key_sep  = VE_NODE_KEY_SEP)
        {
            return _d ? _d->atPath(key, path_sep, key_sep) : nullptr;
        }

        DerivedT* at(std::string_view key,
                     char path_sep = VE_NODE_PATH_SEP,
                     char key_sep  = VE_NODE_KEY_SEP) const
        {
            return node(key, path_sep, key_sep);
        }
        DerivedT* at(std::string_view key,
                     char path_sep = VE_NODE_PATH_SEP,
                     char key_sep  = VE_NODE_KEY_SEP)
        {
            return node(key, path_sep, key_sep);
        }

        DerivedT* find(std::string_view key,
                       char path_sep = VE_NODE_PATH_SEP,
                       char key_sep  = VE_NODE_KEY_SEP) const
        {
            return node(key, path_sep, key_sep);
        }
    };

    using Ref = RefT;

protected:
    const DerivedT* dPtr() const { return static_cast<const DerivedT*>(this); }
    DerivedT*       dPtr()       { return static_cast<DerivedT*>(this); }

    DerivedT* childByName(std::string_view name, int overlap) const
    {
        if constexpr (basic::has_sv_child<DerivedT>::value)
            return dPtr()->child(name, overlap);
        else
            return dPtr()->child(std::string(name), overlap);
    }

public:
    // --- path / key / name static helpers ---
    // Join nonempty segments with the node separator. An optional alternate
    // separator can occur alongside it in the input.
    static std::string normalize(std::string_view path, char sep = VE_NODE_PATH_SEP)
    {
        std::string out;
        out.reserve(path.size());
        bool pending_sep = false;
        for (char ch : path) {
            if (ch == sep || ch == VE_NODE_PATH_SEP) {
                pending_sep = !out.empty();
                continue;
            }
            if (pending_sep) out.push_back(VE_NODE_PATH_SEP);
            out.push_back(ch);
            pending_sep = false;
        }
        return out;
    }

    static bool parseKey(std::string_view key, std::string_view& name, int& index,
                         char key_sep = VE_NODE_KEY_SEP)
    {
        return node::parseKey(key, name, index, key_sep);
    }
    static std::string toKey(std::string_view name, int index,
                             char key_sep = VE_NODE_KEY_SEP)
    {
        return node::toKey(name, index, key_sep);
    }
    static int keyIndex(std::string_view key, char key_sep = VE_NODE_KEY_SEP)
    {
        return node::keyIndex(key, key_sep);
    }
    static bool isName(std::string_view name,
                       char path_sep = VE_NODE_PATH_SEP,
                       char key_sep  = VE_NODE_KEY_SEP)
    {
        return node::isName(name, path_sep, key_sep);
    }

    // --- tree navigation ---
    DerivedT* root() const
    {
        auto* p = const_cast<DerivedT*>(dPtr());
        while (auto* up = p->parent()) p = up;
        return p;
    }

    DerivedT* parent(int level) const
    {
        if (level < 0) return nullptr;
        auto* n = const_cast<DerivedT*>(dPtr());
        for (int i = 0; i < level && n; ++i) n = n->parent();
        return n;
    }

    bool isAncestorOf(const DerivedT* descendant) const
    {
        if (!descendant) return false;
        for (auto* p = descendant->parent(); p; p = p->parent())
            if (p == dPtr()) return true;
        return false;
    }

    // --- child predicates & sizing ---
    bool has(int index) const { return dPtr()->child(index) != nullptr; }
    bool has(std::string_view name, int overlap = 0) const { return childByName(name, overlap) != nullptr; }
    bool has(const DerivedT* child_d) const { return dPtr()->indexOf(child_d) >= 0; }

    bool empty() const { return dPtr()->count() == 0; }
    std::size_t size() const { return static_cast<std::size_t>(dPtr()->count()); }

    // --- sibling navigation ---
    DerivedT* sibling(int offset) const
    {
        auto* p = dPtr()->parent();
        if (!p) return nullptr;
        int i = p->indexOf(dPtr()) + offset;
        return (i >= 0) ? p->child(i) : nullptr;
    }
    DerivedT* first() const { return dPtr()->child(0); }
    DerivedT* last()  const { return dPtr()->child(-1); }
    DerivedT* prev()  const { return sibling(-1); }
    DerivedT* next()  const { return sibling(1); }

    // --- single-level key access (const: find-only) ---
    DerivedT* atKey(int index) const { return dPtr()->child(index); }
    DerivedT* atKey(std::string_view name, int overlap) const { return childByName(name, overlap); }
    DerivedT* atKey(std::string_view key, char key_sep = VE_NODE_KEY_SEP) const
    {
        std::string_view nm; int idx;
        if (!parseKey(key, nm, idx, key_sep)) return nullptr;
        return (nm.empty() && idx >= 0) ? atKey(idx) : atKey(nm, idx < 0 ? 0 : idx);
    }

    // --- multi-level path access (const: find-only) ---
    std::string path(const DerivedT* ancestor = nullptr,
                     char path_sep = VE_NODE_PATH_SEP) const
    {
        if (dPtr() == ancestor) return "";
        auto* p = dPtr()->parent();
        std::string seg = p ? p->keyOf(dPtr()) : std::string(dPtr()->name());
        if (!p || p == ancestor) return seg;
        auto pp = p->path(ancestor, path_sep);
        if (pp.empty()) return seg;
        pp.push_back(path_sep);
        pp += seg;
        return pp;
    }

    DerivedT* atPath(std::string_view path,
                     char path_sep = VE_NODE_PATH_SEP,
                     char key_sep  = VE_NODE_KEY_SEP) const
    {
        if (path.empty()) return const_cast<DerivedT*>(dPtr());
        const DerivedT* cur = dPtr();
        while (!path.empty() && cur) {
            auto slash = path.find(path_sep);
            auto seg = (slash == std::string_view::npos) ? path : path.substr(0, slash);
            path = (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
            if (seg.empty()) continue;
            cur = cur->atKey(seg, key_sep);
        }
        return const_cast<DerivedT*>(cur);
    }

    DerivedT* cd(std::string_view path,
                 char path_sep = VE_NODE_PATH_SEP,
                 char key_sep  = VE_NODE_KEY_SEP) const
    {
        if (path.empty() || path == ".") return const_cast<DerivedT*>(dPtr());
        const DerivedT* cur = dPtr();
        if (path[0] == path_sep) {
            cur = root();
            path.remove_prefix(1);
        }
        while (!path.empty() && cur) {
            auto slash = path.find(path_sep);
            auto seg = (slash == std::string_view::npos) ? path : path.substr(0, slash);
            path = (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
            if (seg.empty() || seg == ".") continue;
            if (seg == "..") cur = cur->parent() ? cur->parent() : cur;
            else cur = cur->atKey(seg, key_sep);
        }
        return const_cast<DerivedT*>(cur);
    }

    // --- convenience lookup aliases (const: find-only) ---
    DerivedT* find(std::string_view path,
                   char path_sep = VE_NODE_PATH_SEP,
                   char key_sep  = VE_NODE_KEY_SEP) const
    {
        return atPath(path, path_sep, key_sep);
    }

    DerivedT* at(int index) const { return atKey(index); }
    DerivedT* at(std::string_view name, int overlap) const { return atKey(name, overlap); }
    DerivedT* at(std::string_view path,
                 char path_sep = VE_NODE_PATH_SEP,
                 char key_sep  = VE_NODE_KEY_SEP) const
    {
        return atPath(path, path_sep, key_sep);
    }

    // --- container operator[] ---
    DerivedT* operator[](int index) const { return dPtr()->child(index); }
    DerivedT* operator[](std::string_view key) const { return atKey(key); }
};

}
