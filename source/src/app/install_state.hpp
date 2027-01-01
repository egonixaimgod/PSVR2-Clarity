// PSVR2 Clarity - GPL-3.0-or-later
// The few things of Windows the window touches: its OpenXR / Vulkan layers (registered for this user only, and only
// while the window is open), and where the files it needs are.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace nvr::install {

std::wstring ExeDir();                         // the folder of this .exe
std::wstring DirName(const std::wstring& p);
bool FileExists(const std::wstring& p);
std::wstring FileVersion(const std::wstring& path); // "a.b.c.d", empty if none

// The layers next to this program, for this user only (no administrator rights): registered while the window is
// open, taken out when it closes. False: the OpenXR layer's files are missing, or the registry refused.
bool SetAppLayer(bool on);

std::vector<std::wstring> SteamLibraries();

// The program's shortcut on the desktop. One that is there is changed in its own file when it starts another copy of
// the program, so it keeps its place and its name; `create`: a new one if there is none. May take a while: on a thread.
void DesktopShortcut(bool create);

// PlayStation VR2 eye tracking needs the PSVR2 Toolkit's driver_playstation_vr2.dll in place of Sony's, with Sony's
// own kept next to it as driver_playstation_vr2_orig.dll. `dir`: that folder.
enum class EyeToolkit { NoHeadset, Missing, Installed };
EyeToolkit QueryEyeToolkit(std::wstring* dir);
EyeToolkit QueryEyeToolkitIn(const std::wstring& dir);

} // namespace nvr::install
