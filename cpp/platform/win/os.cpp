// ----------------------------------------------------------------------------
// platform/win/os.cpp — Win32 OS helpers
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#include "../os.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <io.h>
#include <process.h>

#pragma comment(lib, "shell32.lib")

#include <cstdio>
#include <cstdlib>

namespace ve::platform {

std::string homeDir()
{
    const char* home = std::getenv("USERPROFILE");
    return (home && *home) ? std::string(home) : std::string{};
}

std::string userDataDir(const std::string& app)
{
    PWSTR wpath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &wpath))) {
        std::filesystem::path base(wpath);
        CoTaskMemFree(wpath);
        return (base / app).string();
    }
    return {};
}

bool localTime(std::time_t t, std::tm& out) noexcept
{
    return localtime_s(&out, &t) == 0;
}

bool writeFileAtomic(const std::filesystem::path& dst, std::string_view bytes, std::string& err)
{
    static std::atomic<uint64_t> tmp_seq{0};
    const unsigned long pid = static_cast<unsigned long>(_getpid());
    const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::filesystem::path tmp = dst;
    tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);

    auto cleanup = [&] {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
    };

    FILE* fp = _wfopen(tmp.wstring().c_str(), L"wb");
    if (!fp) {
        err = "cannot write: " + dst.string();
        return false;
    }
    bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size();
    if (ok) ok = (std::fflush(fp) == 0);
    if (ok) ok = (_commit(_fileno(fp)) == 0);
    if (std::fclose(fp) != 0) ok = false;
    if (!ok) {
        cleanup();
        err = "cannot write: " + dst.string();
        return false;
    }
    if (!MoveFileExW(tmp.wstring().c_str(), dst.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        cleanup();
        err = "cannot replace: " + dst.string();
        return false;
    }
    return true;
}

const char* librarySuffix() noexcept { return ".dll"; }

void* openLibrary(const std::string& path, std::string& err)
{
    auto native = std::filesystem::u8path(path);
    HMODULE mod = LoadLibraryW(native.c_str());
    DWORD code = mod ? 0 : GetLastError();
    if (!mod && !native.has_parent_path()) {
        std::vector<wchar_t> executable(32768);
        DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        if (length && length < executable.size()) {
            auto full = std::filesystem::path(std::wstring(executable.data(), length)).parent_path() / native;
            mod = LoadLibraryW(full.c_str());
            if (mod) code = 0;
            else code = GetLastError();
        }
    }
    if (!mod) {
        err = "LoadLibrary failed (error " + std::to_string(code) + ")";
        return nullptr;
    }
    return static_cast<void*>(mod);
}

void closeLibrary(void* handle)
{
    if (handle) FreeLibrary(static_cast<HMODULE>(handle));
}

void setCloseOnExec(int fd) noexcept
{
    if (fd < 0) return;
    SetHandleInformation(reinterpret_cast<HANDLE>(static_cast<intptr_t>(fd)), HANDLE_FLAG_INHERIT, 0);
}

} // namespace ve::platform
