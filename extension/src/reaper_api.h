#pragma once

// Single include point for the REAPER API.
//
// Only the functions listed below are imported (REAPERAPI_MINIMAL). Before
// adding one, verify its signature in vendor/reaper-sdk/sdk/reaper_plugin_functions.h.
// All REAPER API functions must be called on REAPER's main thread only.

#define REAPERAPI_MINIMAL
#define REAPERAPI_WANT_GetAppVersion
#define REAPERAPI_WANT_ShowConsoleMsg
#define REAPERAPI_WANT_ShowMessageBox
#define REAPERAPI_WANT_plugin_register

#include <reaper_plugin.h>
#include <reaper_plugin_functions.h>
