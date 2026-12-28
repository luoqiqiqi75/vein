// ----------------------------------------------------------------------------
// var_qt.h — Var / QVariant / QJsonValue bridging (UTF-8 for QString)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/var.h"
#include "ve/qt/qt_global.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QVariant>

namespace ve::qt {

inline QString utf8ToQString(const std::string& s) { return QString::fromUtf8(s.data(), int(s.size())); }

inline std::string qStringToUtf8(const QString& s)
{
    QByteArray b = s.toUtf8();
    return std::string(b.constData(), static_cast<std::size_t>(b.size()));
}

VE_QT_API QVariant varToQVariant(const Var& v);
VE_QT_API Var qVariantToVar(const QVariant& q);

VE_QT_API QJsonValue varToQJsonValue(const Var& v);
VE_QT_API Var qJsonValueToVar(const QJsonValue& j);

inline QString varToQString(const Var& v) { return varToQVariant(v).toString(); }

} // namespace ve::qt

// ADL must see these overloads even when convert.h was included before Qt.
QT_BEGIN_NAMESPACE

// QString <-> std::string
inline bool parse(const QString& from, std::string& out)
{
    out = ve::qt::qStringToUtf8(from);
    return true;
}

inline bool parse(const std::string& from, QString& out)
{
    out = ve::qt::utf8ToQString(from);
    return true;
}

// Var <-> QString
inline bool parse(const ve::Var& from, QString& out)
{
    out = ve::qt::utf8ToQString(from.toString());
    return true;
}

inline bool parse(const QString& from, ve::Var& out)
{
    out = ve::Var(ve::qt::qStringToUtf8(from));
    return true;
}

// Var <-> QVariant
inline bool parse(const ve::Var& from, QVariant& out)
{
    out = ve::qt::varToQVariant(from);
    return true;
}

inline bool parse(const QVariant& from, ve::Var& out)
{
    out = ve::qt::qVariantToVar(from);
    return true;
}

QT_END_NAMESPACE

namespace ve::convert {
using QT_PREPEND_NAMESPACE(parse);
} // namespace ve::convert
