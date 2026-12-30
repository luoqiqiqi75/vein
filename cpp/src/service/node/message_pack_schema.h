#pragma once

#include "ve/core/data.h"
#include "ve/core/impl/bin.h"
#include "ve/core/schema.h"

namespace ve::schema {

// A node-service message contains exactly one MessagePack value.
// Transport framing belongs to the connection, outside the schema.
struct MessagePackS
{
    using ExportOptions = VarS::ExportOptions;

    static Bytes fromVar(const Var& value)
    {
        Bytes bytes;
        impl::bin::writeVar(value, bytes);
        return bytes;
    }

    static bool toVar(const uint8_t* bytes, std::size_t size, Var& value)
    {
        if (!bytes || !size) return false;
        const auto* end = bytes + size;
        auto decoded = impl::bin::readVar(bytes, end);
        if (bytes != end) return false;
        value = std::move(decoded);
        return true;
    }

    template<typename NodeT>
    static Bytes fromNode(const NodeT* node, const ExportOptions& options = {})
    {
        return fromVar(VarS::fromNode(node, options));
    }

    static Bytes fromData(const Data* data, const ExportOptions& options = {})
    {
        return fromNode(data, options);
    }

    static Bytes fromAsset(const Asset* asset, const ExportOptions& options = {})
    {
        return fromNode(asset, options);
    }

    static bool toData(Data* out, const uint8_t* bytes, std::size_t size, int flags = Data::COPY_DEFAULT)
    {
        Var value;
        return toVar(bytes, size, value) && VarS::toData(out, value, flags);
    }

    static Asset::Pack toAsset(const uint8_t* bytes, std::size_t size)
    {
        Var value;
        return toVar(bytes, size, value) ? VarS::toAsset(value) : Asset::Pack{};
    }
};

} // namespace ve::schema
