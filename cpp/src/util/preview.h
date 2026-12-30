// Short text representations of values and named nodes.
#pragma once

#include "ve/core/var.h"

namespace ve::detail {

inline std::string varPreview(const Var& v, size_t max_len = 60)
{
    std::string s = v.toString();
    if (s.size() > max_len) s = s.substr(0, max_len - 3) + "...";
    return s;
}

template<typename NodeT>
inline std::string nodeSummary(const NodeT* n)
{
    if (!n) return "(null)";
    const auto& name = n->name();
    return name.empty() ? "(anon)" : std::string(name);
}

} // namespace ve::detail
