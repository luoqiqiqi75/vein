#include "qt_test.h"
#include "ve/qt/schema_qt.h"

using namespace ve;

VE_TEST(qt_convert_lookup) {
    const std::string utf8 = "ve-\xe6\xb5\x8b\xe8\xaf\x95";
    QString text;
    VE_ASSERT(convert::tryTo(utf8, text));
    VE_ASSERT(convert::to<std::string>(text) == utf8);
    VE_ASSERT(Convert<QString>::toString(text) == utf8);
    Var value;
    VE_ASSERT(convert::tryTo(text, value));
    VE_ASSERT(value.toString() == utf8);
    VE_ASSERT(convert::to<QString>(value) == text);
    QVariant native;
    VE_ASSERT(convert::tryTo(Var(17), native));
    VE_ASSERT_EQ(native.toInt(), 17);
    VE_ASSERT_EQ(convert::to<Var>(native).toInt(), 17);
}

VE_TEST(qt_schema_data_and_asset) {
    Data data;
    data.set("child/number", 17);
    data.set("empty", Var(Var::ListV{}));
    using namespace ve::schema;
    const auto json = fromNode<QJsonS>(&data);
    const auto variant = fromNode<QVariantS>(&data);
    auto first = toAsset<QJsonS>(json);
    auto second = toAsset<QVariantS>(variant);
    VE_ASSERT(first && second);
    VE_ASSERT_EQ(first->get("child/number").toInt(), 17);
    VE_ASSERT_EQ(second->get("child/number").toInt(), 17);
    VE_ASSERT(fromAsset<QJsonS>(second.root()) == json);
    VE_ASSERT(fromAsset<QVariantS>(first.root()) == variant);
    VE_ASSERT(fromNode<QJsonS>(first.root()) == fromData<QJsonS>(&data));
    VE_ASSERT(fromNode<QVariantS>(second.root()) == fromData<QVariantS>(&data));
}
