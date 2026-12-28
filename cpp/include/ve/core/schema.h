// ----------------------------------------------------------------------------
// schema.h — Format-based Data/Asset serialization and runtime format registry
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "asset.h"

namespace ve {

class Data;

// --- Format structs --------------------------------------------------------
// Each format exposes:
//   fromNode(const Data* | const Asset*, ...) -> export either Node type directly
//   fromData / fromAsset                      -> inline aliases forwarding to fromNode
//   toData(Data*, ...)                        -> import/merge into an existing Data node
//   toAsset(...)                              -> parse into a new immutable Asset::Pack

namespace schema {

struct JsonS
{
    struct ExportOptions
    {
        int         indent      = 2;     // spaces per level
        bool        auto_ignore = true;  // skip "_"-prefixed children
        std::string newline     = "\n";  // between lines; "" = single-line output
        std::string tail        = "\n";  // appended once after the document
        int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children
        int         decimal_places = -1; // <0 = shortest roundtrip; otherwise fractional digits (capped at 324), trim zeros; abs>=1e15 stays shortest
        double      zero_epsilon = 0.0;  // finite >0: abs(double) <= epsilon exports as 0, before rounding

        // Read fields from opts children by name; null = defaults.
        VE_API static ExportOptions fromData(const Data* opts);
    };
    // Single-line, no trailing newline: for framed transports.
    static ExportOptions compact() { return {0, true, "", "", -1}; }

    VE_API static std::string fromNode(const Data* d, int indent = 2);
    VE_API static std::string fromNode(const Data* d, const ExportOptions& options);
    VE_API static std::string fromNode(const Asset* a, int indent = 2);
    VE_API static std::string fromNode(const Asset* a, const ExportOptions& options);
    static std::string        fromData(const Data* d, int indent = 2) { return fromNode(d, indent); }
    static std::string        fromData(const Data* d, const ExportOptions& options) { return fromNode(d, options); }
    static std::string        fromAsset(const Asset* a, int indent = 2) { return fromNode(a, indent); }
    static std::string        fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
    VE_API static Asset::Pack toAsset(const std::string& data, bool with_checksum = false, bool auto_ignore = false);
};

struct BinS
{
    struct ExportOptions
    {
        bool auto_ignore = true;
        bool compress    = false;
        bool checksum    = false;

        VE_API static ExportOptions fromData(const Data* opts);
    };

    VE_API static Bytes       fromNode(const Data* d);
    VE_API static Bytes       fromNode(const Data* d, const ExportOptions& options);
    VE_API static Bytes       fromNode(const Asset* a);
    VE_API static Bytes       fromNode(const Asset* a, const ExportOptions& options);
    static Bytes              fromData(const Data* d) { return fromNode(d); }
    static Bytes              fromData(const Data* d, const ExportOptions& options) { return fromNode(d, options); }
    static Bytes              fromAsset(const Asset* a) { return fromNode(a); }
    static Bytes              fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }
    VE_API static bool        toData(Data* d, const uint8_t* data, size_t len);
    VE_API static bool        toData(Data* d, const uint8_t* data, size_t len, int copy_flags);
    VE_API static Asset::Pack toAsset(const uint8_t* data, size_t len);
    static Asset::Pack        toAsset(const Bytes& data) { return toAsset(data.data(), data.size()); }
};

struct XmlS
{
    struct ExportOptions
    {
        int         indent      = 2;
        bool        auto_ignore = true;
        std::string newline     = "\n";
        std::string tail        = "\n";
        int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children

        VE_API static ExportOptions fromData(const Data* opts);
    };
    static ExportOptions compact() { return {0, true, "", "", -1}; }

    VE_API static std::string fromNode(const Data* d, int indent = 2);
    VE_API static std::string fromNode(const Data* d, const ExportOptions& options);
    VE_API static std::string fromNode(const Asset* a, int indent = 2);
    VE_API static std::string fromNode(const Asset* a, const ExportOptions& options);
    static std::string        fromData(const Data* d, int indent = 2) { return fromNode(d, indent); }
    static std::string        fromData(const Data* d, const ExportOptions& options) { return fromNode(d, options); }
    static std::string        fromAsset(const Asset* a, int indent = 2) { return fromNode(a, indent); }
    static std::string        fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
    VE_API static Asset::Pack toAsset(const std::string& data, bool with_checksum = false, bool auto_ignore = false);
};

struct VarS
{
    struct ExportOptions {
        bool auto_ignore = true;
        int  depth       = -1;  // -1 = unlimited, 0 = own value only, 1 = direct children
    };

