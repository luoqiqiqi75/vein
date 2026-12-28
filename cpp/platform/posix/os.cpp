// ----------------------------------------------------------------------------
// platform/posix/os.cpp — POSIX OS helpers
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#include "../os.h"

#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ve::platform {

std::string homeDir()
{
    const char* home = std::getenv("HOME");
    if (home && *home) return std::string(home);
    if (auto* pw = ::getpwuid(::getuid()); pw && pw->pw_dir && *pw->pw_dir) {
        return std::string(pw->pw_dir);
    }
    return {};
}

std::string userDataDir(const std::string& app)
{
    const char* xdg = std::getenv("XDG_DATA_HOME");
    std::filesystem::path base;
    if (xdg && *xdg) {
        base = xdg;
    } else {
        std::string home = homeDir();
        base = std::filesystem::path(home.empty() ? "/tmp" : home) / ".local" / "share";
    }
    return (base / app).string();
}

bool localTime(std::time_t t, std::tm& out) noexcept
{
    return ::localtime_r(&t, &out) != nullptr;
}

bool writeFileAtomic(const std::filesystem::path& dst, std::string_view bytes, std::string& err)
{
    static std::atomic<uint64_t> tmp_seq{0};
    const unsigned long pid = static_cast<unsigned long>(::getpid());
    const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::filesystem::path tmp = dst;
    tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);

    auto cleanup = [&] {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
    };

    struct stat st{};
    const bool replacing = ::stat(dst.c_str(), &st) == 0;
    if (!replacing && errno != ENOENT) {
        err = "cannot stat: " + dst.string();
        return false;
    }
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, replacing ? 0600 : 0644);
    if (fd < 0) {
        err = "cannot write: " + dst.string();
        return false;
    }
    std::size_t written = 0;
    while (written < bytes.size()) {
        ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            cleanup();
            err = "cannot write: " + dst.string();
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    if (replacing) (void)::fchmod(fd, st.st_mode & 0777);
    const int sync_rc = ::fsync(fd);
    const int close_rc = ::close(fd);
    if (sync_rc != 0 || close_rc != 0) {
        cleanup();
        err = "cannot sync: " + dst.string();
        return false;
    }
    if (::rename(tmp.c_str(), dst.c_str()) != 0) {
        cleanup();
        err = "cannot replace: " + dst.string();
        return false;
    }
    return true;
}

const char* librarySuffix() noexcept
{
#ifdef __APPLE__
    return ".dylib";
#else
    return ".so";
#endif
}

void* openLibrary(const std::string& path, std::string& err)
{
    void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        const char* msg = ::dlerror();
        err = std::string("dlopen failed (") + (msg ? msg : "unknown error") + ")";
        return nullptr;
    }
    return handle;
}

void closeLibrary(void* handle)
{
    if (handle) ::dlclose(handle);
}

void setCloseOnExec(int fd) noexcept
{
    if (fd < 0) return;
    int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

} // namespace ve::platform
