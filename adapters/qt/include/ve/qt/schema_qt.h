// ----------------------------------------------------------------------------
// schema_qt.h — ve::schema QJsonS / QVariantS format structs + helpers
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/data.h"
#include "ve/core/schema.h"
#include "ve/qt/var_qt.h"

#include <QJsonDocument>
#include <QJsonValue>
#include <QVariant>

namespace ve::schema {

struct QJsonS
{
    using ExportOptions = VarS::ExportOptions;

    template<typename Node>
    static QJsonValue fromNode(const Node* node, const ExportOptions& options = {})
    {
        return qt::varToQJsonValue(VarS::fromNode(node, options));
    }

    static QJsonValue fromAsset(const Asset* a, const ExportOptions& options = {}) { return fromNode(a, options); }
    static Asset::Pack toAsset(const QJsonValue& data, bool with_checksum = false, bool auto_ignore = false)
    {
        return VarS::toAsset(qt::qJsonValueToVar(data), with_checksum, auto_ignore);
    }

    VE_QT_API static QJsonValue fromData(const Data* d);
    VE_QT_API static QJsonValue fromData(const Data* d, const ExportOptions& options);
    VE_QT_API static bool toData(Data* d, const QJsonValue& data);
    VE_QT_API static bool toData(Data* d, const QJsonValue& data, int copy_flags);
};

struct QVariantS
{
    using ExportOptions = VarS::ExportOptions;

    template<typename Node>
    static QVariant fromNode(const Node* node, const ExportOptions& options = {})
    {
        return qt::varToQVariant(VarS::fromNode(node, options));
    }

    static QVariant fromAsset(const Asset* a, const ExportOptions& options = {}) { return fromNode(a, options); }
    static Asset::Pack toAsset(const QVariant& data, bool with_checksum = false, bool auto_ignore = false)
    {
        return VarS::toAsset(qt::qVariantToVar(data), with_checksum, auto_ignore);
    }

    VE_QT_API static QVariant fromData(const Data* d);
    VE_QT_API static QVariant fromData(const Data* d, const ExportOptions& options);
    VE_QT_API static bool toData(Data* d, const QVariant& data);
    VE_QT_API static bool toData(Data* d, const QVariant& data, int copy_flags);
};

} // namespace ve::schema

// --- Convenience helpers ---------------------------------------------------

namespace ve::qt {

inline QJsonDocument dataToQJsonDoc(const ve::Data* d, int indent = 2)
{
    const QJsonValue jv = ve::schema::fromData<ve::schema::QJsonS>(d);
    if (jv.isObject()) {
        return QJsonDocument(jv.toObject());
    }
    if (jv.isArray()) {
        return QJsonDocument(jv.toArray());
    }
    // scalar: wrap in object
    QJsonObject obj;
    obj["_value"] = jv;
    return QJsonDocument(obj);
}

inline bool importQJsonInto(ve::Data* d, const QJsonDocument& doc)
{
    QJsonValue jv;
    if (doc.isObject()) {
        jv = doc.object();
    } else if (doc.isArray()) {
        jv = doc.array();
    }
    return ve::schema::toData<ve::schema::QJsonS>(d, jv);
}

} // namespace ve::qt
