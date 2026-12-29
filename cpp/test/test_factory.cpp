#include "ve_test.h"
#include <ve/core/command.h>
#include <ve/core/module.h>

using namespace ve;

VE_TEST(factory_names_are_normalized_before_lookup)
{
    VE_ASSERT(&factory::at("/cmd") == &command::factory());
    VE_ASSERT(&factory::at("//service//op/") == &factory::at("service/op"));
    VE_ASSERT(&factory::at("/") == &factory::at(""));
    VE_ASSERT_EQ(factory::at("//service//op/").assetPath("get"),
                 std::string("ve/factory/service/op/get"));
}

VE_TEST(command_registration_replaces_the_handler_at_the_same_path)
{
    Factory f("_test_replace");
    Loop loop;
    auto* first = command::reg(f, "job.run", [] { return 1; }, "first", &loop);
    VE_ASSERT(command::create(f, "job.run").loop() == &loop);
    command::reg(f, "job.run.loop.detail", [] { return 3; });
    auto* second = command::reg(f, "job/run", [] { return 2; }, "second");
    VE_ASSERT(first && second == first);
    VE_ASSERT_EQ(command::create(f, "job.run").run().outputData()->getInt(), 2);
    VE_ASSERT_EQ(command::description(f, "job.run"), std::string("second"));
    VE_ASSERT(!command::create(f, "job.run").loop());
    VE_ASSERT((f.keys() == Strings{"job.run", "job.run.loop.detail"}));
    command::reg(f, "job.run", [] { return 4; });
    VE_ASSERT(command::description(f, "job.run").empty());
    VE_ASSERT_EQ(command::create(f, "job.run.loop.detail").run().outputData()->getInt(), 3);
    command::reg(f, "job.loop", [] { return 5; });
    command::reg(f, "job", [] { return 6; });
    VE_ASSERT_EQ(command::create(f, "job.loop").run().outputData()->getInt(), 5);
    f.data()->erase("job");
}

VE_TEST(module_registration_uses_the_latest_priority_and_explicit_version)
{
    const std::string key = "_test_duplicate.driver";
    module::reg<Module>(key, 42, 7);
    module::reg<Module>(key, 99, 8);
    auto* entry = module::factory().entry(key);
    VE_ASSERT(entry && entry->get("priority").toInt() == 99);
    VE_ASSERT_EQ(version::number(key), 8);
    module::reg<Module>(key);
    VE_ASSERT(entry && entry->get("priority").toInt(100) == 100);
    VE_ASSERT_EQ(version::number(key), 8);
    module::factory().data()->erase("_test_duplicate");
    data::root()->erase("ve/factory/version/_test_duplicate");
}

VE_TEST(version_is_one_live_integer_for_modules_and_plugins)
{
    const std::string key = "_test_version.driver";
    module::reg<Module>(key, 42, 7);
    auto* entry = module::factory().entry(key);
    VE_ASSERT(entry && !entry->find("version"));
    auto* value = data::root()->find("ve/factory/version/_test_version/driver");
    VE_ASSERT(value && value->get().isInt());
    VE_ASSERT_EQ(version::number(key), 7);
    VE_ASSERT(version::check(key, 7) && !version::check(key, 8));
    version::reg("_test_version/driver", 8);
    VE_ASSERT_EQ(version::number(key), 8);
    VE_ASSERT(value && value->get().toInt() == 8);
    if (value) value->set(9);
    VE_ASSERT_EQ(version::number(key), 9);
    if (value) value->set("10");
    VE_ASSERT_EQ(version::number(key), 0);
    data::root()->erase("ve/factory/version/_test_version");
    VE_ASSERT_EQ(version::number(key), 0);
    VE_ASSERT(!version::check(key, 1));
    VE_ASSERT(!data::root()->find("ve/factory/version/_test_version"));
    module::factory().data()->erase("_test_version");
}
