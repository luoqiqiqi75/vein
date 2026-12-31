// ----------------------------------------------------------------------------
// schema.h — YAML serialization for Var / Data / Asset (ve::schema::YamlS)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/schema.h"
#include "ve/ros/global.h"

namespace ve::ros::yaml {

VE_ROS_API std::string encode(const Var& v);
VE_ROS_API std::string encode(const Data* d);
VE_ROS_API Var         decode(const std::string& yaml_str);
VE_ROS_API bool        decode(const std::string& yaml_str, Var& out, std::string& error);

} // namespace ve::ros::yaml

namespace ve::schema {

// YAML's compact form is flow style ({a: 1, b: [2, 3]}).
struct YamlS
{
    struct ExportOptions
    {
        int  indent = 2;
        bool flow   = false;

        VE_ROS_API static ExportOptions fromData(const Data* opts);
    };

    static ExportOptions compact() { return {2, true}; }

    template<typename Node>
    static std::string fromNode(const Node* node, int indent = 2)
    {
        return fromNode(node, ExportOptions{indent, false});
    }

    template<typename Node>
    static std::string fromNode(const Node* node, const ExportOptions& options)
    {
        return emitYaml(VarS::fromNode(node), options);
    }

    static std::string fromAsset(const Asset* a, int indent = 2) { return fromNode(a, indent); }
    static std::string fromAsset(const Asset* a, const ExportOptions& options) { return fromNode(a, options); }

    VE_ROS_API static Asset::Pack toAsset(const std::string& data, bool with_checksum = false, bool auto_ignore = false);

    VE_ROS_API static std::string fromData(const Data* d, int indent = 2);
    VE_ROS_API static std::string fromData(const Data* d, const ExportOptions& options);
    VE_ROS_API static bool        toData(Data* d, const std::string& data);
    VE_ROS_API static bool        toData(Data* d, const std::string& data, int copy_flags);

private:
    VE_ROS_API static std::string emitYaml(const Var& value, const ExportOptions& options);
};

} // namespace ve::schema
