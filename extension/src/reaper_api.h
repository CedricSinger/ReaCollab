#pragma once

// Single include point for the REAPER API.
//
// Only the functions listed below are imported (REAPERAPI_MINIMAL). Before
// adding one, verify its signature in vendor/reaper-sdk/sdk/reaper_plugin_functions.h.
// All REAPER API functions must be called on REAPER's main thread only.

#define REAPERAPI_MINIMAL
#define REAPERAPI_WANT_CountSelectedTracks
#define REAPERAPI_WANT_CountTracks
#define REAPERAPI_WANT_GetAppVersion
#define REAPERAPI_WANT_GetCursorPosition
#define REAPERAPI_WANT_GetExtState
#define REAPERAPI_WANT_GetPlayState
#define REAPERAPI_WANT_GetSelectedTrack
#define REAPERAPI_WANT_GetTrack
#define REAPERAPI_WANT_GetTrackGUID
#define REAPERAPI_WANT_GetTrackName
#define REAPERAPI_WANT_SetExtState
#define REAPERAPI_WANT_ShowConsoleMsg
#define REAPERAPI_WANT_ShowMessageBox
#define REAPERAPI_WANT_guidToString
#define REAPERAPI_WANT_plugin_register
#define REAPERAPI_WANT_realloc_cmd_ptr

#include <reaper_plugin.h>
#include <reaper_plugin_functions.h>
