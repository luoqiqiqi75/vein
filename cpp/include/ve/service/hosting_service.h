// ----------------------------------------------------------------------------
// hosting_service.h — Static file hosting and HTTP reverse proxy
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"

namespace ve {

class Data;

namespace service {

class VE_API HostingServer
{
public:
    explicit HostingServer(Data* node);
    ~HostingServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
