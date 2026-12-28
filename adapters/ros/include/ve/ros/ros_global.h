// ----------------------------------------------------------------------------
// ros_global.h — DLL export macro for libveros (separate from core VE_API)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#if (!defined(VE_STATIC_LIBRARY) && (defined(_WIN32) || defined(_WIN64)))
#ifdef VE_ROS_LIBRARY
#define VE_ROS_API __declspec(dllexport)
#else
#define VE_ROS_API __declspec(dllimport)
#endif
#elif !defined(VE_STATIC_LIBRARY)
#define VE_ROS_API __attribute__((visibility("default")))
#else
#define VE_ROS_API
#endif
