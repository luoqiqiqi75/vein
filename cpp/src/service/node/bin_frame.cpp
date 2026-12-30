#include "bin_frame.h"
#include "message_pack_schema.h"

namespace ve {
namespace service {
namespace bin {

namespace {

template<typename Buffer>
void setHeader(Buffer& frame, uint8_t flag, uint32_t length)
{
    frame[0] = flag;
    for (int i = 0; i < 4; ++i) frame[1 + i] = static_cast<uint8_t>(length >> (8 * i));
}

} // namespace

std::string wrap(uint8_t flag, std::string_view payload)
{
    std::string frame(FRAME_HEADER_SIZE, '\0');
    setHeader(frame, flag, static_cast<uint32_t>(payload.size()));
    frame.append(payload);
    return frame;
}

Bytes encodeFrame(uint8_t flag, const Var& payload)
{
    auto body = schema::MessagePackS::fromVar(payload);
    Bytes frame;
    frame.reserve(FRAME_HEADER_SIZE + body.size());
    frame.resize(FRAME_HEADER_SIZE);
    setHeader(frame, flag, static_cast<uint32_t>(body.size()));
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

bool tryPopFrame(Bytes& buf, uint8_t& flag, Var& outVar)
{
    if (buf.size() < FRAME_HEADER_SIZE) {
        return false;
    }
    flag = buf[0];
    const auto len = payloadSize(buf.data());

    if (len > buf.size() - FRAME_HEADER_SIZE) {
        return false;
    }

    if (!schema::MessagePackS::toVar(buf.data() + FRAME_HEADER_SIZE, len, outVar))
        outVar = Var{};

    buf.erase(buf.begin(), buf.begin() + FRAME_HEADER_SIZE + len);
    return true;
}

} // namespace bin
} // namespace service
} // namespace ve
