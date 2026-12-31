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

VE_TEST(command_keys_follow_tree_order)
{
    Factory f("_test_order");
    command::reg(f, "repo.push", [] {});
    command::reg(f, "about", [] {});
    auto* add = command::reg(f, "//repo//add/", [] {});
    auto* repo = command::reg(f, "repo", [] {}, "repo");
    VE_ASSERT((f.keys() == Strings{"repo", "repo.push", "repo.add", "about"}));
    VE_ASSERT(repo->reorder(0, 1));
    VE_ASSERT(command::reg(f, "repo.add", [] {}) == add);
    VE_ASSERT((f.keys() == Strings{"repo", "repo.add", "repo.push", "about"}));
    f.data()->clear();
}

VE_TEST(command_runtime_metadata_is_separate_from_subcommands)
{
    Factory f("_test_metadata");
    Loop loop;
    command::reg(f, "job.instruction", [] { return 1; });
    command::reg(f, "job.loop", [] { return 2; });
    auto* job = command::reg(f, "job", [] {}, "original", &loop);
    VE_ASSERT(job->get("_instruction/description").toString() == "original");
    VE_ASSERT(job->get("_loop").as<Loop*>() == &loop);
    command::reg(f, "job", [] {});
    VE_ASSERT(!job->find("_instruction") && !job->find("_loop"));
    VE_ASSERT_EQ(command::create(f, "job.instruction").run().outputData()->getInt(), 1);
    VE_ASSERT_EQ(command::create(f, "job.loop").run().outputData()->getInt(), 2);
    VE_ASSERT((f.keys() == Strings{"job", "job.instruction", "job.loop"}));
    f.data()->clear();
}

VE_TEST(factory_unreg_and_unreg_all_asset_semantics)
{
    Factory f("_test_unreg");
    Loop loop;

    // Mount Asset instruction shard for group "grp" and child group "grp.sub".
    VE_ASSERT(f.mount("grp", schema::JsonS::toAsset(R"({
        "a": { "instruction": { "description": "Asset doc A" } },
        "b": { "instruction": { "description": "Asset doc B" } }
    })")));
    VE_ASSERT(f.mount("grp.sub", schema::JsonS::toAsset(R"({
        "c": { "instruction": { "description": "Asset doc C" } }
    })")));

    command::reg(f, "grp", [] { return 0; }, "Data override grp", &loop);
    command::reg(f, "grp.a", [] { return 1; }, "", &loop);
    command::reg(f, "grp.b", [] { return 2; });
    command::reg(f, "grp.sub.c", [] { return 3; });

    // Single unreg on parent command clears its callable/_instruction/_loop, keeps children and Asset.
    VE_ASSERT(command::unreg(f, "grp"));
    VE_ASSERT(!f.has("grp"));
    VE_ASSERT(!f.entry("grp")->find("_instruction"));
    VE_ASSERT(!f.entry("grp")->find("_loop"));
    VE_ASSERT(f.has("grp.a") && f.has("grp.b") && f.has("grp.sub.c"));
    VE_ASSERT(asset::mounted(f.assetPath("grp")));

    // Single unreg on non-callable namespace returns false and does not touch children or Asset.
    VE_ASSERT(!command::unreg(f, "grp"));
    VE_ASSERT(f.has("grp.a"));

    // Single unreg on leaf removes leaf, leaves sibling and Asset mounted.
    VE_ASSERT(command::unreg(f, "grp.a"));
    VE_ASSERT(!f.has("grp.a"));
    VE_ASSERT(f.entry("grp.a") == nullptr);
    VE_ASSERT(asset::mounted(f.assetPath("grp")));
    // Re-registering grp.a still resolves untouched Asset description.
    command::reg(f, "grp.a", [] { return 10; });
    VE_ASSERT_EQ(command::description(f, "grp.a"), std::string("Asset doc A"));

    // Group unregAll("grp.sub") erases Data subtree AND unmounts "grp.sub" Asset shard only.
    VE_ASSERT(command::unregAll(f, "grp.sub"));
    VE_ASSERT(!f.has("grp.sub.c"));
    VE_ASSERT(f.entry("grp.sub") == nullptr);
    VE_ASSERT(!asset::mounted(f.assetPath("grp.sub")));
    VE_ASSERT(asset::mounted(f.assetPath("grp")));
    VE_ASSERT(f.has("grp.a") && f.has("grp.b"));

    // Group unregAll("grp") erases remaining subtree, prunes "grp", and unmounts "grp" Asset shard.
    VE_ASSERT(command::unregAll(f, "grp"));
    VE_ASSERT(!f.has("grp.a") && !f.has("grp.b"));
    VE_ASSERT(f.entry("grp") == nullptr);
    VE_ASSERT(!asset::mounted(f.assetPath("grp")));
    VE_ASSERT(!command::unregAll(f, "grp"));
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
    if (value) value->set(9.5);
    VE_ASSERT_EQ(version::number(key), 0);
    if (value) value->set("10");
    VE_ASSERT_EQ(version::number(key), 0);
    data::root()->erase("ve/factory/version/_test_version");
    VE_ASSERT_EQ(version::number(key), 0);
    VE_ASSERT(!version::check(key, 1));
    VE_ASSERT(!data::root()->find("ve/factory/version/_test_version"));
    module::factory().data()->erase("_test_version");
}
