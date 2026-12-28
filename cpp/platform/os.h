// ----------------------------------------------------------------------------
// os.h — platform OS helpers: paths, atomic file write, dynamic libraries, fd flags
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#include <ctime>
#include <filesystem>

namespace ve::platform {

// Current user's home directory, or empty string if unavailable.
std::string homeDir();

// Expand leading "~" or "~/..." using homeDir(). Other paths are unchanged.
inline std::string expandHome(const std::string& path)
{
    if (path.empty() || path[0] != '~') return path;
    if (path.size() > 1 && path[1] != '/' && path[1] != '\\') return path;
    const std::string home = homeDir();
    return home.empty() ? path : home + path.substr(1);
}

// Per-user application data directory (LocalAppData/<app> on Windows, XDG on POSIX).
std::string userDataDir(const std::string& app);

// Thread-safe local time conversion.
bool localTime(std::time_t t, std::tm& out) noexcept;

// Crash-safe file write via same-directory temp file, flush/sync, and atomic replace.
bool writeFileAtomic(const std::filesystem::path& dst, std::string_view bytes, std::string& err);

// Dynamic library loading for VE plugins.
const char* librarySuffix() noexcept;
void* openLibrary(const std::string& path, std::string& err);
void  closeLibrary(void* handle);

// Prevent socket/file descriptor inheritance across child process exec/spawn.
VE_API void setCloseOnExec(int fd) noexcept;

} // namespace ve::platform
