// Neural Rendering VR - GPL-3.0-or-later
// Security attributes for named objects shared between processes that may run
// at different integrity levels (an elevated game or agent next to an
// unelevated control panel). Everyone gets full access and the integrity label
// is set to low, so "no write up" never blocks a medium-integrity reader/writer.
#pragma once
#include <windows.h>
#include <sddl.h>

namespace nvr {

inline SECURITY_ATTRIBUTES* OpenSecurity() {
    static SECURITY_ATTRIBUTES sa{};
    static bool init = false;
    if (!init) {
        init = true;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)(A;;GA;;;AC)S:(ML;;NW;;;LW)",
                                                                 SDDL_REVISION_1, &sd, nullptr)) {
            sa.nLength = sizeof sa;
            sa.lpSecurityDescriptor = sd; // process lifetime
            sa.bInheritHandle = FALSE;
        }
    }
    return sa.lpSecurityDescriptor ? &sa : nullptr;
}

} // namespace nvr
