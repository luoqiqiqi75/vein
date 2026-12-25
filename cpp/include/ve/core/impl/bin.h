// ----------------------------------------------------------------------------
// bin.h — Binary serialization for Var and Data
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

// Internal API: little-endian binary format for Var and Data trees.
// Each node encodes its Var (NONE -> TAG_NULL), child count, and children (name + subtree).
namespace impl::bin {

VE_API Bytes exportTree(const Data* d, bool auto_ignore = true, bool compress = false, bool checksum = false);
VE_API Bytes exportTree(const Asset* a, bool auto_ignore = true, bool compress = false, bool checksum = false);
VE_API bool  importTree(Data* d, const uint8_t* data, size_t len);
VE_API bool  importTree(Data* d, const uint8_t* data, size_t len, int copy_flags);

VE_API void writeVar(const Var& v, Bytes& buf);
VE_API Var  readVar(const uint8_t*& ptr, const uint8_t* end);

} // namespace bin
} // namespace ve
