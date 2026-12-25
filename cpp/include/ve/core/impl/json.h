// ----------------------------------------------------------------------------
// json.h — JSON serialization for Var and Data
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/core/var.h"

namespace ve {

class Asset;
class Data;

// Internal API (simdjson on-demand parse, pure C++ stringify).
// exportTree shape: leaf -> Var JSON; non-leaf follows first child (named -> JSON object
// with optional "_value" and first-only duplicate names; anonymous -> JSON array).
// importTree(copy_flags) merges via Data::copy(); repeated JSON keys overwrite earlier ones.
namespace impl::json {

// Var <-> JSON string
VE_API std::string stringify(const Var& v);
VE_API Var         parse(const std::string& json);

// Data tree <-> JSON string
// importTree(copy_flags) performs merge-style import through Data::copy().
struct ExportOpts
{
    int         indent      = 2;     // spaces per level; 0 = no indent
    bool        auto_ignore = true;  // skip "_"-prefixed children
    std::string newline     = "\n";  // between lines; "" = single-line output
    std::string tail        = "\n";  // appended once after the document
    int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children
    int         decimal_places = -1; // <0 = shortest roundtrip; otherwise fractional digits (capped at 324), trim zeros; abs>=1e15 stays shortest
    double      zero_epsilon = 0.0;  // finite >0: abs(double) <= epsilon exports as 0, before rounding
};

VE_API std::string exportTree(const Data* d, const ExportOpts& opts = {});
VE_API std::string exportTree(const Asset* a, const ExportOpts& opts = {});
VE_API bool        importTree(Data* d, const std::string& json);
VE_API bool        importTree(Data* d, const std::string& json, int copy_flags);

} // namespace json
} // namespace ve
