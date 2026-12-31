#pragma once

#include "ve/core/module.h"

namespace ve::qt {

class BrowserModule : public ve::Module
{
public:
    BrowserModule();

protected:
    void init() override;
    void ready() override;
    void deinit() override;
};

} // namespace ve::qt
