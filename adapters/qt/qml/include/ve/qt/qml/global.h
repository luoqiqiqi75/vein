// ----------------------------------------------------------------------------
// global.h — DLL export macro for libveqtqml (separate from VE_QT_API)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#if (!defined(VE_STATIC_LIBRARY) && (defined(_WIN32) || defined(_WIN64)))
#ifdef VE_QT_QML_LIBRARY
#define VE_QML_API __declspec(dllexport)
#else
#define VE_QML_API __declspec(dllimport)
#endif
#elif !defined(VE_STATIC_LIBRARY)
#define VE_QML_API __attribute__((visibility("default")))
#else
#define VE_QML_API
#endif
