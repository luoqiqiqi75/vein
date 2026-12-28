// ----------------------------------------------------------------------------
// qt_global.h — DLL export macro for libveqt (separate from core VE_API)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#if (!defined(VE_STATIC_LIBRARY) && (defined(_WIN32) || defined(_WIN64)))
#ifdef VE_QT_LIBRARY
#define VE_QT_API __declspec(dllexport)
#else
#define VE_QT_API __declspec(dllimport)
#endif
#elif !defined(VE_STATIC_LIBRARY)
#define VE_QT_API __attribute__((visibility("default")))
#else
#define VE_QT_API
#endif
