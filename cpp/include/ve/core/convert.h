// ----------------------------------------------------------------------------
// convert.h — Value-level type conversion framework
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "base.h"

namespace ve {

// Serialization chain: Schema -> Node (Data/Asset) -> Var -> Convert.
// Defining plain ADL `parse(const T&, std::string&)` / `parse(const std::string&, T&)`
// in T's namespace (never template<>), or specializing `ve::Convert<T>`, lets
// `node->set(T)` serialize via Schema (JsonS/XmlS/MdS/BinS) and read back via `node->getAs<T>()`.
//   namespace my { inline bool parse(const Abc& v, std::string& out) { ... } }
//   data->set(my::Abc{...});  schema::fromData<schema::JsonS>(data);
//
// Codec layers:
//   Convert<T> primary  -> ADL parse, enum underlying, ostream/istream, trivial bytes, "[Type]"
//   Convert<numeric>    -> exception-free, locale-independent <charconv> (strict parse, shortest float)
//   Convert<string/sv>  -> std::string, std::string_view, const char*, char* (null-safe)
//   Convert<void*>      -> pointer formatting and raw bytes
//   convert::tryTo / to -> unified entry points bridging ADL parse and Convert<T>
namespace convert {

template<typename From, typename To>
inline bool parse(const From&, To&) { return false; } // fallback, lowest priority

namespace detail {

inline std::string_view trimAscii(std::string_view sv) noexcept
{
    auto isSpace = [](char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!sv.empty() && isSpace(sv.front())) sv.remove_prefix(1);
    while (!sv.empty() && isSpace(sv.back()))  sv.remove_suffix(1);
    return sv;
}

template<typename T>
inline std::string intToString(T v)
{
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) return std::string(buf, static_cast<std::size_t>(ptr - buf));
    return std::to_string(v);
}

template<typename T>
inline bool intFromString(std::string_view sv, T& out) noexcept
{
    sv = trimAscii(sv);
    if (sv.empty()) return false;
    if (sv.front() == '+') {
        sv.remove_prefix(1);
        if (sv.empty() || sv.front() < '0' || sv.front() > '9') return false;
    }
    T val{};
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
        out = val;
        return true;
    }
    return false;
}

template<typename T>
inline std::string floatToString(T v)
{
    char buf[64];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) return std::string(buf, static_cast<std::size_t>(ptr - buf));
#endif
    const double d = static_cast<double>(v);
    for (int prec = 1; prec <= 17; ++prec) {
        std::snprintf(buf, sizeof(buf), "%.*g", prec, d);
        char* end = nullptr;
        if (std::strtod(buf, &end) == d) break;
    }
    return std::string(buf);
}

template<typename T>
inline bool floatFromString(std::string_view sv, T& out)
{
    sv = trimAscii(sv);
    if (sv.empty()) return false;
    if (sv.front() == '+') {
        sv.remove_prefix(1);
        if (sv.empty() || sv.front() == '+' || sv.front() == '-') return false;
    }
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    T val{};
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
        out = val;
        return true;
    }
    return false;
#else
    std::string tmp(sv);
    char* end = nullptr;
    errno = 0;
    const double val = std::strtod(tmp.c_str(), &end);
    if (errno == 0 && end == tmp.c_str() + tmp.size()) {
        out = static_cast<T>(val);
        return true;
    }
    return false;
#endif
}

} // namespace detail

} // namespace convert

// ============================================================================
// Convert<T> — primary template (unknown / enum / streamable / user types)
// ============================================================================

template<typename T, typename Enable = void>
struct Convert {
    using _ve_primary_convert = void;

    static std::string toString(const T& v) {
        using convert::parse;       // two-step: ADL finds overloads in T's namespace
        std::string out;
        if (parse(v, out)) return out;
        if constexpr (std::is_enum_v<T>) {
            using U = std::underlying_type_t<T>;
            return Convert<U>::toString(static_cast<U>(v));
        } else if constexpr (basic::is_outputable_v<T>) {
            std::ostringstream oss;
            oss << v;
            return oss.str();
        } else {
            return std::string("[") + basic::_t_demangle(typeid(T).name()) + "]";
        }
    }

    static bool fromString(const std::string& s, T& out) {
        using convert::parse;       // two-step: ADL finds overloads in T's namespace
        if (parse(s, out)) return true;
        if constexpr (std::is_enum_v<T>) {
            using U = std::underlying_type_t<T>;
            U raw{};
            if (Convert<U>::fromString(s, raw)) {
                out = static_cast<T>(raw);
                return true;
            }
            return false;
        } else if constexpr (basic::is_inputable_v<T>) {
            std::istringstream iss(s);
            if constexpr (std::is_default_constructible_v<T>) {
                T tmp{};
                if (!(iss >> tmp)) return false;
                iss >> std::ws;
                if (!iss.eof()) return false;
                out = std::move(tmp);
                return true;
            } else {
                if (!(iss >> out)) return false;
                iss >> std::ws;
                return iss.eof();
            }
        } else {
            return false;
        }
    }

    static Bytes toBin(const T& v) {
        Bytes out;
        using convert::parse;
        if (parse(v, out)) return out;
        if constexpr (std::is_trivially_copyable_v<T> && sizeof(T) <= 64) {
            Bytes b(sizeof(T));
            std::memcpy(b.data(), &v, sizeof(T));
            return b;
        } else {
            auto s = toString(v);
            return Bytes(s.begin(), s.end());
        }
    }

