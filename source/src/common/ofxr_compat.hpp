// Neural Rendering VR - GPL-3.0-or-later
// Living next to OFXR-Bridge (tig3rmast3r's and djules75's forks, 0.2 / 0.3):
// is it in this game, is its frame generation on, is its own DLSS 5
// (Neural Rendering) step on. Read from its loaded layer and its settings
// (%LOCALAPPDATA%\ofxr-bridge\ofxr-bridge.ini and Profiles\<game>.exe.ini).
#pragma once
#include <string>

namespace nvr {

// OFXR-Bridge's OpenXR layer DLL is loaded in this process (full path, empty if not).
std::wstring OfxrLayerModule();
// `path` is a module from OFXR's own folder (its nvngx.dll_dlssnr.dll forwarder...).
bool IsOfxrModule(const std::wstring& path);
// [ofxr] value from this game's OFXR profile, else OFXR's global settings, else `def`.
int OfxrSetting(const wchar_t* key, int def);
// OFXR is loaded here and its frame generation is switched on.
bool OfxrFrameGenOn();
// OFXR's own DLSS 5 (Neural Rendering) step is switched on for this game.
bool OfxrNeuralRenderingOn();

} // namespace nvr
