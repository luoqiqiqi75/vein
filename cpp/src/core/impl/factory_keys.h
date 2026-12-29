#pragma once

#include "ve/core/factory.h"
#include <algorithm>

namespace ve::impl {

// Share the same one-level traversal between key discovery and the terminal.
inline Data::ChildEntries factoryItems(const Data* node, char sep = VE_FACTORY_KEY_SEP)
{
    if (!node) return {};
    auto items = node->childEntries();
    items.erase(std::remove_if(items.begin(), items.end(), [sep](const auto& item) {
        const auto& name = item.data->name();
        // A literal separator in a node name cannot round-trip through a factory key.
        return name == "_instruction" || name == "_loop" || item.key.find(sep) != std::string::npos;
    }), items.end());
    return items;
}

} // namespace ve::impl
