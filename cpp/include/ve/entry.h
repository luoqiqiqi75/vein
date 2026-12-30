// ----------------------------------------------------------------------------
// entry.h — Application lifecycle, startup config, and plugin loader
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/core/module.h"

namespace ve {

class Data;

// ============================================================================
// ve::entry — application lifecycle: setup() -> init() -> run() -> deinit()
// ============================================================================
// Settings are merged in order: defaults, config file, caller options.
// The staging tree /ve/entry is erased after READY. Module names in whitelist
// and blacklist select whole branches. Blacklist takes precedence.

namespace entry {

// Highest config-file "version" this build understands. setup() fails when a
// config asks for more, so an old binary refuses a config it cannot honor
// instead of silently ignoring the parts it does not know.
constexpr int VE_ENTRY_VERSION = 2;

// Parse startup options. Module arguments stay under /ve/entry/options
// for the selected modules to consume during init(). Stop parsing at --.
VE_API bool setup(int argc, char** argv);

// Shortcut: run with defaults but override the config file path.
VE_API bool setup(const std::string& config_file);

// Merge a caller-supplied options node into /ve/entry, load the config file it
// points at, and finish preparing the staging area for init(). Pass nullptr to
// run with defaults (loads "ve.json" from cwd if present). Returns false when
// the config requires a newer VE than this build.
VE_API bool setup(Data* options_d);

// Load plugins, create modules, and complete initialization.
VE_API void init();

// Enter native exec(), leaving dispatch available for deinit() after it returns.
VE_API int  run();

// Deinitialize and destroy modules in reverse order, then stop the main loop.
VE_API void deinit();

// Request run() to return. The caller then deinitializes on the entry thread.
VE_API void requestQuit(int exit_code = 0);

// Complete command-line entry point used by the ve executable.
// Runs setup + init + run + deinit. Help returns 0, setup errors return 2.
VE_API int  exec(int argc, char** argv);

// --- queries ---

// Original argv as passed to setup() — kept for host frameworks that
// need to see the process argv, and for apps parsing their own flags. The count is
// the original argc. /ve/entry/argv holds the same tokens until
// init() erases the staging area.
VE_API std::pair<int, char**> args();

// Convenience: /ve/entry/verbose (or false pre-setup).
VE_API bool   verbose();

// Application name derived from argv[0]; used for log prefix.
VE_API const std::string& appName();

} // namespace entry

// ============================================================================
// ve::plugin - cross-platform dynamic library loading
// ============================================================================

namespace plugin {

struct Info {
    std::string path;
    std::string name;
    int         api_version = 0;
    void*       handle      = nullptr;
};

VE_API bool load(const std::string& path, bool verbose = false);
VE_API bool unload(const std::string& name, bool verbose = false);
VE_API const Vector<Info>& loaded();

} // namespace plugin

} // namespace ve
