// ----------------------------------------------------------------------------
// qml.h — umbrella header for Vein::veqtqml (module ve.qt.qml)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/qt/qml/global.h"
#include "ve/qt/qml/data.h"
#include "ve/qt/qml/command.h"

namespace ve {

/// Idempotent registration for `import Vein 1.0` (VEData, VENode, VECmd).
VE_QML_API void registerQuickQml();

} // namespace ve
