#include "node_protocol.h"
#include "message_pack_schema.h"
#include "ve/core/impl/json.h"
#include "ve/core/schema.h"

namespace ve::service {

NodeProtocol::NodeProtocol(const Data* endpoint)
{
    const auto format = endpoint->get("config/schema").toString("json");
    if (format == "json") _schema = Schema::Json;
    else if (format == "msgpack") _schema = Schema::MessagePack;
    else if (format == "bin") _schema = Schema::Bin;
    else _schema = Schema::Invalid;
}

const char* NodeProtocol::contentType() const
{
    if (_schema == Schema::Json) return "application/json";
    if (_schema == Schema::MessagePack) return "application/msgpack";
    return "application/octet-stream";
}

bool NodeProtocol::decode(Data* out, const std::string& payload) const
{
    if (_schema == Schema::Json) return schema::toData<schema::JsonS>(out, payload);
    const auto* ptr = reinterpret_cast<const uint8_t*>(payload.data());
    if (_schema == Schema::Bin) return schema::toData<schema::BinS>(out, ptr, payload.size());
    return _schema == Schema::MessagePack &&
           schema::toData<schema::MessagePackS>(out, ptr, payload.size()) &&
           schema::VarS::containerType(out) == Var::DICT;
}

std::string NodeProtocol::encode(const Data& data) const
{
    if (_schema == Schema::Json) return schema::fromData<schema::JsonS>(&data, schema::JsonS::compact());
    const auto bytes = _schema == Schema::MessagePack
        ? schema::fromData<schema::MessagePackS>(&data)
        : schema::fromData<schema::BinS>(&data);
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::string NodeProtocol::encode(const Var& event) const
{
    if (_schema == Schema::Json) return impl::json::stringify(event);
    if (_schema == Schema::MessagePack) {
        const auto payload = schema::MessagePackS::fromVar(event);
        return {reinterpret_cast<const char*>(payload.data()), payload.size()};
    }
    Data data;
    schema::VarS::toData(&data, event);
    return encode(data);
}

} // namespace ve::service
