#include <ve/core/data.h>
#include <ve/ros/yaml_schema.h>
#include <iostream>

int main()
{
    using namespace ve;
    using namespace ve::schema;
    const std::string text = "items: [1, 2]\nmode: idle\nempty: {}\n";
    Data root;
    if (!toData<YamlS>(&root, text)) return 1;
    auto pack = toAsset<YamlS>(text);
    if (!pack || pack->get("items/#1").toInt() != 2) return 2;
    if (fromAsset<YamlS>(pack.root()) != fromNode<YamlS>(&root)) return 3;
    if (fromNode<YamlS>(pack.root(), YamlS::compact()) != fromData<YamlS>(&root, YamlS::compact())) return 4;
    auto restored = schemaToAsset("yaml", schemaFromAsset("yaml", pack.root()));
    if (!restored || restored->get("mode").toString() != "idle" || !restored->get("empty").isDict()) return 5;
    if (toAsset<YamlS>(std::string("items: ["))) return 6;
    std::cout << "YAML Data and Asset round trips passed\n";
    return 0;
}
