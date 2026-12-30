#pragma once

#include "ve/core/data.h"

namespace ve::service {

// The schema encodes one envelope. Each transport supplies its own message boundaries.
class NodeProtocol
{
public:
    explicit NodeProtocol(const Data* endpoint);
    bool valid() const { return _schema != Schema::Invalid; }
    bool binary() const { return _schema != Schema::Json; }
    const char* contentType() const;
    bool decode(Data* out, const std::string& payload) const;
    std::string encode(const Data& data) const;
    std::string encode(const Var& event) const;

private:
    enum class Schema { Json, MessagePack, Bin, Invalid };
    Schema _schema;
};

} // namespace ve::service
