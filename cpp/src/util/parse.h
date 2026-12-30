// Value parsing and numeric type detection.
#pragma once

#include "ve/core/var.h"

namespace ve::parse {

inline bool isInt(const std::string& s)
{
    if (s.empty()) return false;
    size_t start = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (start >= s.size()) return false;
    return std::all_of(s.begin() + start, s.end(),
                       [](unsigned char c) { return std::isdigit(c); });
}

inline bool isDouble(const std::string& s)
{
    if (s.empty()) return false;
    bool dot = false;
    bool digit = false;
    size_t start = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (start >= s.size()) return false;
    for (size_t i = start; i < s.size(); ++i) {
        if (s[i] == '.') { if (dot) return false; dot = true; }
        else if (std::isdigit(static_cast<unsigned char>(s[i]))) { digit = true; }
        else return false;
    }
    return dot && digit;
}

inline Var parseValue(const std::string& raw)
{
    if (raw == "null")  return Var();
    if (raw == "true")  return Var(true);
    if (raw == "false") return Var(false);
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"')
        return Var(raw.substr(1, raw.size() - 2));
    if (isInt(raw)) {
        std::int64_t iv = 0;
        if (Convert<std::int64_t>::fromString(raw, iv)) return Var(iv);
    }
    if (isDouble(raw)) {
        double dv = 0.0;
        if (Convert<double>::fromString(raw, dv)) return Var(dv);
    }
    return Var(raw);
}

inline Var parseValueAs(const std::string& raw, Var::Type type)
{
    switch (type) {
        case Var::NONE:   return parseValue(raw);
        case Var::BOOL:
            if (raw == "true" || raw == "1" || raw == "yes" || raw == "on") return Var(true);
            if (raw == "false" || raw == "0" || raw == "no" || raw == "off") return Var(false);
            return Var(!raw.empty());
        case Var::INT: {
            std::int64_t iv = 0;
            return Convert<std::int64_t>::fromString(raw, iv) ? Var(iv) : parseValue(raw);
        }
        case Var::DOUBLE: {
            double dv = 0.0;
            return Convert<double>::fromString(raw, dv) ? Var(dv) : parseValue(raw);
        }
        case Var::STRING: return Var(raw);
        default:          return parseValue(raw);
    }
}

} // namespace ve::parse
