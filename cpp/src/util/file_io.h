// file_io.h — sandboxed file I/O under ve/core/config/file_io/data_root
#pragma once

#include "ve/core/command.h"
#include "ve/core/data.h"
#include "platform/os.h"
#include "session.h"

#include <filesystem>
#include <fstream>

namespace ve::file_io {

inline Result resolve(const std::string& raw_file, bool create_root, std::filesystem::path& out_path)
{
    namespace fs = std::filesystem;
    const std::string expanded = platform::expandHome(raw_file);
    const Data* dr = data::root()->find("ve/core/config/file_io/data_root");
    const std::string data_root_str = dr ? dr->getString() : std::string{};
    if (data_root_str.empty()) {
        out_path = fs::u8path(expanded);
        return Result::ok();
    }
    const fs::path root_path = fs::u8path(platform::expandHome(data_root_str));
    std::error_code ec;
    if (create_root) fs::create_directories(root_path, ec);
    const fs::path root_canon = fs::weakly_canonical(root_path, ec);
    if (ec) return Result::fail("invalid data_root: " + data_root_str);

    const fs::path req = fs::u8path(expanded);
    const fs::path full = req.is_absolute() ? req : (root_canon / req);
    const fs::path canon = fs::weakly_canonical(full, ec);
    if (ec) return Result::fail(service::ERR_INVALID, "invalid file path: " + raw_file);

    auto r_it = root_canon.begin(), r_end = root_canon.end();
    auto c_it = canon.begin(),      c_end = canon.end();
    for (; r_it != r_end; ++r_it, ++c_it) {
        if (c_it == c_end || *r_it != *c_it) {
            return Result::fail(service::ERR_INVALID, "file path outside data_root");
        }
    }
    out_path = canon;
    return Result::ok();
}

inline Result readBytes(const std::string& raw_file, std::string& out)
{
    std::filesystem::path src;
    if (auto r = resolve(raw_file, false, src); r.isError()) return r;
    std::ifstream ifs(src, std::ios::binary);
    if (!ifs) return Result::fail("cannot read: " + raw_file);
    out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (ifs.bad()) return Result::fail("cannot read: " + raw_file);
    return Result::ok();
}

inline Result writeBytes(const std::string& raw_file, std::string_view bytes)
{
    std::filesystem::path dst;
    if (auto r = resolve(raw_file, true, dst); r.isError()) return r;
    auto parent = dst.parent_path();
    std::error_code ec;
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    if (ec) return Result::fail("cannot create directory: " + parent.string() + ": " + ec.message());
    std::string write_err;
    if (!platform::writeFileAtomic(dst, bytes, write_err)) return Result::fail(write_err);
    return Result::ok();
}

} // namespace ve::file_io
