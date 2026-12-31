// ----------------------------------------------------------------------------
// test_yaml_schema.cpp — ve::schema::YamlS and ve::ros::yaml unit tests
// ----------------------------------------------------------------------------

#include "ve_test.h"

#include "ve/core/data.h"
#include "ve/ros/schema.h"

using namespace ve;

VE_TEST(yaml_schema_data_and_asset_roundtrip) {
    using namespace ve::schema;

    const std::string text = "items: [1, 2]\nmode: idle\nempty: {}\nempty_list: []\n";

    Data root;
    VE_ASSERT(toData<YamlS>(&root, text));
    VE_ASSERT_EQ(root.get("items/#0").toInt(), 1);
    VE_ASSERT_EQ(root.get("items/#1").toInt(), 2);
    VE_ASSERT_EQ(root.get("mode").toString(), std::string("idle"));
    VE_ASSERT(VarS::containerType(root.find("empty")) == Var::DICT);
    VE_ASSERT(VarS::containerType(root.find("empty_list")) == Var::LIST);

    auto pack = toAsset<YamlS>(text);
    VE_ASSERT(pack);
    VE_ASSERT_EQ(pack->get("items/#1").toInt(), 2);
    VE_ASSERT_EQ(fromAsset<YamlS>(pack.root()), fromNode<YamlS>(&root));
    VE_ASSERT_EQ(fromNode<YamlS>(pack.root(), YamlS::compact()), fromData<YamlS>(&root, YamlS::compact()));

    VE_ASSERT(hasSchemaFormat("yaml"));
    auto restored = schemaToAsset("yaml", schemaFromAsset("yaml", pack.root()));
    VE_ASSERT(restored);
    VE_ASSERT_EQ(restored->get("mode").toString(), std::string("idle"));
    VE_ASSERT_EQ(restored->get("items/#0").toInt(), 1);
    VE_ASSERT(VarS::fromNode(restored->find("empty")).isDict());
    VE_ASSERT(VarS::fromNode(restored->find("empty_list")).isList());

    Data compact_opts;
    compact_opts.set("flow", true);
    const std::string flow_yaml = schemaFromData("yaml", &root, &compact_opts);
    VE_ASSERT_EQ(flow_yaml, fromData<YamlS>(&root, YamlS::compact()));
    VE_ASSERT(flow_yaml.find('\n') == std::string::npos);

    Data imported;
    VE_ASSERT(schemaToData("yaml", &imported, flow_yaml));
    VE_ASSERT_EQ(imported.get("mode").toString(), std::string("idle"));
    VE_ASSERT_EQ(imported.get("items/#1").toInt(), 2);
    VE_ASSERT(VarS::containerType(imported.find("empty")) == Var::DICT);
    VE_ASSERT(VarS::containerType(imported.find("empty_list")) == Var::LIST);
}

