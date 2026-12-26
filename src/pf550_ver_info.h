#pragma once

/*
 * Isolated firmware version & build metadata header.
 * Kept separate from app_config.h so CMake timestamp updates in generated
 * pf550_version.h do not trigger unnecessary recompilation of unrelated modules.
 */
#if __has_include("pf550_version.h")
#include "pf550_version.h"
#endif

#ifndef PF550_FW_VERSION
#define PF550_FW_VERSION "dev"
#endif
#ifndef PF550_GIT_SHA
#define PF550_GIT_SHA "unknown"
#endif
#ifndef PF550_GIT_BRANCH
#define PF550_GIT_BRANCH "unknown"
#endif
#ifndef PF550_BUILD_TIME
#define PF550_BUILD_TIME "unknown"
#endif
