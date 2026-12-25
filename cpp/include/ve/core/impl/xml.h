// ----------------------------------------------------------------------------
// xml.h — XML serialization for Data
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"
#include <string>

namespace ve {

class Asset;
class Data;

// Internal API (pugixml based).
// Mapping: attributes -> "@attr" children; text -> node value; repeated tags -> name#N.
// Example: <a id="1"><b><c/></b><b/>123</a> -> a("123") { @id("1"), b#0{c}, b#1 }.
// importTree(copy_flags) merges via Data::copy().
namespace impl::xml {

// Data tree <-> XML string
struct ExportOpts
{
    int         indent      = 2;
    bool        auto_ignore = true;
    std::string newline     = "\n";
    std::string tail        = "\n";
    int         depth       = -1;    // -1 = unlimited, 0 = value + attributes, 1 = direct children
};

VE_API std::string exportTree(const Data* d, const ExportOpts& opts = {});
VE_API std::string exportTree(const Asset* a, const ExportOpts& opts = {});
VE_API bool        importTree(Data* d, const std::string& xml);
VE_API bool        importTree(Data* d, const std::string& xml, int copy_flags);

} // namespace xml
} // namespace ve
