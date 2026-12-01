// Regression check (issue #1): public headers must not leak windows.h macros.
// CrashReport.h must be the first include in this TU; no NOMINMAX defined.
#include "CrashReport.h"
#include <algorithm>
#include <limits>

#ifdef min
#error "CrashReport.h leaks the min macro (windows.h)"
#endif
#ifdef max
#error "CrashReport.h leaks the max macro (windows.h)"
#endif

int crashReportNoWindowsMacrosCheck()
{
	return std::min(1, 2) + std::numeric_limits<int>::max() * 0;
}