    VE_API static Var::Type   containerType(const Data* d);
    VE_API static Var         fromNode(const Data* d);
    VE_API static Var         fromNode(const Data* d, const ExportOptions& options);
    VE_API static Var         fromNode(const Asset* a);
    VE_API static Var         fromNode(const Asset* a, const ExportOptions& options);
    static Var                fromData(const Data* d) { return fromNode(d); }
    static Var                fromData(const Data* d, const ExportOptions& options) { return fromNode(d, options); }
    static Var                fromAsset(const Asset* a) { return fromNode(a); }
    static Var                fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }
    VE_API static bool        toData(Data* d, const Var& data);
    VE_API static bool        toData(Data* d, const Var& data, int copy_flags);
    VE_API static Asset::Pack toAsset(const Var& data, bool with_checksum = false, bool auto_ignore = false);
};

struct MdS
{
    struct ExportOptions
    {
        bool auto_ignore = true;
        int  depth       = -1;  // -1 = unlimited, 0 = preamble only, 1 = top headings

        VE_API static ExportOptions fromData(const Data* opts);
    };

    VE_API static std::string fromNode(const Data* d);
    VE_API static std::string fromNode(const Data* d, const ExportOptions& options);
    VE_API static std::string fromNode(const Asset* a);
    VE_API static std::string fromNode(const Asset* a, const ExportOptions& options);
    static std::string        fromData(const Data* d) { return fromNode(d); }
    static std::string        fromData(const Data* d, const ExportOptions& options) { return fromNode(d, options); }
    static std::string        fromAsset(const Asset* a) { return fromNode(a); }
    static std::string        fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
    VE_API static Asset::Pack toAsset(const std::string& data, bool with_checksum = false, bool auto_ignore = false);
};

// --- Convenience wrappers --------------------------------------------------

template<typename Format, typename NodeT, typename... Args>
auto fromNode(const NodeT* n, Args&&... args)
    -> decltype(Format::fromNode(n, std::forward<Args>(args)...))
{
    return Format::fromNode(n, std::forward<Args>(args)...);
}

template<typename Format, typename... Args>
auto fromData(const Data* d, Args&&... args)
    -> decltype(Format::fromData(d, std::forward<Args>(args)...))
{
    return Format::fromData(d, std::forward<Args>(args)...);
}

template<typename Format, typename... Args>
auto fromAsset(const Asset* a, Args&&... args)
    -> decltype(Format::fromAsset(a, std::forward<Args>(args)...))
{
    return Format::fromAsset(a, std::forward<Args>(args)...);
}

template<typename Format, typename... Args>
bool toData(Data* d, Args&&... args)
{
    return Format::toData(d, std::forward<Args>(args)...);
}

template<typename Format, typename... Args>
Asset::Pack toAsset(Args&&... args)
{
    return Format::toAsset(std::forward<Args>(args)...);
}

// --- Runtime format registry ---------------------------------------------

struct VE_API SchemaFormatHandler
{
    std::function<std::string(const Data* d, const Data* opts)>   fromDataFn;
    std::function<bool(Data*, const std::string&)>                toDataFn;
    std::function<std::string(const Asset* a, const Data* opts)>  fromAssetFn = {};
    std::function<Asset::Pack(const std::string&)>                toAssetFn   = {};
};

VE_API void registerSchemaFormat(const std::string& name, SchemaFormatHandler handler);
VE_API bool hasSchemaFormat(const std::string& name);
VE_API std::vector<std::string> schemaFormatNames();
// opts: format-specific export options as child nodes; null = defaults.
VE_API std::string schemaFromNode(const std::string& name, const Data* d, const Data* opts = nullptr);
VE_API std::string schemaFromNode(const std::string& name, const Asset* a, const Data* opts = nullptr);
inline std::string schemaFromData(const std::string& name, const Data* d, const Data* opts = nullptr)
{ return schemaFromNode(name, d, opts); }
inline std::string schemaFromAsset(const std::string& name, const Asset* a, const Data* opts = nullptr)
{ return schemaFromNode(name, a, opts); }
VE_API bool        schemaToData(const std::string& name, Data* d, const std::string& data);
VE_API Asset::Pack schemaToAsset(const std::string& name, const std::string& data);

} // namespace schema
} // namespace ve
