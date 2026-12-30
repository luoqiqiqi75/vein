#pragma once

#include "runtime.h"

namespace ve::transport {

inline std::string_view trimWs(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

inline std::string_view stripPortAndBrackets(std::string_view host_port) noexcept
{
    host_port = trimWs(host_port);
    if (host_port.empty()) return {};
    if (host_port.front() == '[') {
        auto end = host_port.find(']');
        return end == std::string_view::npos ? std::string_view{} : host_port.substr(1, end - 1);
    }
    auto colon = host_port.rfind(':');
    if (colon != std::string_view::npos && host_port.find(':') == colon) {
        return host_port.substr(0, colon);
    }
    return host_port;
}

inline bool isLoopbackHost(std::string_view host) noexcept
{
    host = stripPortAndBrackets(host);
    return iequals(host, "127.0.0.1") || iequals(host, "localhost") || host == "::1";
}

inline std::string_view originAuthority(std::string_view origin)
{
    origin = trimWs(origin);
    if (iequals(origin.substr(0, 7), "http://")) origin.remove_prefix(7);
    else if (iequals(origin.substr(0, 8), "https://")) origin.remove_prefix(8);
    else return {};
    if (origin.find_first_of("/?#@") != std::string_view::npos) return {};
    return origin;
}

inline bool sameOrigin(std::string_view host, std::string_view origin)
{
    const auto authority = originAuthority(origin);
    if (authority.empty()) return false;
    const std::string_view port = iequals(origin.substr(0, 8), "https://") ? ":443" : ":80";
    auto normalize = [port](std::string_view s) {
        if (s.size() > port.size() && s.substr(s.size() - port.size()) == port)
            s.remove_suffix(port.size());
        return s;
    };
    return iequals(normalize(host), normalize(authority));
}

inline bool matchOrigin(const std::vector<std::string>& origins, std::string_view origin) noexcept
{
    for (const auto& allowed : origins) {
        if (allowed == "*" || iequals(origin, allowed)) return true;
    }
    return false;
}

} // namespace ve::transport