VE_TEST(yaml_scalar_types_and_quoted_string_roundtrip) {
    const std::string text =
        "flag_t: true\n"
        "flag_f: false\n"
        "count: -42\n"
        "hex_val: 0x10\n"
        "ratio: 3.25\n"
        "sci: 1.5e-2\n"
        "nothing: null\n"
        "tilde: ~\n"
        "plain_str: /chatter\n"
        "version_str: 1.2.3\n"
        "word_yes: yes\n"
        "word_inf: inf\n"
        "quoted_bool: \"true\"\n"
        "quoted_int: \"123\"\n"
        "quoted_float: \"3.14\"\n"
        "quoted_null: \"null\"\n"
        "empty_str: \"\"\n";

    Var decoded;
    std::string error;
    VE_ASSERT(ros::yaml::decode(text, decoded, error));
    VE_ASSERT(error.empty());
    VE_ASSERT(decoded.isDict());

    const auto& dict = decoded.toDict();
    VE_ASSERT(dict.value("flag_t").isBool());
    VE_ASSERT_EQ(dict.value("flag_t").toBool(), true);
    VE_ASSERT(dict.value("flag_f").isBool());
    VE_ASSERT_EQ(dict.value("flag_f").toBool(), false);
    VE_ASSERT(dict.value("count").isInt());
    VE_ASSERT_EQ(dict.value("count").toInt64(), static_cast<std::int64_t>(-42));
    VE_ASSERT(dict.value("hex_val").isInt());
    VE_ASSERT_EQ(dict.value("hex_val").toInt64(), static_cast<std::int64_t>(16));
    VE_ASSERT(dict.value("ratio").isDouble());
    VE_ASSERT_NEAR(dict.value("ratio").toDouble(), 3.25, 1e-9);
    VE_ASSERT(dict.value("sci").isDouble());
    VE_ASSERT_NEAR(dict.value("sci").toDouble(), 0.015, 1e-9);
    VE_ASSERT(dict.value("nothing").isNull());
    VE_ASSERT(dict.value("tilde").isNull());
    VE_ASSERT(dict.value("plain_str").isString());
    VE_ASSERT_EQ(dict.value("plain_str").toString(), std::string("/chatter"));
    VE_ASSERT(dict.value("version_str").isString());
    VE_ASSERT_EQ(dict.value("version_str").toString(), std::string("1.2.3"));
    VE_ASSERT(dict.value("word_yes").isString());
    VE_ASSERT_EQ(dict.value("word_yes").toString(), std::string("yes"));
    VE_ASSERT(dict.value("word_inf").isString());
    VE_ASSERT_EQ(dict.value("word_inf").toString(), std::string("inf"));

    VE_ASSERT(dict.value("quoted_bool").isString());
    VE_ASSERT_EQ(dict.value("quoted_bool").toString(), std::string("true"));
    VE_ASSERT(dict.value("quoted_int").isString());
    VE_ASSERT_EQ(dict.value("quoted_int").toString(), std::string("123"));
    VE_ASSERT(dict.value("quoted_float").isString());
    VE_ASSERT_EQ(dict.value("quoted_float").toString(), std::string("3.14"));
    VE_ASSERT(dict.value("quoted_null").isString());
    VE_ASSERT_EQ(dict.value("quoted_null").toString(), std::string("null"));
    VE_ASSERT(dict.value("empty_str").isString());
    VE_ASSERT_EQ(dict.value("empty_str").toString(), std::string(""));

    // Encode -> decode must preserve quoted ambiguous strings as Var::STRING.
    const std::string encoded = ros::yaml::encode(decoded);
    Var redecoded;
    VE_ASSERT(ros::yaml::decode(encoded, redecoded, error));
    VE_ASSERT(error.empty());
    VE_ASSERT(redecoded.isDict());
    const auto& rdict = redecoded.toDict();
    VE_ASSERT(rdict.value("quoted_bool").isString());
    VE_ASSERT_EQ(rdict.value("quoted_bool").toString(), std::string("true"));
    VE_ASSERT(rdict.value("quoted_int").isString());
    VE_ASSERT_EQ(rdict.value("quoted_int").toString(), std::string("123"));
    VE_ASSERT(rdict.value("quoted_float").isString());
    VE_ASSERT_EQ(rdict.value("quoted_float").toString(), std::string("3.14"));
    VE_ASSERT(rdict.value("quoted_null").isString());
    VE_ASSERT_EQ(rdict.value("quoted_null").toString(), std::string("null"));
    VE_ASSERT(rdict.value("empty_str").isString());
    VE_ASSERT_EQ(rdict.value("empty_str").toString(), std::string(""));

    Data node;
    node.set("msg/text", "hello");
    node.set("msg/seq", 7);
    const std::string from_data = ros::yaml::encode(&node);
    const Var decoded_data = ros::yaml::decode(from_data);
    VE_ASSERT(decoded_data.isDict());
    VE_ASSERT_EQ(decoded_data.toDict().value("msg").toDict().value("text").toString(), std::string("hello"));
    VE_ASSERT_EQ(decoded_data.toDict().value("msg").toDict().value("seq").toInt(), 7);
}

VE_TEST(yaml_decode_invalid_reports_error_cleanly) {
    using namespace ve::schema;

    Var out(42);
    std::string error;
    VE_ASSERT(!ros::yaml::decode("items: [1, 2", out, error));
    VE_ASSERT(!error.empty());
    VE_ASSERT(out.isNull());

    VE_ASSERT(ros::yaml::decode("items: [1, 2").isNull());
    VE_ASSERT(!toAsset<YamlS>(std::string("items: [")));

    Data target;
    target.set("keep", "ok");
    VE_ASSERT(!toData<YamlS>(&target, "items: ["));
    VE_ASSERT_EQ(target.get("keep").toString(), std::string("ok"));
}
