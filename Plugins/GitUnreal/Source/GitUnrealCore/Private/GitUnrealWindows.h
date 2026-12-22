#pragma once

// Includes <windows.h> for the core's .cpp files (never from a public header). Its warnings are silenced
// because Unreal builds treat some of them as errors (undefined macros in #if, for example).

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifdef _MSC_VER
#pragma warning(push, 0)
#pragma warning(disable : 4668 4005)
#endif

#include <windows.h>

#ifdef _MSC_VER
#pragma warning(pop)
#endif

// The core's own helpers avoid names that <windows.h> turns into macros (DeleteFile, CopyFile, ...), so
// including it in any order is safe.

#endif