    static bool fromBin(const Bytes& b, T& out) {
        using convert::parse;
        if (parse(b, out)) return true;
        if constexpr (std::is_trivially_copyable_v<T> && sizeof(T) <= 64) {
            if (b.size() != sizeof(T)) return false;
            std::memcpy(&out, b.data(), sizeof(T));
            return true;
        }
        std::string s(b.begin(), b.end());
        return fromString(s, out);
    }
};

// ============================================================================
// Convert<T> — numeric (arithmetic types; exception-free, locale-independent)
// ============================================================================

template<typename T>
struct Convert<T, std::enable_if_t<basic::Meta<T>::is_numeric>> {
    static std::string toString(const T& v) {
        if constexpr (std::is_same_v<T, bool>)
            return v ? "true" : "false";
        else if constexpr (std::is_integral_v<T>)
            return convert::detail::intToString(v);
        else
            return convert::detail::floatToString(v);
    }

    static bool fromString(const std::string& s, T& out) {
        if constexpr (std::is_same_v<T, bool>) {
            auto sv = convert::detail::trimAscii(s);
            if (sv == "true" || sv == "1" || sv == "True" || sv == "TRUE")
                { out = true; return true; }
            if (sv == "false" || sv == "0" || sv == "False" || sv == "FALSE")
                { out = false; return true; }
            return false;
        } else if constexpr (std::is_integral_v<T>) {
            return convert::detail::intFromString(s, out);
        } else {
            return convert::detail::floatFromString(s, out);
        }
    }

    static Bytes toBin(const T& v) {
        Bytes b(sizeof(T));
        std::memcpy(b.data(), &v, sizeof(T));
        return b;
    }

    static bool fromBin(const Bytes& b, T& out) {
        if (b.size() != sizeof(T)) return false;
        std::memcpy(&out, b.data(), sizeof(T));
        return true;
    }
};

// ============================================================================
// Convert<T> — string (std::string, std::string_view, const char*, char*)
// ============================================================================

template<typename T>
struct Convert<T, std::enable_if_t<
    basic::Meta<T>::is_string || std::is_same_v<std::decay_t<T>, std::string_view>>> {
    static std::string toString(const T& v) {
        if constexpr (std::is_pointer_v<std::decay_t<T>>)
            return v ? std::string(v) : std::string{};
        else
            return std::string(v);
    }

    static bool fromString(const std::string& s, T& out) {
        if constexpr (std::is_same_v<T, std::string>) { out = s; return true; }
        return false;
    }

    static Bytes toBin(const T& v) {
        if constexpr (std::is_pointer_v<std::decay_t<T>>) {
            if (!v) return {};
        }
        std::string_view sv(v);
        return Bytes(sv.begin(), sv.end());
    }

    static bool fromBin(const Bytes& b, T& out) {
        if constexpr (std::is_same_v<T, std::string>) {
            out.assign(b.begin(), b.end());
            return true;
        }
        return false;
    }
};

// ============================================================================
// Convert<void*>
// ============================================================================

template<>
struct Convert<void*> {
    static std::string toString(void* v) {
        std::ostringstream oss; oss << v; return oss.str();
    }
    static bool fromString(const std::string&, void*&) { return false; }

    static Bytes toBin(void* v) {
        Bytes b(sizeof(void*));
        std::memcpy(b.data(), &v, sizeof(void*));
        return b;
    }
    static bool fromBin(const Bytes& b, void*& out) {
        if (b.size() != sizeof(void*)) return false;
        std::memcpy(&out, b.data(), sizeof(void*));
        return true;
    }
};

// ============================================================================
// convert::tryTo / convert::to — unified conversion entry points
// ============================================================================

namespace convert {

namespace detail {

template<typename T, typename = void>
struct is_primary_convert : std::false_type {};

template<typename T>
struct is_primary_convert<T, std::void_t<typename Convert<T>::_ve_primary_convert>>
    : std::true_type {};

template<typename T>
inline constexpr bool is_string_source_v =
    basic::Meta<T>::is_string || std::is_same_v<T, std::string_view>;

} // namespace detail

template<typename To, typename From>
inline bool tryTo(const From& from, To& out)
{
    using F = std::decay_t<const From>;
    using T = std::decay_t<To>;
    if constexpr (std::is_same_v<F, T>) {
        out = from;
        return true;
    } else {
        using convert::parse;
        if (parse(from, out)) return true;
        if constexpr (std::is_same_v<T, std::string>) {
            if constexpr (!detail::is_primary_convert<F>::value
                       || std::is_enum_v<F>
                       || basic::is_outputable_v<F>) {
                out = Convert<F>::toString(from);
                return true;
            }
            return false;
        } else if constexpr (detail::is_string_source_v<F>) {
            return Convert<T>::fromString(Convert<F>::toString(from), out);
        } else if constexpr (std::is_same_v<T, Bytes>) {
            if constexpr (!detail::is_primary_convert<F>::value
                       || (std::is_trivially_copyable_v<F> && sizeof(F) <= 64)
                       || std::is_enum_v<F>
                       || basic::is_outputable_v<F>) {
                out = Convert<F>::toBin(from);
                return true;
            }
            return false;
        } else if constexpr (std::is_same_v<F, Bytes>) {
            return Convert<T>::fromBin(from, out);
        } else {
            return false;
        }
    }
}

template<typename To, typename From>
inline To to(const From& from)
{
    To v{};
    tryTo(from, v);
    return v;
}

template<typename To, typename From>
inline To to(const From& from, const To& default_v)
{
    To v{};
    return tryTo(from, v) ? v : default_v;
}

} // namespace convert

} // namespace ve
