// ----------------------------------------------------------------------------
// platform/unsupported/os.cpp — fallback OS helpers
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#include "../os.h"

#include <cstdlib>
#include <fstream>
#include <mutex>

namespace ve::platform {

std::string homeDir()
{
    const char* home = std::getenv("HOME");
    return (home && *home) ? std::string(home) : std::string{};
}

std::string userDataDir(const std::string&)
{
    return {};
}

bool localTime(std::time_t t, std::tm& out) noexcept
{
    static std::mutex mtx;
    std::lock_guard<std::mutex> lk(mtx);
    std::tm* p = std::localtime(&t);
    if (!p) return false;
    out = *p;
    return true;
}

bool writeFileAtomic(const std::filesystem::path& dst, std::string_view bytes, std::string& err)
{
    static std::atomic<uint64_t> tmp_seq{0};
    std::filesystem::path tmp = dst;
    tmp += ".tmp." + std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));

    std::ofstream ofs(tmp, std::ios::binary);
    if (!ofs) {
        err = "cannot write: " + dst.string();
        return false;
    }
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ofs.close();
    if (!ofs) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        err = "cannot write: " + dst.string();
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        err = "cannot replace: " + dst.string();
        return false;
    }
    return true;
}

const char* librarySuffix() noexcept { return ""; }

void* openLibrary(const std::string&, std::string& err)
{
    err = "dynamic library loading unsupported on this platform";
    return nullptr;
}

void closeLibrary(void*) {}

void setCloseOnExec(int) noexcept {}

} // namespace ve::platform
