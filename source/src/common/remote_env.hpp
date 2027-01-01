// Neural Rendering VR - GPL-3.0-or-later
// Another process' environment: does a variable switch PSVR2 Clarity's
// OpenXR layer off there, and switching it back on (see src/envfix).
// Same bitness as the calling process only.
#pragma once
#include <windows.h>
#include <string>

namespace nvr {

// The variable that switches this bitness' OpenXR layer off, if `p` has it
// set: its name (empty if none). `p` needs PROCESS_QUERY_INFORMATION | PROCESS_VM_READ.
std::wstring RemoteLayerSwitchOff(HANDLE p);
// Loads PSVR2Clarity_EnvFix(32).dll into `pid` for a moment (it removes
// the variables and unloads itself). True if afterwards none is set.
bool ClearRemoteLayerSwitchOff(DWORD pid, std::wstring* why = nullptr);
// The env-fix DLL of this bitness (next to the layer / in the install folder); empty if not found.
std::wstring EnvFixDll();

} // namespace nvr
