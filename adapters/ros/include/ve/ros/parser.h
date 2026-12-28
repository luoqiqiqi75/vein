#pragma once

#include "ve/core/data.h"
#include "ve/ros/ros_global.h"

namespace ve::ros {

struct ParseRequest {
    std::string payload;
    Data* target = nullptr;
    Data* schema = nullptr;
};

using ParseFn = std::function<bool(const ParseRequest&, std::string&)>;

struct ParserDescriptor {
    std::string key;
    Strings aliases;
    std::string summary;
    ParseFn parse;
};

VE_ROS_API void registerParser(ParserDescriptor parser);
VE_ROS_API bool hasParser(const std::string& key);
VE_ROS_API bool parsePayload(const std::string& key,
                         const std::string& payload,
                         Data* target,
                         Data* schema,
                         std::string& error);
VE_ROS_API void parserInfoList(Data* out);
VE_ROS_API Strings parserKeys();

} // namespace ve::ros
