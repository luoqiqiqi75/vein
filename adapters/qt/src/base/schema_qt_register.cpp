// schema_qt_register.cpp — Register Qt schema formats for terminal commands
#include "ve/qt/schema_qt.h"

#include <QJsonDocument>

namespace ve::schema {
namespace {

const bool qt_schema_formats_registered = []() {
    auto jsonValueToString = [](const QJsonValue& jv) -> std::string {
        QJsonDocument doc;
        if (jv.isObject()) {
            doc = QJsonDocument(jv.toObject());
        } else if (jv.isArray()) {
            doc = QJsonDocument(jv.toArray());
        }
        const QByteArray ba = doc.toJson(QJsonDocument::Indented);
        return std::string(ba.constData(), static_cast<std::size_t>(ba.size()));
    };
    auto parseQJsonValue = [](const std::string& data) -> QJsonValue {
        const QJsonDocument doc = QJsonDocument::fromJson(
            QByteArray::fromRawData(data.data(), static_cast<int>(data.size())));
        if (doc.isObject()) return doc.object();
        if (doc.isArray())  return doc.array();
        return {};
    };

    // "qjson" — QJsonS via QJsonDocument string serialization (for runtime string-based registry)
    registerSchemaFormat("qjson", {
        [jsonValueToString](const Data* d, const Data*) -> std::string {
            return jsonValueToString(fromData<QJsonS>(d));
        },
        [parseQJsonValue](Data* d, const std::string& data) -> bool {
            return toData<QJsonS>(d, parseQJsonValue(data));
        },
        [jsonValueToString](const Asset* a, const Data*) -> std::string {
            return jsonValueToString(fromAsset<QJsonS>(a));
        },
        [parseQJsonValue](const std::string& data) -> Asset::Pack {
            return toAsset<QJsonS>(parseQJsonValue(data));
        }
    });

    // "qvariant" — QVariantS via JSON string for runtime registry
    registerSchemaFormat("qvariant", {
        [](const Data* d, const Data*) -> std::string {
            // Export as JSON string (QVariant has no canonical string form)
            return fromData<JsonS>(d);
        },
        [](Data* d, const std::string& data) -> bool {
            return toData<JsonS>(d, data);
        },
        [](const Asset* a, const Data*) -> std::string {
            return fromAsset<JsonS>(a);
        },
        [](const std::string& data) -> Asset::Pack {
            return toAsset<JsonS>(data);
        }
    });

    return true;
}();

} // namespace
} // namespace ve::schema
