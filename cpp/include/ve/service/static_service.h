// ----------------------------------------------------------------------------
// static_service.h — Static file hosting and HTTP reverse proxy
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"
#include <string>

namespace ve {

class Data;

namespace service {

class VE_API StaticServer
{
public:
    explicit StaticServer(const Data* config_d);
    ~StaticServer();

    void addMount(const std::string& prefix, const std::string& root,
                  const std::string& defaultFile = "index.html",
                  bool spaFallback = false);

    void addMountProxy(const std::string& mountPrefix,
                       const std::string& proxyPrefix,
                       const std::string& target);

    bool updateMountProxy(const std::string& mountPrefix,
                          const std::string& proxyPrefix,
                          const std::string& target);

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
