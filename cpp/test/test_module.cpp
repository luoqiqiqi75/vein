#include "ve_test.h"
#include <ve/core/module.h>
#include <sstream>

// Keep a consumer-side reference to the public global operator in shared builds.
VE_TEST(module_state_stream_operator)
{
    std::ostringstream stream;
    stream << ve::Module::READY;
    VE_ASSERT_EQ(stream.str(), std::string("READY"));
}
