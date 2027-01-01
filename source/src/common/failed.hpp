// Something the card, the driver or the runtime refused: not tried on every frame, but again in a moment - nothing that
// is set in the window stays switched off for good.
#pragma once
#include <windows.h>

namespace nvr {
struct Failed {
    ULONGLONG at = 0;
    operator bool() const { return at && GetTickCount64() - at < 5000; }
    Failed& operator=(bool failed) { at = failed ? GetTickCount64() : 0; return *this; }
};
} // namespace nvr
