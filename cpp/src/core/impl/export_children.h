#pragma once

#include "ve/core/asset.h"
#include "ve/core/data.h"
#include <algorithm>

namespace ve::impl {

// Data can grow during export. Asset storage stays fixed for the lifetime of the shard.
inline Data::Datas exportChildren(const Data* node) { return node->children(); }
inline const Asset& exportChildren(const Asset* node) { return *node; }

// JSON and Var need a filtered list for grouping and shape detection. Reuse the
// pointer snapshot directly so Data does not allocate a second list.
template<typename NodeT>
auto visibleChildren(const NodeT* node, bool auto_ignore)
{
    auto children = node->children();
    if (auto_ignore) {
        children.erase(std::remove_if(children.begin(), children.end(), [](const NodeT* child) {
            return child && !child->name().empty() && child->name()[0] == '_';
        }), children.end());
    }
    return children;
}

} // namespace ve::impl
