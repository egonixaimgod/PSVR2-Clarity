// PSVR2 Clarity - GPL-3.0-or-later
// The build number shown in the window, the logs and the exe's properties (not in the window's title). verzio.h is made by build.sh from verzio.txt,
// which BUILD.bat raises by one with every successful build.
#include "log.hpp"
#include "verzio.h"

namespace nvr {
const char* AppVersion() { return APP_VERSION; }
const wchar_t* AppVersionW() { return APP_WIDE(APP_VERSION); }
int AppVersionNo() { return APP_VERSION_NO; }
} // namespace nvr
