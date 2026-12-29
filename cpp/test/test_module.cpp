#include "ve_test.h"
#include <ve/core/module.h>
#include <sstream>

VE_TEST(module_lookup_does_not_create_missing_paths)
{
    auto& factory = ve::module::factory();
    VE_ASSERT(ve::module::instance("_test_missing.child") == nullptr);
    VE_ASSERT(!factory.find("_test_missing"));
}

// Keep a consumer-side reference to the public global operator in shared builds.
VE_TEST(module_state_stream_operator)
{
    std::ostringstream stream;
    stream << ve::Module::READY;
    VE_ASSERT_EQ(stream.str(), std::string("READY"));
}
