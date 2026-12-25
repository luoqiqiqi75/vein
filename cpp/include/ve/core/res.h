// ----------------------------------------------------------------------------
// res.h — Embedded resource registry
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace ve {
// Static embedded blobs registered by CMake ve_embed_files(); views live for program lifetime.
namespace res {

// Register an embedded blob under a logical path. Called by generated code.
// `data` must have static storage duration (the view returned by read() aliases it).
VE_API void registerFile(std::string path, const unsigned char* data, std::size_t len);

// Embedded content for `path`, or an empty view if not present.
VE_API std::string_view read(const std::string& path);

VE_API bool has(const std::string& path);

} // namespace res
} // namespace ve
