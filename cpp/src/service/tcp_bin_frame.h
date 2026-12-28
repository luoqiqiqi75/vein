#pragma once
#include "ve/service/bin_service.h"

namespace ve::service::bin {

constexpr std::size_t MAX_PAYLOAD = 64u * 1024u * 1024u;

// Only call with a complete five-byte header.
inline uint32_t payloadSize(const uint8_t* header)
{
    return static_cast<uint32_t>(header[1])
         | (static_cast<uint32_t>(header[2]) << 8)
         | (static_cast<uint32_t>(header[3]) << 16)
         | (static_cast<uint32_t>(header[4]) << 24);
}

} // namespace ve::service::bin
