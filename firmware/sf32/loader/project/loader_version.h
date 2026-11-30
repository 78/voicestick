#pragma once

/* VoiceStick USB loader release, independent of the application version. */
#define VS_LOADER_VERSION_MAJOR 1
#define VS_LOADER_VERSION_MINOR 4
#define VS_LOADER_VERSION_PATCH 0

#define VS_STRING_IMPL(value) #value
#define VS_STRING(value) VS_STRING_IMPL(value)
#define VS_LOADER_VERSION VS_STRING(VS_LOADER_VERSION_MAJOR) "." VS_STRING(VS_LOADER_VERSION_MINOR) "." VS_STRING(VS_LOADER_VERSION_PATCH)
