// ----------------------------------------------------------------------------
// qml_register.cpp — register Vein 1.0 QML types (VEData / VENode / VECmd)
// ----------------------------------------------------------------------------

#include "ve/qt/qml.h"

#include "ve/core/data.h"

#include <QtQml>

namespace ve {

void registerQuickQml()
{
    static const bool once = []() {
        qmlRegisterType<QuickData>("Vein", 1, 0, "VEData");
        qmlRegisterSingletonType<QuickData>(
            "Vein",
            1,
            0,
            "VENode",
            [](QQmlEngine*, QJSEngine*) -> QObject* { return new QuickData(data::root()); });
        qmlRegisterSingletonType<QuickCommand>(
            "Vein",
            1,
            0,
            "VECmd",
            [](QQmlEngine*, QJSEngine*) -> QObject* { return new QuickCommand(); });
        return true;
    }();
    (void)once;
}

} // namespace ve
