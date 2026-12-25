// ----------------------------------------------------------------------------
// md.h — Markdown serialization for Data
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

// Internal API: heading-based Markdown <-> Data bidirectional conversion.
// Mapping: heading -> child node (cleaned title + body value); original title -> _title
// (only if cleaned); skipped heading levels -> _level. Line-based (no indent options).
namespace impl::md {

// Data / Asset tree -> MD string
// Markdown is line-based (headings/list items must start a line), so there are
// no indent or line-ending knobs.
VE_API std::string exportTree(const Data* d, bool auto_ignore = true, int depth = -1);
VE_API std::string exportTree(const Asset* a, bool auto_ignore = true, int depth = -1);

// MD string -> Data tree
VE_API bool importTree(Data* d, const std::string& md);
VE_API bool importTree(Data* d, const std::string& md, int copy_flags);

} // namespace md
} // namespace ve
